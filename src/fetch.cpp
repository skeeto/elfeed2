// Feed fetch orchestration. Pulls feed URLs from app->feeds, hands them
// to a thread pool running http_fetch(), pushes results into app->fetch_inbox.
// The UI thread drains the inbox from fetch_process_results().

#include "elfeed.hpp"
#include "http.hpp"
#include "util.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <iterator>
#include <mutex>
#include <thread>

#include <wx/log.h>
#include <wx/regex.h>

namespace {

// timeout is copied in by fetch_all: Reload Config rewrites
// app->fetch_timeout on the UI thread while workers run.
void worker_loop(Elfeed *app, std::string user_agent, int timeout)
{
    for (;;) {
        if (!app->fetch_running.load()) break;

        FetchJob job;
        {
            std::lock_guard lock(app->fetch_queue_mutex);
            if (app->fetch_queue.empty()) break;
            job = std::move(app->fetch_queue.front());
            app->fetch_queue.pop();
        }

        HttpRequest req;
        req.url = job.url;
        req.etag = job.etag;
        req.last_modified = job.last_modified;
        req.user_agent = user_agent;
        req.timeout_seconds = timeout;
        req.active = &app->fetch_running;
        // Feed URLs come from the user's config, so an intranet feed
        // keeps working with Windows integrated authentication.
        req.allow_autologon = true;
        HttpResponse resp;
        try {
            resp = http_fetch(req);
        } catch (const std::exception &e) {
            // http_fetch catches its own; this is the last line before
            // std::terminate, and the bookkeeping below must still run
            // or fetch_live never reaches zero.
            resp = HttpResponse{};
            resp.error = e.what();
        }

        FetchResult r;
        r.url = std::move(job.url);
        r.status_code = resp.status;
        r.body = std::move(resp.body);
        r.etag = std::move(resp.etag);
        r.last_modified = std::move(resp.last_modified);
        r.final_url = std::move(resp.final_url);
        r.error = std::move(resp.error);

        {
            std::lock_guard lock(app->fetch_mutex);
            app->fetch_inbox.push_back(std::move(r));
        }
        app->fetches_active--;
        app_wake_ui(app);
    }

    // Last worker out clears the "running" flag and wakes the UI one
    // more time so it can see the final state.
    if (--app->fetch_live == 0) {
        app->fetch_running = false;
        app_wake_ui(app);
    }
}

} // namespace

void fetch_all(Elfeed *app)
{
    if (app->fetch_running.load()) return;
    if (app->feeds.empty()) return;

    // Initialize HTTP subsystem (loads CA bundle on POSIX)
    std::string err = http_init();
    if (!err.empty())
        elfeed_log(app, LOG_ERROR, "http_init: %s", err.c_str());

    int total;
    {
        std::lock_guard lock(app->fetch_queue_mutex);
        // Should already be empty (workers drain to empty before
        // exiting, the running flag prevents concurrent
        // fetch_all), but a defensive clear keeps a stalled prior
        // run from leaking jobs into a fresh batch.
        std::queue<FetchJob>().swap(app->fetch_queue);
        for (auto &feed : app->feeds) {
            FetchJob job;
            job.url = feed.url;
            job.etag = feed.etag;
            job.last_modified = feed.last_modified;
            app->fetch_queue.push(std::move(job));
        }
        total = (int)app->fetch_queue.size();
    }

    elfeed_log(app, LOG_INFO, "Fetching %d feeds", total);
    for (auto &feed : app->feeds)
        elfeed_log(app, LOG_REQUEST, "%s", feed.url.c_str());

    app->fetch_running = true;
    // Also set here, not only when a wake observes fetch_running: a
    // batch that fails instantly (offline, connection refused) can
    // finish before the first wake is handled, and then no wake would
    // ever see it running and last_fetch would never be stamped.
    app->last_fetch_seen_running = true;
    app->fetches_total = total;
    app->fetches_active = total;

    // Reap any previous workers that may still be joinable
    for (auto &t : app->fetch_workers)
        if (t.joinable()) t.join();
    app->fetch_workers.clear();

    int nworkers = std::min(app->max_connections, total);
    if (nworkers < 1) nworkers = 1;
    app->fetch_live = nworkers;

    std::string user_agent = elfeed_user_agent();

    for (int i = 0; i < nworkers; i++)
        app->fetch_workers.emplace_back(worker_loop, app, user_agent,
                                        app->fetch_timeout);
}

void fetch_stop(Elfeed *app)
{
    app->fetch_running = false;
    // Workers blocked in a read would otherwise hold up exit (and the
    // instance lock) until their timeouts expire.
    http_abort(&app->fetch_running);
    for (auto &t : app->fetch_workers)
        if (t.joinable()) t.join();
    app->fetch_workers.clear();
}

