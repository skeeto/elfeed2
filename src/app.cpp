#include "app.hpp"
#include "data_uri_handler.hpp"
#include "events.hpp"
#include "main_frame.hpp"

#include <wx/cmdline.h>
#include <wx/event.h>
#include <wx/file.h>
#include <wx/filename.h>
#include <wx/filesys.h>
#include <wx/image.h>
#include <wx/log.h>
#include <wx/msgdlg.h>
#include <wx/progdlg.h>
#include <wx/utils.h>

#include "util.hpp"

#include <algorithm>
#include <functional>
#include <iterator>

// Embedded asset blobs (see CMakeLists + cmake/EmbedFile.cmake).
extern const char embedded_sample_config[];
extern const char embedded_welcome_html[];

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>

wxDEFINE_EVENT(wxEVT_ELFEED_WAKE, wxThreadEvent);
// The app-level half of app_wake_ui, kept distinct from the frame's
// type so an unhandled forward could never come back to the app.
wxDEFINE_EVENT(wxEVT_ELFEED_APP_WAKE, wxThreadEvent);

wxIMPLEMENT_APP(ElfeedApp);

// ---- Logging -----------------------------------------------------

// Length of the valid UTF-8 sequence at s[0..n), or 0 if it isn't
// one. As strict as wxString::FromUTF8: no overlongs, surrogates or
// code points past U+10FFFF.
static size_t utf8_seq_len(const unsigned char *s, size_t n)
{
    unsigned c = s[0];
    if (c < 0x80) return 1;
    size_t len;
    unsigned lo = 0x80, hi = 0xbf;  // bounds on the second byte
    if      (c >= 0xc2 && c <= 0xdf) len = 2;
    else if (c == 0xe0)              { len = 3; lo = 0xa0; }
    else if (c == 0xed)              { len = 3; hi = 0x9f; }
    else if (c >= 0xe1 && c <= 0xef) len = 3;
    else if (c == 0xf0)              { len = 4; lo = 0x90; }
    else if (c == 0xf4)              { len = 4; hi = 0x8f; }
    else if (c >= 0xf1 && c <= 0xf3) len = 4;
    else return 0;
    if (n < len || s[1] < lo || s[1] > hi) return 0;
    for (size_t i = 2; i < len; i++)
        if ((s[i] & 0xc0) != 0x80) return 0;
    return len;
}

void elfeed_log(Elfeed *app, LogKind kind, const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (r < 0) return;
    size_t n = (size_t)r < sizeof(buf) ? (size_t)r : sizeof(buf) - 1;

    // The Log panel decodes each message with the strict FromUTF8,
    // which turns the whole row blank on one bad byte. Truncation can
    // cut a character in half, and feed text (titles, a Latin-1 body
    // quoted in a parse error) need not be UTF-8 at all. Drop a cut
    // character and replace any other bad byte with U+FFFD.
    const auto *u = (const unsigned char *)buf;
    if ((size_t)r >= sizeof(buf)) {
        size_t start = n;
        while (start > 0 && n - start < 4 && (u[start - 1] & 0xc0) == 0x80)
            start--;
        if (start > 0 && u[start - 1] >= 0xc0 &&
            !utf8_seq_len(u + start - 1, n - start + 1))
            n = start - 1;
    }
    std::string message;
    message.reserve(n);
    for (size_t i = 0; i < n;) {
        size_t len = utf8_seq_len(u + i, n - i);
        if (len) {
            message.append(buf + i, len);
            i += len;
        } else {
            message += "\xEF\xBF\xBD";
            i++;
        }
    }

    LogEntry entry;
    entry.kind = kind;
    entry.time = (double)time(nullptr);
    entry.message = std::move(message);

    {
        std::lock_guard lock(app->log_mutex);
        app->log.push_back(std::move(entry));
    }
    app_wake_ui(app);
}

// ---- Thread-to-UI bridge -----------------------------------------

