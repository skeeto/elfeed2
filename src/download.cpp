// Download manager. Two dispatch paths that share the DownloadItem
// queue and the Downloads UI:
//
//   DownloadKind::Subprocess -> yt-dlp / curl via wxProcess. All state
//     on the UI thread, driven by wxProcess::OnTerminate + a wxTimer
//     that polls the child's stdout.
//
//   DownloadKind::HttpDirect -> a std::thread running http_download()
//     into a chosen file path. Communicates with the UI via atomics
//     and app_wake_ui(); the UI thread reaps finished workers from
//     download_tick().

#include "elfeed.hpp"

#include "http.hpp"
#include "util.hpp"

#include <wx/filefn.h>
#include <wx/wxcrt.h>
#include <wx/log.h>
#include <wx/process.h>
#include <wx/stream.h>
#include <wx/timer.h>
#include <wx/utils.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

static double now_seconds()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// Count a failed attempt and hold the item back before its next one.
// Without a delay every failure wakes the UI, which starts the retry
// at once, so a ten-second outage or a 503 used up the whole failure
// cap in under a second. 5 s doubling, so the default cap of 5 gives
// up after about 75 s instead.
static void note_failure(DownloadItem &d)
{
    d.failures++;
    d.retry_at = now_seconds() + 5.0 * (1 << std::min(d.failures - 1, 6));
}

// download_tick runs only on wakes and user actions, so something has
// to wake the UI when a held-back item becomes eligible, or the queue
// would sit idle until the next unrelated event.
class RetryTimer : public wxTimer {
public:
    explicit RetryTimer(Elfeed *app) : app_(app) {}
    void Notify() override { app_wake_ui(app_); }
private:
    Elfeed *app_;
};

static std::unique_ptr<RetryTimer> g_retry_timer;

// Find the next item to run: highest (priority - failures), not
// paused, not waiting out a retry delay, and not at the configured
// failure cap. Items at the cap stay in the queue (the Downloads pane
// shows them as "failed"); the user revives them via right-click →
// Retry. If only delayed items remain, arm the retry timer.
static DownloadItem *pick_next(Elfeed *app)
{
    DownloadItem *best = nullptr;
    int best_score = -999;
    double now = now_seconds();
    double earliest = 0;
    for (auto &item : app->downloads) {
        if (item.paused) continue;
        if (item.failures >= app->max_download_failures) continue;
        if (item.failures > 0 && item.retry_at > now) {
            if (earliest == 0 || item.retry_at < earliest)
                earliest = item.retry_at;
            continue;
        }
        int score = item.priority - item.failures;
        if (!best || score > best_score) {
            best = &item;
            best_score = score;
        }
    }
    if (!best && earliest > 0) {
        if (!g_retry_timer) g_retry_timer = std::make_unique<RetryTimer>(app);
        int ms = (int)((earliest - now) * 1000) + 50;
        g_retry_timer->StartOnce(ms);
    }
    return best;
}

// Quote one argument for CreateProcess by the rules the CRT and
// CommandLineToArgvW use to split it again. wx's own argv flattening
// doesn't double the backslashes before a closing quote, so an
// argument like "--ffmpeg-location=C:\Program Files\ffmpeg\" ate
// every argument after it, and its narrow overload decodes UTF-8 as
// the ANSI code page. Works on UTF-8 bytes, since no continuation
// byte can be a quote or backslash; callers convert the joined line
// with FromUTF8. Compiled everywhere so it stays testable off Windows.
std::string msw_quote_arg(const std::string &arg)
{
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos)
        return arg;
    std::string out = "\"";
    size_t backslashes = 0;
    for (char c : arg) {
        if (c == '\\') {
            backslashes++;
            continue;
        }
        // Backslashes are literal except before a quote, where each
        // one must be doubled and the quote itself escaped.
        if (c == '"') out.append(2 * backslashes + 1, '\\');
        else          out.append(backslashes, '\\');
        out += c;
        backslashes = 0;
    }
    out.append(2 * backslashes, '\\');
    out += '"';
    return out;
}

// ---- Subprocess path (yt-dlp / curl via wxProcess) -------------------