// Entity decoders (ours and pugixml's) turn "&#55357;&#56832;", which
// old CMS emoji encoders emit, into UTF-8-encoded surrogates. PCRE2
// rejects those as invalid UTF, so a rule silently failed to match the
// title. Re-pair them into the real code point, or replace a lone one
// with U+FFFD, for matching only.
static std::string fix_surrogates(const std::string &s)
{
    if (s.find('\xed') == std::string::npos) return s;
    auto surrogate = [&](size_t i) -> unsigned {
        if (i + 2 >= s.size()) return 0;
        unsigned char b0 = s[i], b1 = s[i + 1], b2 = s[i + 2];
        if (b0 != 0xED || b1 < 0xA0 || b1 > 0xBF || (b2 & 0xC0) != 0x80)
            return 0;
        return 0xD000 | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned hi = surrogate(i);
        if (!hi) {
            out += s[i++];
            continue;
        }
        unsigned lo = hi < 0xDC00 ? surrogate(i + 3) : 0;
        if (lo >= 0xDC00) {
            unsigned cp = 0x10000 + ((hi - 0xD800) << 10) + (lo - 0xDC00);
            out += char(0xF0 | (cp >> 18));
            out += char(0x80 | ((cp >> 12) & 0x3F));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
            i += 6;
        } else {
            out += "\xef\xbf\xbd";
            i += 3;
        }
    }
    return out;
}

// wxRegEx reports match-time errors (PCRE2 UTF errors, the match
// limit) through wxLogError, which on the UI thread means a modal
// dialog per wake. Capture them so they reach the app log instead.
class RuleLogCapture : public wxLog {
public:
    std::string text;
    RuleLogCapture() : prev_(wxLog::SetActiveTarget(this)) {}
    ~RuleLogCapture() override { wxLog::SetActiveTarget(prev_); }
    RuleLogCapture(const RuleLogCapture &) = delete;
    RuleLogCapture &operator=(const RuleLogCapture &) = delete;
protected:
    // DoLogRecord gets the bare message, without timestamp or prefix.
    void DoLogRecord(wxLogLevel, const wxString &msg,
                     const wxLogRecordInfo &) override
    {
        if (text.empty()) text = msg.utf8_string();
    }
private:
    wxLog *prev_;
};

// First error per rule, so a feed logs each broken rule once rather
// than once per entry.
using RuleErrors = std::vector<std::pair<const TagRule *, std::string>>;

// Rules run in config order after autotags, so a rule can strip a tag
// an earlier rule or `tag` added (`-unread` marks junk read on
// arrival). Only first sight matters: the DB upsert ignores tags for
// entries it already has, the same as for autotags.
static void apply_tag_rules(Entry &entry, const std::vector<TagRule> &rules,
                            RuleLogCapture &capture, RuleErrors &errors)
{
    if (rules.empty()) return;
    wxString title = wxString::FromUTF8(fix_surrogates(entry.title));
    wxString link = wxString::FromUTF8(fix_surrogates(entry.link));
    for (auto &rule : rules) {
        const wxString &text = rule.field == TagRule::TITLE ? title : link;
        capture.text.clear();
        bool match = rule.pattern->Matches(text);
        if (!capture.text.empty()) {
            bool seen = false;
            for (auto &e : errors) seen = seen || e.first == &rule;
            if (!seen) errors.emplace_back(&rule, capture.text);
        }
        if (!match) continue;
        if (rule.remove)
            entry.tags.erase(std::remove(entry.tags.begin(), entry.tags.end(),
                                         rule.tag),
                             entry.tags.end());
        else
            entry.tags.push_back(rule.tag);
    }
}

// Must match url_host in feed.cpp, which derives the entry namespace.
static std::string entry_namespace_host(const std::string &url)
{
    auto start = url.find("://");
    if (start == std::string::npos) return url;
    start += 3;
    auto end = url.find('/', start);
    if (end == std::string::npos) end = url.size();
    auto colon = url.find(':', start);
    if (colon != std::string::npos && colon < end) end = colon;
    return url.substr(start, end - start);
}

// Case-insensitive, as schemes are (RFC 3986 3.1).
static bool has_scheme(const std::string &url, const char *scheme)
{
    size_t n = strlen(scheme);
    if (url.size() < n + 3 || url.compare(n, 3, "://") != 0) return false;
    for (size_t i = 0; i < n; i++)
        if (std::tolower((unsigned char)url[i]) != scheme[i]) return false;
    return true;
}