void app_wake_ui(Elfeed *app)
{
    // Post to the app object rather than the frame: workers are joined
    // only in OnExit, after the frame is destroyed, so a worker could
    // otherwise queue onto a frame mid-destruction. The app outlives
    // every joined worker, and event_sink is then touched only on the
    // UI thread. Clearing wake_pending before on_wake drains the
    // inboxes means a wake racing the drain posts a fresh one.
    //
    // A wxThreadEvent rather than CallAfter: its THREAD category keeps
    // it out of SafeYieldFor(wxEVT_CATEGORY_UI) (on_reclaim_space),
    // whereas CallAfter's event is UI-category and would run all of
    // on_wake inside the yield.
    if (app->wake_pending.exchange(true)) return;
    wxAppConsole *a = wxTheApp;
    if (!a) return;
    wxQueueEvent(a, new wxThreadEvent(wxEVT_ELFEED_APP_WAKE));
}

ElfeedApp::ElfeedApp()
{
    // Bound here, not in OnInit, so a wake queued before OnInit gets
    // this far still clears wake_pending; otherwise every later
    // app_wake_ui would return early and no wake would ever arrive.
    Bind(wxEVT_ELFEED_APP_WAKE, [this](wxThreadEvent &) {
        state_.wake_pending = false;
        if (!state_.event_sink) return;
        wxThreadEvent event(wxEVT_ELFEED_WAKE);
        state_.event_sink->ProcessEvent(event);
    });
}

// ---- Lifecycle ---------------------------------------------------

bool config_write_sample(const std::string &path)
{
    wxFile f(wxString::FromUTF8(path), wxFile::write);
    if (!f.IsOpened()) return false;
    // Write the raw bytes (size + pointer) rather than letting
    // wxFile::Write(const wxString&) do an implicit char* →
    // wxString → UTF-8 round-trip. That path uses wxConvLibc to
    // decode the input and truncates at the first byte it can't
    // make sense of — on a Linux host with a non-UTF-8 locale the
    // seeded config came out blank because the very first em-dash
    // in the file aborted the conversion.
#ifdef __WXMSW__
    // Edit Config opens notepad.exe, which before Windows 10 1809
    // shows an LF-only file as one long line. The asset itself stays
    // LF so POSIX builds seed LF; the parser and on_subscribe take
    // either ending.
    std::string text;
    for (const char *p = embedded_sample_config; *p; p++) {
        if (*p == '\n') text += '\r';
        text += *p;
    }
    return f.Write(text.data(), text.size()) == text.size();
#else
    size_t len = std::strlen(embedded_sample_config);
    return f.Write(embedded_sample_config, len) == len;
#endif
}