namespace {

// yt-dlp prints "[download]  17.2% of  114.29MiB at ..." and, for
// fragmented formats, an estimate right-justified after a tilde,
// "of ~  52.34MiB". Hand-parsed rather than with an unanchored regex
// over [0-9.]+, which is quadratic in a run of digits: the generic
// extractor echoes the URL's last path component, which a feed
// controls, and this runs on the UI thread.
static bool parse_progress(const std::string &line,
                           std::string &pct, std::string &size)
{
    if (line.size() > 1024) return false;  // never a progress line
    auto numeric = [](char c) { return (c >= '0' && c <= '9') || c == '.'; };
    for (size_t p = line.find('%'); p != std::string::npos;
         p = line.find('%', p + 1)) {
        size_t b = p;
        while (b > 0 && numeric(line[b - 1])) b--;
        if (b == p) continue;
        size_t i = p + 1, s = i;
        while (i < line.size() && line[i] == ' ') i++;
        if (i == s || line.compare(i, 2, "of") != 0) continue;
        i += 2;
        s = i;
        while (i < line.size() && line[i] == ' ') i++;
        if (i == s) continue;
        bool approx = i < line.size() && line[i] == '~';
        if (approx) {
            i++;
            while (i < line.size() && line[i] == ' ') i++;
        }
        size_t e = i;
        while (e < line.size() && line[e] != ' ') e++;
        if (e == i) continue;
        pct = line.substr(b, p + 1 - b);
        size = (approx ? "~" : "") + line.substr(i, e - i);
        return true;
    }
    return false;
}

class DownloadProcess : public wxProcess {
public:
    DownloadProcess(Elfeed *app, int item_id)
        : wxProcess(wxPROCESS_REDIRECT)
        , app_(app)
        , item_id_(item_id)
        , timer_(this)
    {
        Bind(wxEVT_TIMER, &DownloadProcess::on_timer, this);
    }

    void begin(long pid) { pid_ = pid; timer_.Start(200); }

    void kill(bool paused)
    {
        paused_ = paused;
        if (pid_ <= 0) return;
        wxLogNull quiet;  // failures are reported below, not as popups
#ifdef __WXMSW__
        // wxSIGTERM on Windows only posts WM_QUIT to a top-level
        // window of the pid, which a console yt-dlp doesn't have.
        wxKillError rc = wxProcess::Kill(pid_, wxSIGKILL, wxKILL_CHILDREN);
#else
        // wxEXEC_MAKE_GROUP_LEADER made the child a process group
        // leader; signal the whole group so ffmpeg / aria2c helpers
        // die with yt-dlp instead of recording on as orphans.
        wxKillError rc = wxProcess::Kill(pid_, wxSIGTERM, wxKILL_CHILDREN);
#endif
        if (rc != wxKILL_OK && rc != wxKILL_NO_PROCESS) {
            if (DownloadItem *d = item()) {
                elfeed_log(app_, LOG_ERROR,
                           "%s: could not stop subprocess (error %d)",
                           label(*d).c_str(), (int)rc);
            }
        }
    }

    // Called at shutdown: the exit notification, if wx ever delivers
    // it, must not touch app state that is being torn down.
    void detach()
    {
        timer_.Stop();
        app_ = nullptr;
    }

    void OnTerminate(int /*pid*/, int status) override
    {
        // Overriding OnTerminate opts out of wxProcess's self-delete,
        // and the pipe streams close only in ~wxProcess, so this
        // object must delete itself or each run leaks three fds.
        timer_.Stop();
        if (app_) {
            drain();
            flush_tail(out_buf_, true);
            flush_tail(err_buf_, false);
            finish(status);
        }
        delete this;
    }

private:
    static const std::string &label(const DownloadItem &d)
    {
        return d.title.empty() ? d.url : d.title;
    }

    DownloadItem *item()
    {
        for (auto &d : app_->downloads)
            if (d.id == item_id_) return &d;
        return nullptr;
    }

    void on_timer(wxTimerEvent &) { drain(); }

    void drain()
    {
        drain_stream(GetInputStream(), out_buf_, true);
        drain_stream(GetErrorStream(), err_buf_, false);
    }

