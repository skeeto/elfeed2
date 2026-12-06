#ifndef ELFEED_HPP
#define ELFEED_HPP

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;
class wxEvtHandler;
class wxProcess;
class wxRegEx;

// --- Data model ---

struct Author {
    std::string name;
    std::string email;
    std::string uri;
};

struct Enclosure {
    std::string url;
    std::string type;
    int64_t length = 0;
};

struct Entry {
    std::string namespace_;
    std::string id;
    std::string feed_url;
    std::string title;
    std::string link;
    double date = 0;
    std::string content;
    std::string content_type;
    std::vector<Author> authors;
    std::vector<Enclosure> enclosures;
    std::vector<std::string> tags;
};

// A `tag-title` / `tag-link` config rule: when `pattern` matches the
// entry's title (or link) on first sight, add `tag`, or remove it if
// `remove`. Held through shared_ptr because wxRegEx is non-copyable
// and shared_ptr tolerates the incomplete type, so this header stays
// free of wx includes.
struct TagRule {
    enum Field { TITLE, LINK };
    Field field = TITLE;
    std::shared_ptr<const wxRegEx> pattern;
    std::string tag;
    bool remove = false;
};

struct Feed {
    std::string url;
    std::string title;        // self-declared by the feed
    std::string user_title;   // override from config; empty if none
    std::string author;
    std::string etag;
    std::string last_modified;
    std::string canonical_url;
    int failures = 0;
    double last_update = 0;
    std::vector<std::string> autotags;
    std::vector<TagRule> tag_rules;
};

// --- Filter ---

struct Filter {
    std::vector<std::string> must_have;
    std::vector<std::string> must_not_have;
    // Age bounds in seconds before the query runs, or with *_abs set,
    // a fixed Unix time from an @YYYY-MM-DD half: an absolute date
    // must not drift with a filter that stays applied for hours. Zero
    // means no bound either way. filter_cutoff turns one into a time.
    double after = 0;
    double before = 0;
    bool after_abs = false;
    bool before_abs = false;
    std::vector<std::string> matches;
    std::vector<std::string> not_matches;
    std::vector<std::string> feeds;
    // `==` terms: a feed URL, scheme optional, compared exactly. A
    // Feeds panel pick writes one, since `=` substrings also catch
    // sibling feeds (example.com/feed vs example.com/feed/podcast).
    // ORed with `feeds`.
    std::vector<std::string> exact_feeds;
    std::vector<std::string> not_feeds;
    int limit = 0;
};

// --- Download manager ---

enum class DownloadKind {
    Subprocess,   // yt-dlp (is_video) or curl (default) via wxProcess
    HttpDirect,   // our own http_download() into output_path
};

struct DownloadItem {
    int id = 0;
    std::string url;
    std::string title;
    std::string directory;
    // Full absolute path for HttpDirect kind, chosen at enqueue time.
    // Unused by subprocess downloads (they write wherever yt-dlp picks).
    std::string output_path;
    int failures = 0;
    // Steady-clock seconds before which a failed item isn't retried.
    double retry_at = 0;
    int priority = 0;
    std::string progress;
    std::string total;
    DownloadKind kind = DownloadKind::Subprocess;
    bool paused = false;
    bool slow = false;
    bool is_video = false;
};

// --- Fetch ---

// One feed-fetch unit of work. Sits in app->fetch_queue from
// fetch_all() until a worker pops it and turns it into a
// FetchResult on the inbox.
struct FetchJob {
    std::string url;
    std::string etag;
    std::string last_modified;
};

struct FetchResult {
    std::string url;
    int status_code = 0;
    std::string body;
    std::string etag;
    std::string last_modified;
    std::string final_url;
    std::string error;
};

// --- Log ---

enum LogKind { LOG_INFO, LOG_REQUEST, LOG_SUCCESS, LOG_ERROR };

struct LogEntry {
    LogKind kind;
    double time;
    std::string message;
};

// --- Application state ---

struct Elfeed {
    // Database
    sqlite3 *db = nullptr;
    std::string db_path;
    std::string config_path;