bool fetch_results_pending(Elfeed *app)
{
    std::lock_guard lock(app->fetch_mutex);
    return !app->fetch_inbox.empty();
}

bool fetch_process_results(Elfeed *app)
{
    // Read before taking the inbox: the last worker clears
    // fetch_running only after its final push, so seeing it false
    // here means every result of the batch is in what we take.
    bool running_now = app->fetch_running.load();

    std::vector<FetchResult> results;
    {
        std::lock_guard lock(app->fetch_mutex);
        results = std::move(app->fetch_inbox);
        app->fetch_inbox.clear();
    }

    // Reap finished worker threads when the batch is over
    if (!running_now) {
        for (auto &t : app->fetch_workers)
            if (t.joinable()) t.join();
        app->fetch_workers.clear();
    }

    // Only changes the user can see count: an all-304 batch would
    // otherwise requery the listing and refresh the Feeds panel for
    // nothing.
    bool titles_changed = false;
    bool visible_change = false;

    // A full 200 costs about 0.1 ms per KB of feed, so a backlog of
    // big first-sight bodies (the first Fetch All after an import)
    // could hold the UI thread for seconds. Stop after a slice and
    // put the rest back; the caller resumes from a timer, which lets
    // native input and paint in between. At least one result per
    // call, so a single huge feed still makes progress.
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(15);
    size_t done = 0;
    for (; done < results.size(); done++) {
        if (done > 0 && std::chrono::steady_clock::now() >= deadline)
            break;
        FetchResult &r = results[done];
        Feed *feed = nullptr;
        for (auto &f : app->feeds) {
            if (f.url == r.url) { feed = &f; break; }
        }
        if (!feed) continue;

        if (!r.error.empty()) {
            elfeed_log(app, LOG_ERROR, "%s: %s", r.url.c_str(),
                       r.error.c_str());
            feed->failures++;
            db_update_feed(app, *feed);
            continue;
        }

        if (r.status_code == 304) {
            elfeed_log(app, LOG_INFO, "%s: 304 Not Modified", r.url.c_str());
            feed->last_update = (double)time(nullptr);
            db_update_feed(app, *feed);
            continue;
        }

        // Anything outside 2xx (except 304 above) is an error. That
        // now includes 3xx — with manual redirect following we can
        // surface a 301/302/307 to the caller when the redirect chain
        // hit max_redirects or a server sent 3xx with no Location.
        if (r.status_code < 200 || r.status_code >= 300) {
            elfeed_log(app, LOG_ERROR, "%s: HTTP %d", r.url.c_str(),
                       r.status_code);
            feed->failures++;
            db_update_feed(app, *feed);
            continue;
        }

        elfeed_log(app, LOG_SUCCESS, "%s: HTTP %d (%zu bytes)",
                   r.url.c_str(), r.status_code, r.body.size());

        // Identity stays with the configured URL; relative links
        // follow the redirect to where the body really lives.
        auto parsed = parse_feed(r.url, r.final_url, r.body);
        // A body that isn't a feed (malformed XML, an HTML or XHTML
        // page served with 200) is a failure like any HTTP error.
        // Return before the title, validators or canonical_url are
        // touched: stored validators would make every later fetch a
        // 304 and pin the broken state until the server's copy
        // changed.
        if (!parsed.error.empty()) {
            elfeed_log(app, LOG_ERROR, "%s: %s", r.url.c_str(),
                       parsed.error.c_str());
            feed->failures++;
            db_update_feed(app, *feed);
            continue;
        }
        elfeed_log(app, LOG_INFO, "%s: parsed \"%s\" (%zu entries)",
                   r.url.c_str(), parsed.feed_title.c_str(),
                   parsed.entries.size());
        if (parsed.truncated)
            elfeed_log(app, LOG_ERROR,
                       "%s: more than %zu entries, the rest were dropped",
                       r.url.c_str(), parsed.entries.size());

        RuleErrors rule_errors;
        {
            RuleLogCapture capture;
            for (auto &entry : parsed.entries) {
                entry.tags.push_back("unread");
                for (auto &tag : feed->autotags)
                    entry.tags.push_back(tag);
                apply_tag_rules(entry, app->tag_rules, capture, rule_errors);
                apply_tag_rules(entry, feed->tag_rules, capture, rule_errors);
                std::sort(entry.tags.begin(), entry.tags.end());
                entry.tags.erase(std::unique(entry.tags.begin(),
                                              entry.tags.end()),
                                  entry.tags.end());
            }
        }
        for (auto &[rule, msg] : rule_errors)
            elfeed_log(app, LOG_ERROR, "%s: %s rule for tag \"%s\": %s",
                       r.url.c_str(),
                       rule->field == TagRule::TITLE ? "tag-title"
                                                     : "tag-link",
                       rule->tag.c_str(), msg.c_str());

        if (!parsed.feed_title.empty() && parsed.feed_title != feed->title) {
            feed->title = parsed.feed_title;
            titles_changed = true;
        }

        // Entries go in before the new validators are persisted: if
        // the process dies between the two writes, the next fetch is
        // a full 200 again rather than a 304 that hides these entries
        // for good. A feed never written by this path may have no row
        // yet, and entry.feed_url references it, so write one first
        // (still with the old validators).
        if (feed->last_update == 0 && feed->failures == 0)
            db_update_feed(app, *feed);
        bool entries_changed = false;
        bool stored = db_add_entries(app, parsed.entries, &entries_changed);
        visible_change |= entries_changed;

        // Both validators follow the latest full response. A stale
        // ETag the server no longer sends would otherwise ride along
        // with a fresh Last-Modified forever, and If-None-Match
        // overrides If-Modified-Since, so every fetch would be a 200.
        // But only once the entries are really stored: after a failed
        // write (disk full, I/O error) the new validators would turn
        // the next fetch into a 304 and those entries would never
        // arrive. Keeping the old ones makes it a full 200 again.
        if (stored) {
            feed->etag = r.etag;
            feed->last_modified = r.last_modified;
        }
        if (!r.final_url.empty() && r.final_url != r.url) {
            // Log only when the canonical URL first appears or
            // changes, so repeated fetches of a stable redirect
            // chain don't spam the log on every cycle.
            if (feed->canonical_url != r.final_url) {
                // Entries are keyed by the configured URL's host, so
                // following the advice across hosts would re-add every
                // item still in the feed as a new, unread duplicate.
                bool same_ns = entry_namespace_host(r.url) ==
                               entry_namespace_host(r.final_url);
                // POSIX follows an https to http redirect (WinHTTP is
                // told to as well), but recommending the cleartext
                // URL for the config would be bad advice.
                bool downgrade = has_scheme(r.url, "https") &&
                                 has_scheme(r.final_url, "http");
                elfeed_log(app, LOG_INFO, "%s -> %s%s", r.url.c_str(),
                           r.final_url.c_str(),
                           downgrade ? " (redirected to plain HTTP)"
                           : same_ns ? " (consider updating config)"
                                     : "");
            }
            if (feed->canonical_url != r.final_url) visible_change = true;
            feed->canonical_url = r.final_url;
        } else {
            // The redirect stopped (it was temporary, or the config
            // now names the target): drop the stale target so the
            // Feeds panel marker, Copy URL and Subscribe stop using
            // it. final_url is empty unless a redirect really
            // happened, on both backends.
            if (!feed->canonical_url.empty()) visible_change = true;
            feed->canonical_url.clear();
        }
        if (stored) {
            feed->failures = 0;
            feed->last_update = (double)time(nullptr);
        } else {
            feed->failures++;
        }
        db_update_feed(app, *feed);
    }
    bool more = done < results.size();
    if (more) {
        // At the front: results that arrived meanwhile are newer, and
        // two results for one feed must apply in order.
        std::lock_guard lock(app->fetch_mutex);
        app->fetch_inbox.insert(
            app->fetch_inbox.begin(),
            std::make_move_iterator(results.begin() + (ptrdiff_t)done),
            std::make_move_iterator(results.end()));
    }

    // A new self-declared title (or the first one) must reach the
    // display map. The reload scans every feed row ever stored, and
    // this runs on the UI thread once per wake, so skip it when no
    // title changed, as for 304s and errors.
    if (titles_changed) db_load_feed_titles(app);

    // Detect the running→done transition so we stamp last_fetch
    // exactly once per batch, regardless of whether any feed
    // actually had new entries. The observation chain is: (a)
    // fetch_all flips fetch_running true and sets
    // last_fetch_seen_running, (b) workers wake the UI with
    // running=true, (c) the last worker flips it false and wakes the
    // UI a final time. The batch is done only once its backlog is
    // drained too, so hold the transition while results remain.
    bool just_finished = false;
    if (!more) {
        just_finished = app->last_fetch_seen_running && !running_now;
        app->last_fetch_seen_running = running_now;
    }
    if (just_finished) {
        app->last_fetch = (double)time(nullptr);
        db_save_ui_state(app, "last_fetch",
                         std::to_string(app->last_fetch).c_str());
    }

    return visible_change || titles_changed || just_finished;
}