    // Each stream gets its own buffer: an unterminated line on one
    // (ffmpeg's CR-separated stats, a --wait-for-video countdown)
    // must not be completed by the other's bytes and misclassified.
    void drain_stream(wxInputStream *in, std::string &buf, bool is_stdout)
    {
        if (!in) return;
        bool got = false;
        while (in->CanRead()) {
            char tmp[4096];
            in->Read(tmp, sizeof(tmp));
            size_t n = in->LastRead();
            if (n == 0) break;
            got = true;
            buf.append(tmp, n);
            size_t pos;
            while ((pos = buf.find('\n')) != std::string::npos) {
                handle_line(buf.substr(0, pos), is_stdout);
                buf.erase(0, pos + 1);
            }
            // Only the text after the last CR would be visible on a
            // terminal, so CR-redrawn progress never piles up. Keep
            // a trailing CR: it may be half of a CRLF.
            if (buf.size() >= 2) {
                size_t cr = buf.rfind('\r', buf.size() - 2);
                if (cr != std::string::npos) buf.erase(0, cr + 1);
            }
            if (buf.size() > 65536) {
                handle_line(buf, is_stdout);
                buf.clear();
            }
        }
        if (got) app_wake_ui(app_);
    }

    void flush_tail(std::string &buf, bool is_stdout)
    {
        if (!buf.empty()) handle_line(buf, is_stdout);
        buf.clear();
    }

    void handle_line(std::string line, bool is_stdout)
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t cr = line.rfind('\r');
        if (cr != std::string::npos) line.erase(0, cr + 1);

        DownloadItem *d = item();
        if (!d) return;
        if (is_stdout) {
            // Stdout chatter (progress, [info], [download]) is too
            // noisy for the Log panel; only the progress is kept.
            std::string pct, size;
            if (parse_progress(line, pct, size)) {
                d->progress = std::move(pct);
                d->total = std::move(size);
            }
        } else if (!line.empty()) {
            // Stderr carries yt-dlp's "ERROR: ..." and extractor
            // failures, which the user needs to see.
            elfeed_log(app_, LOG_ERROR, "%s: %s",
                       label(*d).c_str(), line.c_str());
        }
    }

    void finish(int status)
    {
        bool success = (status == 0);
        if (success) {
            app_->downloads.erase(
                std::remove_if(app_->downloads.begin(), app_->downloads.end(),
                               [this](auto &d) { return d.id == item_id_; }),
                app_->downloads.end());
        } else if (DownloadItem *d = item()) {
            if (!paused_) {
                note_failure(*d);
                elfeed_log(app_, LOG_ERROR,
                           "%s: subprocess exited with status %d",
                           label(*d).c_str(), status);
            }
            d->progress.clear();
        }
        app_->download_active_id = 0;
        app_->download_process = nullptr;
        app_wake_ui(app_);
    }

    Elfeed *app_;
    int item_id_;
    wxTimer timer_;
    std::string out_buf_;
    std::string err_buf_;
    long pid_ = 0;
    bool paused_ = false;
};

// ---- HTTP-direct path ------------------------------------------------

struct HttpJob {
    int item_id = 0;
    std::string dest;
    std::thread thread;

    // Worker → UI
    std::atomic<uint64_t> cur{0};
    std::atomic<uint64_t> total{0};
    std::atomic<bool>     finished{false};

    // UI → worker. Set through cancel_http, never directly: the flag
    // alone is only seen when data arrives, `active` is what lets
    // http_abort break a read that is blocked on a stalled server.
    std::atomic<bool>     cancelled{false};
    std::atomic<bool>     active{true};

    // Written on the worker before `finished` flips; only read after.
    // `aborted` means the user cancelled (pause / remove / quit), which
    // is neither a success nor a failure to count.
    bool        succeeded = false;
    bool        aborted = false;
    std::string error;
};

static std::unique_ptr<HttpJob> g_http;

static void cancel_http(HttpJob *job)
{
    job->cancelled = true;
    job->active = false;
    http_abort(&job->active);
}

static std::string format_bytes(uint64_t n)
{
    const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    int u = 0;
    double d = (double)n;
    while (d >= 1024 && u + 1 < (int)(sizeof(units) / sizeof(*units))) {
        d /= 1024;
        u++;
    }
    char buf[32];
    if (u == 0) snprintf(buf, sizeof(buf), "%llu%s",
                         (unsigned long long)n, units[u]);
    else        snprintf(buf, sizeof(buf), "%.1f%s", d, units[u]);
    return buf;
}