    // Config
    std::vector<Feed> feeds;
    std::string download_dir;
    std::string ytdlp_program = "yt-dlp";
    std::vector<std::string> ytdlp_args;
    std::string default_filter = "@6-months-ago +unread";
    int max_connections = 16;
    int fetch_timeout = 30;
    // Number of consecutive failures the download scheduler will
    // tolerate before giving up on an item. Items at the cap stay
    // in the queue (visible in the Downloads pane as "failed") so
    // the user can right-click → Retry to reset and try again.
    int max_download_failures = 5;
    // Days of log history to keep in the DB. Older rows are
    // purged on startup. Default 90; configurable via the
    // `log-retention-days` directive.
    int log_retention_days = 90;
    // Whether to fetch and inline images referenced from entry
    // content into the preview pane. Toggled by the `inline-images`
    // config directive. Disable on machines where wxImage decoding
    // is too slow to keep the UI responsive (old XP hardware, etc).
    // With this off the <img> tags in entry content stay untouched;
    // wxHtmlWindow can't load http(s) URLs directly so it displays
    // the broken-image placeholder. Content HTML in the DB is not
    // modified, so flipping this back on immediately restores
    // inline images on previously-viewed entries.
    bool inline_images = true;
    // Single-letter filter presets (from the `preset` config directive).
    // Key is the ASCII letter the user pressed; value is the filter
    // string to apply. Populated by config_load.
    std::unordered_map<char, std::string> presets;

    // Per-tag entry-list foreground colors (from the `color`
    // directive). Stored in config order so first-match-wins is
    // explicit: walked in order, the first tag we recognize on an
    // entry sets that entry's row colour. Color is packed 0xRRGGBB
    // — wxColour built at render time so this header stays free of
    // wxWidgets dependencies.
    std::vector<std::pair<std::string, uint32_t>> tag_colors;

    // `handler TAG PROGRAM ARGS...` directives, in config order so
    // the first match wins like tag_colors. 'b' on an entry carrying
    // TAG runs argv instead of the browser. argv is split at load
    // time so the feed-supplied link only ever fills a "{}" within an
    // element and can never add arguments of its own.
    struct Handler {
        std::string tag;
        std::vector<std::string> argv;
    };
    std::vector<Handler> handlers;

    // `tag-title` / `tag-link` rules written before the first feed
    // stanza apply to every feed, ahead of the feed's own rules.
    std::vector<TagRule> tag_rules;

    // Current view (populated by db_query_entries after filter changes)
    std::vector<Entry> entries;
    Filter current_filter;

    // URL → display title for every feed the DB knows about (subscribed
    // or not). Display code reads this; the source of truth is the DB.
    // COALESCE(title_user, title) at load time. Refreshed by
    // db_load_feed_titles() after config sync, fetch, or import.
    std::unordered_map<std::string, std::string> feed_titles;

    // Fetch
    std::mutex fetch_mutex;
    std::vector<FetchResult> fetch_inbox;
    std::atomic<int> fetches_active{0};
    std::atomic<int> fetches_total{0};
    std::vector<std::thread> fetch_workers;
    std::atomic<bool> fetch_running{false};
    // Pending work and the live-worker counter, owned here rather
    // than as per-call shared_ptrs because GCC 16's -Warray-bounds=
    // produces false positives chasing make_shared's inlined
    // _Sp_counted_ptr_inplace<...> control blocks. Owning these as
    // members also matches the rest of the fetch state and skips
    // a heap allocation per fetch_all run. fetch_queue is
    // populated by fetch_all under fetch_queue_mutex, drained by
    // workers under the same lock; fetch_live counts down to zero
    // on the last worker exit.
    std::mutex fetch_queue_mutex;
    std::queue<FetchJob> fetch_queue;
    std::atomic<int> fetch_live{0};

    // Epoch seconds when the last F5 / Fetch-All batch completed.
    // 0 means "never fetched". Persisted to ui_state so the "X
    // minutes ago" display survives restarts. The UI-thread-only
    // flag last_fetch_seen_running tracks whether a running batch
    // has transitioned to done since we last observed it, so
    // fetch_process_results can stamp last_fetch exactly once per
    // completed batch.
    double last_fetch = 0;
    bool   last_fetch_seen_running = false;

    // Downloads (all state is UI-thread-only; no mutex needed).
    // download_process is non-null while a child is running; it
    // deletes itself in OnTerminate after clearing this pointer.
    std::vector<DownloadItem> downloads;
    int download_next_id = 1;
    int download_active_id = 0;
    wxProcess *download_process = nullptr;