std::string elfeed_init(Elfeed *app)
{
    // First-launch: write the embedded sample config if the
    // default-path config doesn't exist yet. Skip when --config
    // was passed (user explicitly chose a path; respect it as-is
    // even if it's missing). Without this seed, wxTextFile::Open
    // pops a "file not found" dialog from wxLog on every fresh
    // launch — and the user has no example to learn from.
    if (app->config_path.empty()) {
        std::string dir = user_config_dir();
        make_directory(dir);
        app->config_path = dir + "/config";
        if (!wxFileName::FileExists(
                wxString::FromUTF8(app->config_path)))
            config_write_sample(app->config_path);
    }

    // config_load routes wx's own error reports (unreadable file, bad
    // regex) into app->log itself, so no wxLogNull here: that would
    // also blank the regex error text.
    config_load(app);

    // The first launch after an upgrade may rebuild the full-text
    // index, minutes on a large database, before any window exists.
    // Without a dialog that looks like a launch that hung. Shown at
    // the first report, since dropping the old index comes next with
    // none for a while. Not cancellable: the main window needs the
    // database, and a rollback would only repeat the wait next time.
    std::unique_ptr<wxProgressDialog> progress;
    int shown = -1;
    auto on_progress = [&](long long done, long long total) {
        // Each Update runs the event loop; skip the calls that
        // wouldn't move the bar.
        int value = (int)(total ? done * 1000 / total : 0);
        if (value == shown) return;
        shown = value;
        if (!progress) {
            progress = std::make_unique<wxProgressDialog>(
                "Elfeed2",
                wxT("Rebuilding the search index after an upgrade. "
                    "This happens once."),
                1000, nullptr,
                wxPD_APP_MODAL | wxPD_AUTO_HIDE | wxPD_ELAPSED_TIME |
                wxPD_REMAINING_TIME);
        }
        progress->Update(value);
    };
    std::string db_error = db_open(app, on_progress);
    progress.reset();
    db_load_feeds(app);

    // Sync user-set titles into the DB. Each feed listed in config gets
    // its title_user written: a non-empty user_title sets the override,
    // an empty one clears it (the rule: "if the config lists a feed
    // without a title, forget the user-set title"). Feeds NOT in
    // config are left alone — their stored title_user persists so the
    // historical entry view still shows a friendly name.
    for (auto &f : app->feeds)
        db_set_user_title(app, f.url, f.user_title);
    db_reattach_redirected(app);

    db_load_feed_titles(app);

    // Restore "last fetch was N ago" counter across restarts. Stored
    // as an epoch-seconds string in ui_state; empty or unparseable
    // means "never fetched," which format_relative_time renders as
    // "never".
    std::string ts = db_load_ui_state(app, "last_fetch");
    if (!ts.empty()) {
        try { app->last_fetch = std::stod(ts); }
        catch (...) { app->last_fetch = 0; }
    }

    // Restore the log filter checkbox state. ui_state values are
    // "1" or "0"; missing keys default to true (the struct default).
    auto load_bool = [&](const char *key, bool &dst) {
        std::string v = db_load_ui_state(app, key);
        if (!v.empty()) dst = (v != "0");
    };
    load_bool("log.show_info",     app->log_show_info);
    load_bool("log.show_requests", app->log_show_requests);
    load_bool("log.show_success",  app->log_show_success);
    load_bool("log.show_errors",   app->log_show_errors);
    load_bool("log.auto_scroll",   app->log_auto_scroll);

    // Restore log history from the previous session, then purge
    // anything older than the retention window. log_drain_to_db
    // repeats the purge during long sessions.
    double now = (double)::time(nullptr);
    double cutoff = now - (double)app->log_retention_days * 86400.0;
    {
        // config_load has already logged its warnings, before the DB
        // was open. Put the history ahead of them and mark only the
        // history as committed, so they sort after it and the first
        // drain saves them.
        //
        // Only the newest rows: the whole retention window can run to
        // hundreds of thousands of rows (400 feeds fetched several
        // times a day for 90 days), about 100 MiB in memory and as
        // much again in the Log pane's snapshot. The rest stay in
        // the DB until purged.
        std::lock_guard lock(app->log_mutex);
        std::vector<LogEntry> history;
        db_log_load(app, cutoff, 50000, history);
        app->log_db_committed = history.size();
        history.insert(history.end(),
                       std::make_move_iterator(app->log.begin()),
                       std::make_move_iterator(app->log.end()));
        app->log = std::move(history);
    }
    db_log_purge(app, cutoff);

    // First-launch welcome entry: a "virtual" entry from a
    // synthetic elfeed2:// feed, dropped into the entry table so
    // it shows up in the listing like any other unread item. Use
    // a stable namespace+id and a ui_state guard so a user who
    // marks it read and then somehow loses ui_state doesn't have
    // it pop back the next launch. Inserts a feed row first so
    // the entry's feed_url FK is satisfied.
    if (db_load_ui_state(app, "welcome.installed") != "1") {
        Feed wf;
        wf.url   = "elfeed2://welcome";
        wf.title = "Elfeed2";
        db_update_feed(app, wf);

        Entry e;
        e.namespace_   = "elfeed2";
        e.id           = "welcome-v1";
        e.feed_url     = wf.url;
        e.title        = "Welcome to Elfeed2";
        e.link         = "https://github.com/skeeto/elfeed2";
        e.date         = now;
        e.content      = embedded_welcome_html;
        e.content_type = "html";
        e.tags         = {"unread", "elfeed2"};
        std::vector<Entry> batch{ std::move(e) };
        // Mark it installed only once it is really there, so a
        // failed write (read-only or full disk) tries again next
        // launch instead of never showing the welcome at all.
        if (db_add_entries(app, batch))
            db_save_ui_state(app, "welcome.installed", "1");
    }

    app->current_filter = filter_parse(app->default_filter);
    return db_error;
}