// Move a finished .part file to its final name. The name was chosen
// at enqueue time, so another item (or the user) may have taken it
// since; pick the next free " (N)" name then.
static bool finalize_part(const std::string &part, const std::string &dest)
{
    wxString wpart = wxString::FromUTF8(part);
    if (wxRenameFile(wpart, wxString::FromUTF8(dest), false)) return true;
    size_t slash = dest.find_last_of("/\\");
    std::string dir = slash == std::string::npos ? "" : dest.substr(0, slash);
    std::string base = slash == std::string::npos ? dest
                                                  : dest.substr(slash + 1);
    std::string ext;
    size_t dot = base.rfind('.');
    if (dot != std::string::npos && dot > 0) {
        ext = base.substr(dot + 1);
        base.erase(dot);
    }
    std::string alt = disambiguate_path(dir, base, ext);
    return wxRenameFile(wpart, wxString::FromUTF8(alt), false);
}

static void http_worker(Elfeed *app, HttpJob *job, std::string url)
{
    // wx file functions report failures through wxLogSysError, which
    // from this thread becomes a modal popup on the UI thread. The
    // reason reaches the Log panel through job->error instead.
    wxLogNull quiet;

    // Make sure http_init() has run — it initializes the CA bundle on
    // POSIX. Cheap if already done.
    http_init();

    // Stream into a .part file and rename only on success, so a
    // cancel, a dead link's error page or a transfer cut short never
    // sits under the final name looking like a finished episode.
    std::string part = job->dest + ".part";
    FILE *out = wxFopen(wxString::FromUTF8(part), "wb");
    if (!out) {
        job->error = "cannot open output file: " + part + ": " +
                     std::strerror(errno);
        job->finished = true;
        app_wake_ui(app);
        return;
    }

    HttpDownloadRequest req;
    req.url = std::move(url);
    req.user_agent = elfeed_user_agent();
    req.active = &job->active;
    // Per read, not per transfer: a stalled connection fails after
    // this long instead of the HTTP library's 5 minutes, so the queue
    // moves on and the retry backoff takes over.
    req.timeout_seconds = 30;

    std::string write_error;
    req.write = [out, job, &write_error](const char *data, size_t n) -> bool {
        if (job->cancelled.load()) return false;
        if (fwrite(data, 1, n, out) != n) {
            write_error = std::strerror(errno);
            return false;
        }
        return true;
    };
    // The backends call this once per received chunk (~16 KiB), and
    // each wake runs the whole on_wake, so wake at most every 100 ms.
    // The final wake below covers completion.
    std::chrono::steady_clock::time_point last_wake{};
    req.progress = [job, app, last_wake](uint64_t cur,
                                         uint64_t total) mutable -> bool {
        if (job->cancelled.load()) return false;
        job->cur.store(cur);
        job->total.store(total);
        auto now = std::chrono::steady_clock::now();
        if (now - last_wake >= std::chrono::milliseconds(100)) {
            last_wake = now;
            app_wake_ui(app);
        }
        return true;
    };

    HttpDownloadResult res = http_download(req);
    // stdio holds the tail of the file until fclose, so a full disk
    // or a quota can surface only here.
    if (fclose(out) != 0 && write_error.empty())
        write_error = std::strerror(errno);

    bool ok = !res.cancelled && res.error.empty() && write_error.empty() &&
              res.status >= 200 && res.status < 300;
    if (ok) {
        if (finalize_part(part, job->dest)) {
            job->succeeded = true;
        } else {
            job->error = "cannot rename " + part + " to " + job->dest;
        }
    } else if (job->cancelled.load()) {
        job->aborted = true;
    } else if (!write_error.empty()) {
        job->error = "write failed: " + part + ": " + write_error;
    } else if (!res.error.empty()) {
        job->error = res.error;
    } else {
        char buf[64];
        snprintf(buf, sizeof(buf), "HTTP %d", res.status);
        job->error = buf;
    }
    if (!job->succeeded) wxRemoveFile(wxString::FromUTF8(part));

    job->finished = true;
    app_wake_ui(app);
}