    // Inline image cache (preview pane). Worker threads fetch images
    // referenced by entry content and push results onto image_inbox;
    // the UI thread drains the inbox on wake, writes rows to
    // image_cache in the DB, then re-renders the active entry so the
    // newly-cached images appear as data: URIs.
    struct ImageInboxItem {
        std::string url;
        std::string mime;   // empty on fetch failure
        std::string bytes;
    };
    std::mutex image_mutex;
    std::vector<ImageInboxItem> image_inbox;
    // URLs queued, being fetched, or fetched but not yet drained from
    // image_inbox; dedupes fetch requests so re-renders and entries
    // sharing an image don't fetch it twice.
    std::unordered_set<std::string> image_in_flight;
    // URLs waiting for one of at most image_workers fetch threads, in
    // the order the shown entry wants them. Each render replaces it.
    std::deque<std::string> image_queue;
    int image_workers = 0;
    // URL -> time(nullptr) of its latest failed fetch, so the preview
    // pane shows a link rather than an invisible placeholder forever,
    // and retries are rate-limited. Session-only and UI thread only;
    // worker results reach it via image_inbox.
    std::unordered_map<std::string, int64_t> image_failed;
    // URL -> time(nullptr) this session last wrote its cache row's
    // last_used, to rate-limit those writes. UI thread only.
    std::unordered_map<std::string, int64_t> image_bumped;

    // Log
    std::mutex log_mutex;
    std::vector<LogEntry> log;
    // Count of log entries already written to the DB. The next
    // log_drain_to_db pass picks up at this index. Touched only
    // from the UI thread (drain happens there).
    size_t log_db_committed = 0;

    // Persistent UI toggles (saved to DB). Pane visibility lives in
    // the wxAUI perspective string under DB key "layout".
    bool log_show_info = true;
    bool log_show_requests = true;
    bool log_show_success = true;
    bool log_show_errors = true;
    bool log_auto_scroll = true;

    // Handler for wake events (the MainFrame). Read and written only on
    // the UI thread: app_wake_ui posts to wxTheApp, and the UI thread
    // forwards to this if it is still set.
    wxEvtHandler *event_sink = nullptr;
    // True while a wake is queued and not yet delivered, so a burst of
    // log lines or download chunks runs on_wake once, not once each.
    std::atomic<bool> wake_pending{false};

    // Image fetch threads are detached, since joining one at quit could
    // wait out a 30 s timeout, so they may outlive this struct. They
    // reach it only through `app` while holding `mutex`, and the
    // destructor nulls it. Keep this the last member: it must go before
    // anything a worker touches, event_sink included.
    struct ImageWorkerLink {
        std::mutex mutex;
        Elfeed *app;
    };
    struct ImageWorkerLinkOwner {
        std::shared_ptr<ImageWorkerLink> link;
        explicit ImageWorkerLinkOwner(Elfeed *app)
            : link(std::make_shared<ImageWorkerLink>())
        { link->app = app; }
        ~ImageWorkerLinkOwner()
        {
            std::lock_guard<std::mutex> g(link->mutex);
            link->app = nullptr;
        }
    };
    ImageWorkerLinkOwner image_link{this};
};

// Lifecycle
// Returns db_open's message: empty, or why the DB is unusable.
std::string elfeed_init(Elfeed *app);
void elfeed_shutdown(Elfeed *app);

// Database
// Returns an empty string on success, else a message for the user
// (also logged). After a failed open app->db is null; after a failed
// schema setup or on a read-only file it stays open for reading.
// A one-time rebuild of the full-text index after an upgrade can
// take minutes on a large database; `progress` hears how far along
// it is, (done, total), and is never called when there is no rebuild.
using DbProgress = std::function<void(long long done, long long total)>;
std::string db_open(Elfeed *app, const DbProgress &progress = {});
// Write entry `rowid` into entry_fts through `ins`, an INSERT (OR
// REPLACE) INTO entry_fts(rowid,title,link,content) VALUES (?,?,?,?),
// from `row`, a stepped SELECT whose first three columns are title,
// link and content. Every writer of the index goes through here so
// they all index the same text. Resets `ins`, not `row`.
bool db_fts_index_row(sqlite3_stmt *ins, long long rowid, sqlite3_stmt *row);
void db_close(Elfeed *app);
// Upsert a batch of entries in one transaction, all or nothing.
// Returns false (after logging) when nothing was stored, e.g. on a
// full disk, so callers can avoid recording validators for a batch
// that never landed. `changed`, if given, is set when the batch
// inserted an entry or rewrote one's title, link, content, authors
// or enclosures, i.e. when the entry list may look different.
bool db_add_entries(Elfeed *app, std::vector<Entry> &entries,
                    bool *changed = nullptr);