void log_drain_to_db(Elfeed *app)
{
    // A session left open for weeks would otherwise keep every row
    // until the next launch. Hourly is plenty for a window measured
    // in days, and the DELETE is a range scan on idx_log_entry_time.
    static double last_purge = (double)::time(nullptr);
    double now = (double)::time(nullptr);
    if (now - last_purge >= 3600.0) {
        last_purge = now;
        db_log_purge(app, now - (double)app->log_retention_days * 86400.0);
    }

    // Copy out the new range under the mutex (cheap) so worker
    // threads aren't blocked on the DB write that follows. Tracks
    // log_db_committed as the high-water mark of "already persisted"
    // entries — touched only on the UI thread.
    //
    // Advance the mark only once the rows are stored, so a failed
    // write (busy or full disk) is retried on the next tick rather
    // than dropped. Copy at most a chunk per attempt: under a write
    // that keeps failing, the unsaved range only grows, and copying
    // all of it every 5 s would cost more each time.
    const size_t chunk = 10000;
    for (;;) {
        std::vector<LogEntry> batch;
        size_t end;
        {
            std::lock_guard lock(app->log_mutex);
            size_t start = app->log_db_committed;
            end = std::min(app->log.size(), start + chunk);
            if (start >= end) return;
            batch.assign(app->log.begin() + start, app->log.begin() + end);
        }
        if (!db_log_save(app, batch)) return;
        std::lock_guard lock(app->log_mutex);
        app->log_db_committed = end;
    }
}

void config_reload(Elfeed *app)
{
    // Keep the running configuration if the file can't be read at
    // all; clearing first would leave no subscriptions until the next
    // successful reload.
    if (!wxFileName::IsFileReadable(wxString::FromUTF8(app->config_path))) {
        elfeed_log(app, LOG_ERROR, "config: cannot read %s; keeping the "
                   "current configuration", app->config_path.c_str());
        return;
    }

    // config_load swaps in its own log target. Swapping can flush
    // pending GUI log messages as a modal dialog, which must not
    // happen with the config half-cleared, so flush here first.
    wxLog::FlushActive();

    // Reset every field config_load writes to. The literal defaults
    // here must match the member initializers in struct Elfeed — they
    // represent "no config at all". Without this reset, values like
    // ytdlp_args (which accumulates) would grow on every reload.
    app->feeds.clear();
    app->presets.clear();
    app->tag_colors.clear();
    app->handlers.clear();
    app->tag_rules.clear();
    app->download_dir.clear();
    app->ytdlp_program = "yt-dlp";
    app->ytdlp_args.clear();
    app->default_filter = "@6-months-ago +unread";
    app->max_connections = 16;
    app->fetch_timeout = 30;
    app->max_download_failures = 5;
    app->log_retention_days = 90;
    app->inline_images = true;

    config_load(app);

    // Re-decorate the fresh subscription list with DB-side metadata
    // (etag, title, last_update, etc.) so the next fetch still sends
    // conditional headers and the feeds pane shows the right titles.
    db_load_feeds(app);

    // Same user-title sync rule as elfeed_init: a config stanza with
    // `title X` writes title_user=X; a stanza with no title clears
    // any prior override. Feeds that disappeared from config are
    // left alone so historical entries still show a friendly name.
    for (auto &f : app->feeds)
        db_set_user_title(app, f.url, f.user_title);
    db_reattach_redirected(app);

    db_load_feed_titles(app);

    // Note: current_filter is deliberately NOT reset. The user's
    // active filter bar text is more recent than the config's
    // default_filter and shouldn't be clobbered by a reload.
}