// Called from the UI thread at each on_wake. Reads worker-published
// atomics into the matching DownloadItem and, if the worker is done,
// joins the thread and finalizes the queue state.
static void http_pump(Elfeed *app)
{
    if (!g_http) return;

    DownloadItem *item = nullptr;
    for (auto &d : app->downloads) {
        if (d.id == g_http->item_id) { item = &d; break; }
    }

    // Publish current progress even for running jobs.
    if (item) {
        uint64_t cur = g_http->cur.load();
        uint64_t tot = g_http->total.load();
        if (tot > 0) {
            double pct = 100.0 * (double)cur / (double)tot;
            char buf[16];
            snprintf(buf, sizeof(buf), "%.1f%%", pct);
            item->progress = buf;
            item->total = format_bytes(tot);
        } else if (cur > 0) {
            // No Content-Length: there is no percentage to show, so
            // the running byte count goes in the Size column.
            item->progress.clear();
            item->total = format_bytes(cur);
        }
    }

    if (!g_http->finished.load()) return;

    if (g_http->thread.joinable()) g_http->thread.join();

    if (g_http->succeeded) {
        // Success: drop the item from the queue.
        int id = g_http->item_id;
        app->downloads.erase(
            std::remove_if(app->downloads.begin(), app->downloads.end(),
                           [id](auto &d) { return d.id == id; }),
            app->downloads.end());
    } else if (item) {
        if (!g_http->aborted) {
            note_failure(*item);
            const std::string msg = g_http->error.empty()
                                        ? "HTTP download failed"
                                        : g_http->error;
            const std::string &label =
                item->title.empty() ? item->url : item->title;
            elfeed_log(app, LOG_ERROR, "%s: %s",
                       label.c_str(), msg.c_str());
        }
        item->progress.clear();
    }

    app->download_active_id = 0;
    g_http.reset();
}

} // anonymous namespace

// ---- Public API ------------------------------------------------------

void download_enqueue(Elfeed *app, const std::string &url,
                      const std::string &title, bool is_video)
{
    DownloadItem item;
    item.id = app->download_next_id++;
    item.url = url;
    item.title = title;
    item.is_video = is_video;
    // Same default as the enclosure path. Without one yt-dlp wrote
    // into the app's working directory, which is / when launched
    // from Finder.
    item.directory = app->download_dir.empty()
                         ? user_home_dir() + "/Downloads"
                         : app->download_dir;
    item.kind = DownloadKind::Subprocess;
    app->downloads.push_back(std::move(item));
}

void download_enqueue_http(Elfeed *app, const std::string &url,
                           const std::string &title,
                           const std::string &output_path)
{
    DownloadItem item;
    item.id = app->download_next_id++;
    item.url = url;
    item.title = title;
    item.output_path = output_path;
    item.kind = DownloadKind::HttpDirect;
    app->downloads.push_back(std::move(item));
}