// `default_limit > 0` caps result rows when the filter itself
// doesn't specify `#N`. Used by the live-listing path to bound
// work to the visible viewport (plus scroll buffer) — classic
// Elfeed's "stop once the window is filled" trick. `#N` in the
// filter still wins when present.
//
// `ascending` flips the SQL ORDER BY from date DESC to date ASC.
// The caller passes true only when the listing's display sort is
// Date column ascending — that's the one configuration where the
// cap stays correctness-preserving without SQL streaming in
// display order. For non-date display sorts the caller already
// passes default_limit=0 (no cap), so the order doesn't matter.
void db_query_entries(Elfeed *app, const Filter &filter,
                      std::vector<Entry> &out,
                      int default_limit = 0,
                      bool ascending = false);
// Fill in authors and enclosures for a single Entry. The listing
// query deliberately skips these because they're needed only when
// an entry is actually shown (preview pane) or acted on (download
// / right-click-menu gating). Pulling them for every row of every
// live-typing requery was a non-trivial fraction of the filter
// stall on large DBs. Tags stay in the listing query since the
// entry list displays them.
void db_entry_load_details(Elfeed *app, Entry &e);
// Fill e.content and e.content_type, which db_query_entries leaves
// empty: only the preview pane reads them, and carrying every listed
// entry's body made each requery read and copy megabytes of HTML.
// Not part of db_entry_load_details, which the download action runs
// for each selected entry.
void db_entry_load_content(Elfeed *app, Entry &e);
// Pull just the `date` column for every entry with `date >= since`,
// unfiltered by anything else. Used by the Activity panel, which
// shows a whole-history cadence independent of the listing filter.
// `out` is not sorted; callers that need time order should sort.
void db_entry_dates_since(Elfeed *app, double since,
                          std::vector<double> &out);
// Newest entry date per feed_url, aggregated across the entry table.
// Used by the Feeds panel to surface "last new content" rather than
// "last fetch time" — a feed that was polled this morning but
// hasn't published in six months reads the same both ways only by
// coincidence. Feeds with zero entries are absent from the map.
void db_feed_newest_entry_dates(
    Elfeed *app, std::unordered_map<std::string, double> &out);
// Count of entries tagged `unread` per feed_url, for the Feeds
// panel's Unread column. Feeds with no unread entries are absent.
void db_feed_unread_counts(
    Elfeed *app, std::unordered_map<std::string, int64_t> &out);
// Remove `unread` from every entry stored under `url`, the configured
// feed URL. Returns the number of entries changed, or -1 after
// logging if the write failed. Touches only the DB: callers must
// requery app->entries.
int64_t db_feed_mark_read(Elfeed *app, const std::string &url);
// Count of unread entries per tag (each entry counts once under every
// tag it carries), for the Feeds panel's category headers. Tags with
// no unread entries are absent.
void db_tag_unread_counts(
    Elfeed *app, std::unordered_map<std::string, int64_t> &out);
// Remove `unread` from every entry tagged `tag`. Returns the number
// of entries changed, or -1 after logging on failure. Touches only
// the DB, like db_feed_mark_read.
int64_t db_tag_mark_read(Elfeed *app, const std::string &tag);
// Add each configured feed's autotags to all of its existing entries,
// which the fetch path tags only on first sight. Returns the number
// of distinct entries that gain at least one tag; with `dry_run` the
// DB is left untouched and the count is what would happen. A failure
// is logged and returns -1, with the DB unchanged. Touches only the
// DB: callers must requery app->entries.
int64_t db_apply_autotags(Elfeed *app, bool dry_run);
// Empty the image cache and VACUUM the DB. Returns approximate
// bytes freed (file-size delta before → after), or -1 after logging
// if clearing the image cache or VACUUM failed (in the latter case
// the image cache is gone anyway). Blocks on the
// UI thread while running — VACUUM rebuilds the whole file, so
// call under a wxBusyInfo for visible feedback.
int64_t db_reclaim_space(Elfeed *app);
// Delete the entries (with their tags, authors, enclosures and index
// documents) and feed rows of every feed the config no longer names,
// keeping those under a configured feed's canonical_url. The user's
// own tags on a doomed entry move to a kept entry with the same link,
// if any. One transaction; with `dry_run` the DB is untouched and `out` is what
// would go. False after logging on failure, with the DB unchanged.
// Frees pages for reuse without shrinking the file: db_reclaim_space
// does that. Callers must reload feed titles and requery.
struct PurgeCounts {
    int64_t entries = 0;
    int64_t feeds = 0;
    // Entries among them with a tag other than unread or one the
    // config assigns, and no kept copy (same link) to carry it to.
    int64_t tagged = 0;
    // Dry run only: those tags, most used first.
    std::vector<std::string> tags;
    // Dry run only: (feed URL, entry count) per feed with entries,
    // largest first, so the confirmation can name what goes.
    std::vector<std::pair<std::string, int64_t>> by_feed;
};
bool db_purge_unsubscribed(Elfeed *app, bool dry_run, PurgeCounts &out);
// The tag writers return false after logging when the write failed,
// in which case the DB still has the old tags.
bool db_tag(Elfeed *app, const std::string &ns, const std::string &id,
            const std::string &tag);