void elfeed_shutdown(Elfeed *app)
{
    fetch_stop(app);
    download_stop(app);
    db_close(app);
}

// ---- wxApp -------------------------------------------------------

#ifdef __WXMAC__
// macOS GUI launches (Spotlight, Launchpad, Finder, Dock) inherit
// launchd's environment, not the user's shell. The Homebrew bin
// directory is typically absent from that PATH, which means
// subprocesses elfeed2 spawns can't find Homebrew tools by name
// — yt-dlp can't locate `deno` and `ffmpeg`, the curl fallback
// can't locate alternative builds, etc. Prepend the host-arch
// Homebrew prefix (only one — single-Homebrew-per-machine is the
// strongly-recommended setup; users with x86-64 Homebrew under
// Rosetta on an Apple Silicon Mac, or vice versa, can prepend
// the other path themselves via the upcoming `setenv` directive).
// Idempotent — terminal launches that already inherited a
// shell-set PATH stay untouched.
//
// Linux gets system tools on PATH from a GUI launch as long as
// they live under /usr/bin or /usr/local/bin, which is the
// distro-package and most-source-build default. Windows has no
// equivalent default location — yt-dlp / ffmpeg installs there
// manage PATH themselves (per-tool MSIs, scoop, choco). So this
// only runs on macOS.
static void augment_macos_path()
{
    static const char *kHomebrewBin =
#if defined(__aarch64__) || defined(__arm64__)
        "/opt/homebrew/bin";
#else
        "/usr/local/bin";
#endif

    auto contains_dir = [](const std::string &path,
                           const std::string &dir) {
        size_t start = 0;
        while (start <= path.size()) {
            size_t end = path.find(':', start);
            if (end == std::string::npos) end = path.size();
            if (path.substr(start, end - start) == dir) return true;
            start = end + 1;
        }
        return false;
    };

    const char *current = std::getenv("PATH");
    std::string path = current ? current : "";
    if (contains_dir(path, kHomebrewBin)) return;
    std::string augmented = path.empty()
                                ? std::string(kHomebrewBin)
                                : std::string(kHomebrewBin) + ":" + path;
    setenv("PATH", augmented.c_str(), 1);
}
#endif