void download_tick(Elfeed *app)
{
    // First, pump the HTTP worker — this covers both progress updates
    // and the transition to done.
    http_pump(app);

    if (app->download_active_id != 0) return;
    if (app->downloads.empty()) return;

    DownloadItem *next = pick_next(app);
    if (!next) return;

    if (next->kind == DownloadKind::HttpDirect) {
        g_http = std::make_unique<HttpJob>();
        g_http->item_id = next->id;
        g_http->dest = next->output_path;

        app->download_active_id = next->id;
        std::string url = next->url;  // copy before thread launch
        HttpJob *job = g_http.get();
        g_http->thread = std::thread([app, job, url = std::move(url)]() {
            http_worker(app, job, url);
        });
        return;
    }

    // Subprocess path (yt-dlp / curl). yt-dlp's output name is left
    // to its own template so a retry or resume finds its .part files.
    std::vector<std::string> argv_owned;
    if (next->is_video) {
        argv_owned.push_back(app->ytdlp_program);
        argv_owned.push_back("--newline");
        // Its output is decoded as UTF-8 here, but on Windows Python
        // may write the ANSI code page to a pipe, which made non-ASCII
        // error lines show up blank in the Log. Placed before the
        // user's args so a yt-dlp-arg can override it.
        argv_owned.push_back("--encoding");
        argv_owned.push_back("utf-8");
        for (auto &a : app->ytdlp_args) argv_owned.push_back(a);
        if (next->slow) argv_owned.push_back("--rate-limit=2M");
        argv_owned.push_back("--");
        argv_owned.push_back(next->url);
    } else {
        argv_owned.push_back("curl");
        argv_owned.push_back("-fSL");
        argv_owned.push_back("-O");
        argv_owned.push_back("--");
        argv_owned.push_back(next->url);
    }
#ifdef __WXMSW__
    std::string cmdline;
    for (auto &s : argv_owned) {
        if (!cmdline.empty()) cmdline += ' ';
        cmdline += msw_quote_arg(s);
    }
#else
    std::vector<const char *> argv;
    argv.reserve(argv_owned.size() + 1);
    for (auto &s : argv_owned) argv.push_back(s.c_str());
    argv.push_back(nullptr);
#endif

    wxExecuteEnv env;
    if (!next->directory.empty()) {
        // A missing cwd isn't an error to wx on POSIX: the child just
        // stays in the app's directory. On Windows CreateProcess fails
        // with a misleading "failed to start". Create it, or say why.
        bool ok;
        {
            wxLogNull quiet;
            ok = make_directory(next->directory);
        }
        if (!ok) {
            note_failure(*next);
            elfeed_log(app, LOG_ERROR,
                       "%s: cannot create download directory: %s",
                       (next->title.empty() ? next->url
                                            : next->title).c_str(),
                       next->directory.c_str());
            return;
        }
        env.cwd = wxString::FromUTF8(next->directory);
    }

    // On POSIX, wxExecute runs OnTerminate before returning when the
    // child has already exited (say, a failed exec), which finishes
    // the item, deletes proc, and may erase `next`. So publish the
    // active state first and let finish() clear it.
    int id = next->id;
    auto *proc = new DownloadProcess(app, id);
    app->download_active_id = id;
    app->download_process = proc;

    long pid;
    {
        // On Windows a failed CreateProcess goes to wxLogSysError, a
        // modal popup per retry; the failure is logged below instead.
        wxLogNull quiet;
#ifdef __WXMSW__
        pid = wxExecute(wxString::FromUTF8(cmdline),
#else
        pid = wxExecute(argv.data(),
#endif
                        wxEXEC_ASYNC | wxEXEC_HIDE_CONSOLE |
                        wxEXEC_MAKE_GROUP_LEADER,
                        proc, &env);
    }

    if (pid == 0) {
        app->download_active_id = 0;
        app->download_process = nullptr;
        delete proc;
        for (auto &d : app->downloads) {
            if (d.id != id) continue;
            note_failure(d);
            const std::string &label =
                d.title.empty() ? d.url : d.title;
            elfeed_log(app, LOG_ERROR,
                       "%s: failed to start subprocess (%s)",
                       label.c_str(), argv_owned[0].c_str());
            break;
        }
        return;
    }
    if (app->download_process != proc) return;  // already reaped

    proc->begin(pid);
    // Nothing is ever written to the child. Without EOF on stdin a
    // yt-dlp password or two-factor prompt would wait forever with
    // the whole queue stuck behind it.
    proc->CloseOutput();
}

void download_remove(Elfeed *app, int id)
{
    if (id == app->download_active_id) {
        if (app->download_process) {
            static_cast<DownloadProcess *>(app->download_process)->kill(false);
        } else if (g_http && g_http->item_id == id) {
            cancel_http(g_http.get());
            // Worker will finish shortly; http_pump() will reap it. For
            // the synchronous remove we just let the item go — the
            // worker won't touch it after it's gone (it only reads the
            // cancelled flag and writes to its own file).
        }
    }
    app->downloads.erase(
        std::remove_if(app->downloads.begin(), app->downloads.end(),
                       [&](auto &d) { return d.id == id; }),
        app->downloads.end());
}

void download_pause(Elfeed *app, int id)
{
    for (auto &d : app->downloads) {
        if (d.id != id) continue;
        d.paused = !d.paused;
        if (d.paused && id == app->download_active_id) {
            if (app->download_process) {
                static_cast<DownloadProcess *>(app->download_process)
                    ->kill(true);
            } else if (g_http && g_http->item_id == id) {
                cancel_http(g_http.get());
            }
        }
        break;
    }
}

void download_retry(Elfeed *app, int id)
{
    for (auto &d : app->downloads) {
        if (d.id != id) continue;
        d.failures = 0;
        d.retry_at = 0;
        d.paused   = false;
        break;
    }
}

void download_stop(Elfeed *app)
{
    g_retry_timer.reset();  // a wxTimer must not outlive wxApp
    if (app->download_process) {
        auto *proc = static_cast<DownloadProcess *>(app->download_process);
        proc->kill(false);
        proc->detach();
        app->download_process = nullptr;
        app->download_active_id = 0;
    }
    if (g_http) {
        cancel_http(g_http.get());
        if (g_http->thread.joinable()) g_http->thread.join();
        g_http.reset();
        app->download_active_id = 0;
    }
}