bool db_untag(Elfeed *app, const std::string &ns, const std::string &id,
              const std::string &tag);
// Add (add=true) or remove every tag in `tags` on every entry, in one
// transaction, so tagging a long visual range costs a single fsync.
// All or nothing.
bool db_tag_entries(Elfeed *app, const std::vector<const Entry *> &entries,
                    const std::vector<std::string> &tags, bool add);
// Every distinct tag in use, sorted, for tag-entry completion.
void db_all_tags(Elfeed *app, std::vector<std::string> &out);
void db_update_feed(Elfeed *app, const Feed &feed);
void db_load_feeds(Elfeed *app);
// Move the entries of each feed no longer in the config over to the
// configured URL that replaced it: the one its last fetch redirected
// to, the one db_add_entries moved its entries to, or the uploads
// playlist of the same YouTube channel. Run after the config's feeds
// have rows (db_set_user_title). Returns the number of entries moved.
int64_t db_reattach_redirected(Elfeed *app);
// Set or clear the user-supplied title override for `url`. An empty
// title clears it (NULL in the DB), so the display falls back to the
// self-declared title from the feed XML.
void db_set_user_title(Elfeed *app, const std::string &url,
                       const std::string &title);
// Refresh app->feed_titles from the DB.
void db_load_feed_titles(Elfeed *app);
void db_save_ui_state(Elfeed *app, const char *key, const char *value);
std::string db_load_ui_state(Elfeed *app, const char *key);

// Log persistence. db_log_load reads the newest `max_rows` entries
// with time >= since_epoch into `out`, ordered chronologically. db_log_save
// appends a batch, all or nothing, and returns false if it wasn't
// stored (true with no database open: nothing to store). db_log_purge deletes entries older than
// older_than_epoch. db_log_clear empties the table.
void db_log_load(Elfeed *app, double since_epoch, size_t max_rows,
                 std::vector<LogEntry> &out);
bool db_log_save(Elfeed *app, const std::vector<LogEntry> &entries);
void db_log_purge(Elfeed *app, double older_than_epoch);
void db_log_clear(Elfeed *app);

// Drain new in-memory log entries (since app->log_db_committed)
// to the DB. Holds log_mutex briefly to copy out the new range,
// then writes outside the lock. Safe to call frequently —
// returns immediately if nothing's new.
void log_drain_to_db(Elfeed *app);

// Config
void config_load(Elfeed *app);

// Write the embedded sample config to `path`, replacing anything
// there. Used for first-launch seeding, and by Edit Config when the
// file is missing so the editor opens a real file with examples.
bool config_write_sample(const std::string &path);

// Clear config-derived state (feeds subscription list, presets,
// ytdlp args, globals) and re-run config_load. Re-hydrates feed
// metadata from the DB and refreshes feed_titles. The caller is
// responsible for telling the UI to re-render.
void config_reload(Elfeed *app);

// Feed parsing
struct FeedParseResult {
    std::string feed_title;
    std::string feed_author;
    std::vector<Entry> entries;
    // Non-empty when the body is not a usable feed: malformed XML, or
    // well-formed XML that isn't Atom/RSS (a "blog moved" XHTML page,
    // an XML error document, OPML). The fetcher should treat this like
    // an HTTP error rather than a successful fetch with zero entries,
    // and not store the validators, or later 304s pin the bad state.
    // An empty <feed/> or channel is a valid feed and leaves it empty.
    std::string error;
    // Set when the feed had more entries than one parse keeps; the
    // rest are dropped and the fetcher should say so in the log.
    bool truncated = false;
};
// `url` is the configured feed URL: entries are keyed by it. Relative
// links and content URLs resolve against `base_url`, the URL the body
// was really served from after redirects (empty: same as `url`).
FeedParseResult parse_feed(const std::string &url, const std::string &base_url,
                           const std::string &xml_body);