bool ElfeedApp::OnInit()
{
    // Set the global "current" narrow-string conversion to UTF-8.
    // Note: this does NOT affect wxString(const char*) constructors —
    // those bind to wxConvLibc at compile time. It only helps the wx
    // APIs that explicitly consult wxConvCurrent (some legacy printf
    // paths). wxGetEnv / wxSetEnv use wxConvLibc regardless, which
    // is why the config's setenv and the XDG lookups bypass them
    // outside Windows. For UI strings containing non-ASCII
    // literals, use wxT(...) / L"..." so wx never sees narrow bytes.
    wxConvCurrent = &wxConvUTF8;

    SetAppName("elfeed2");
    // On wxGTK this becomes the Wayland app-id, which compositors
    // match against elfeed2.desktop for the window icon and taskbar
    // grouping. Otherwise it's argv[0]'s basename, which breaks when
    // launched through a renamed binary, symlink, or wrapper.
    SetClassName("elfeed2");

#ifdef __WXMAC__
    augment_macos_path();
#endif

    // Command-line options. --db / --config let users (and the
    // mock-feed test rig) run against an isolated database +
    // config without disturbing the production install.
    {
        wxCmdLineParser parser(argc, argv);
        parser.AddSwitch("h", "help",
            "Show this help message and exit",
            wxCMD_LINE_OPTION_HELP);
        parser.AddOption("d", "db",
            "Use the named SQLite database instead of the default",
            wxCMD_LINE_VAL_STRING);
        parser.AddOption("c", "config",
            "Use the named config file instead of the default",
            wxCMD_LINE_VAL_STRING);
        // Don't choke on macOS's auto-injected -psn_ process serial
        // number when the .app launches from Finder.
        parser.SetSwitchChars("-");
        int rc = parser.Parse();
        if (rc != 0) return false;  // -1 = help shown, >0 = error
        wxString val;
        if (parser.Found("db",     &val))
            state_.db_path     = val.utf8_string();
        if (parser.Found("config", &val))
            state_.config_path = val.utf8_string();
    }

    // Resolve the DB path now (defaulting if --db wasn't given) so
    // the single-instance check below can scope its lock per-DB:
    // multiple instances against different DBs aren't a conflict
    // and shouldn't block each other. The check happens before
    // elfeed_init so we don't open the DB twice across processes.
    if (state_.db_path.empty()) {
        std::string dir = user_data_dir();
        make_directory(dir);
        state_.db_path = dir + "/elfeed.db";
    } else {
        // Make an explicit --db absolute so the lock and sqlite3_open
        // name one file however the process's directory changes, and
        // create its directory now: db_open would, but only after the
        // lock, whose sidecar can't be created in a missing directory.
        wxFileName fn(wxString::FromUTF8(state_.db_path));
        fn.Normalize(wxPATH_NORM_ABSOLUTE);
        state_.db_path = fn.GetFullPath().utf8_string();
        if (fn.HasName() && !fn.GetPath().empty())
            make_directory(fn.GetPath().utf8_string());
    }

    // Install decoders for every image format wxWidgets can handle
    // (PNG, JPEG, GIF, TIFF, BMP, PCX, etc.; no WebP or SVG in wx
    // 3.2, which image_cache relies on to show those as links).
    // Without this call wxImage only knows BMP, so wxHtmlWindow pops
    // up "Unknown image data format" dialogs for any real-world <img>
    // it tries to render. Must run before any image decode happens,
    // so place it here near the top of OnInit.
    wxInitAllImageHandlers();

    // Register the data: URI handler with wxFileSystem so wxHtmlWindow
    // renders inline images written as data URIs. wxFileSystem owns
    // the handler after AddHandler; we just hand it off. wx 3.2 has
    // no built-in data: handler, so without this step <img src="data
    // :..."> silently drops.
    wxFileSystem::AddHandler(new DataURIHandler);

    // Single-instance guard scoped to the DB path. See
    // instance_lock.{hpp,cpp}: on Windows this is a named kernel
    // mutex (OS-managed, no filesystem trace); on POSIX it's a
    // flock() on a `<db>.lock` sidecar file (kernel releases on
    // process exit, clean or not).
    if (!instance_lock_.try_acquire(state_.db_path)) {
        wxMessageBox("Another Elfeed2 instance is already running "
                     "against this database.",
                     "Elfeed2", wxOK | wxICON_INFORMATION);
        return false;
    }
    // elfeed_init keeps log lines from before the DB opened.
    if (!instance_lock_.warning().empty())
        elfeed_log(&state_, LOG_ERROR, "%s",
                   instance_lock_.warning().c_str());

    std::string db_error = elfeed_init(&state_);

    main_frame_ = new MainFrame(&state_);
    main_frame_->Show(true);
    // Run on rather than quit: the user can still read feeds, and the
    // Log panel holds the details. But say so up front, since a GUI
    // launch has no visible stderr and an empty window with
    // working fetches would otherwise hide that nothing persists.
    if (!db_error.empty())
        wxMessageBox(wxString::FromUTF8(db_error), "Elfeed2",
                     wxOK | wxICON_WARNING, main_frame_);
    return true;
}

int ElfeedApp::OnExit()
{
    elfeed_shutdown(&state_);
    return 0;
}