// The entry namespace parse_feed gives entries of the feed at `url`:
// its host, or the whole URL when it has none.
std::string url_to_namespace(const std::string &url);

// HTML
std::string html_strip(const std::string &html);
// The words a reader sees in entry content, for the full-text index:
// html_strip, minus comments and <script>/<style> bodies.
std::string html_index_text(const std::string &html);
std::string elfeed_cleanup(const std::string &s);
// Replace invalid UTF-8 with U+FFFD, joining CESU-8 surrogate pairs.
std::string utf8_sanitize(const std::string &s);
bool utf8_valid(const std::string &s);
std::string windows1252_to_utf8(const std::string &s);

// Filter
Filter filter_parse(const std::string &expr);
// The earliest (or with `before`, latest) entry date a bound allows,
// as of `now`. Only meaningful for a non-zero bound.
double filter_cutoff(const Filter &f, bool before, double now);
// The `==` term (after the prefix) that selects `feed_url`: the URL
// minus its scheme.
std::string filter_feed_term(const std::string &feed_url);
// Whether `feed_url` is what the `==` term `term` names.
bool filter_feed_term_matches(const std::string &feed_url,
                              const std::string &term);
// `expr` with every `=` and `==` token, and every `+tag` token whose
// tag is in `categories`, removed and `token` (e.g. "==feed" or
// "+tag") appended (nothing appended when `token` is empty). Other
// tokens keep their order. Rewrites the filter for a Feeds panel pick.
std::string filter_replace_scope(const std::string &expr,
                                 const std::vector<std::string> &categories,
                                 const std::string &token);

// Downloads
void download_enqueue(Elfeed *app, const std::string &url,
                      const std::string &title, bool is_video);
// Enqueue an HTTP-direct download (used for RSS enclosures like
// podcasts). `output_path` is the exact destination, already
// disambiguated by the caller.
void download_enqueue_http(Elfeed *app, const std::string &url,
                           const std::string &title,
                           const std::string &output_path);
void download_tick(Elfeed *app);
void download_remove(Elfeed *app, int id);
void download_pause(Elfeed *app, int id);
// Reset the failures counter on `id` and unpause it so the next
// download_tick will reconsider it. No-op if `id` doesn't match an
// item in the queue. Used by the Downloads pane's Retry action.
void download_retry(Elfeed *app, int id);
void download_stop(Elfeed *app);

// Fetching
void fetch_all(Elfeed *app);
void fetch_stop(Elfeed *app);
// Drain the worker->UI inbox. Returns true when something visible
// changed (entries stored or rewritten, a feed title or redirect
// target changed) or the batch just finished, so the caller knows
// whether to requery the entry list and refresh the Feeds panel.
// 304s and errors alone return false. Each call works for a bounded
// time and leaves the rest in the inbox: when fetch_results_pending
// is then true the caller must call again soon, from a timer so
// native input gets in between, since no further wake is coming for
// results already queued.
bool fetch_process_results(Elfeed *app);
bool fetch_results_pending(Elfeed *app);

// Logging.
// `gnu_printf` (rather than `printf`) so the format-string check
// uses C99/GNU rules. On mingw the `printf` archetype maps to
// `ms_printf`, which doesn't recognise %zu / %ll and warns on
// every elfeed_log("%zu …", size_t). On GCC `gnu_printf` is the
// right archetype; Apple Clang doesn't recognise it but its plain
// `printf` archetype already follows C99 rules, so guard the
// switch behind the GCC version macro.
#if defined(__GNUC__) && !defined(__clang__)
#  define ELFEED_LOG_FMT format(gnu_printf, 3, 4)
#else
#  define ELFEED_LOG_FMT format(printf, 3, 4)
#endif
void elfeed_log(Elfeed *app, LogKind kind, const char *fmt, ...)
    __attribute__((ELFEED_LOG_FMT));

// Post a "UI needs update" event to the main frame. Worker-thread safe.
// Implemented in app.cpp where wxWidgets headers are in scope.
void app_wake_ui(Elfeed *app);

#endif
