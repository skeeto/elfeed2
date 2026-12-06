#include "elfeed.hpp"
#include "util.hpp"

#include <wx/filename.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <regex>
#include <unordered_set>

#include <sqlite3.h>

static const char *schema_sql = R"(
CREATE TABLE IF NOT EXISTS feed (
    url           TEXT PRIMARY KEY,
    -- title is the feed's self-declared title (from the feed XML).
    -- title_user is the user's override from config; takes precedence
    -- at display time. Display uses COALESCE(title_user, title, url).
    title         TEXT,
    title_user    TEXT,
    author        TEXT,
    etag          TEXT,
    last_modified TEXT,
    canonical_url TEXT,
    failures      INTEGER DEFAULT 0,
    last_update   REAL
);

CREATE TABLE IF NOT EXISTS entry (
    namespace    TEXT NOT NULL,
    id           TEXT NOT NULL,
    feed_url     TEXT NOT NULL REFERENCES feed(url),
    title        TEXT,
    link         TEXT,
    date         REAL NOT NULL,
    content      TEXT,
    content_type TEXT,
    PRIMARY KEY (namespace, id)
);

-- Declared ascending with descending tiebreaks: a reverse scan
-- yields the newest-first listing order (date DESC, namespace, id),
-- and new entries, which nearly always carry the newest date, append
-- at the right edge. Declared (date DESC, ...) every insert split a
-- page at the left edge, which leaves pages half empty and the index
-- twice its size. db_open drops an index of the old shape.
CREATE INDEX IF NOT EXISTS idx_entry_date
    ON entry(date ASC, namespace DESC, id DESC);
-- date rides along so the per-feed MAX(date) in
-- db_feed_newest_entry_dates is a covering scan instead of a table
-- seek per entry. This replaced idx_entry_feed(feed_url), which
-- CREATE ... IF NOT EXISTS would never redefine in place, hence the
-- new name and the DROP.
CREATE INDEX IF NOT EXISTS idx_entry_feed_date ON entry(feed_url, date);
DROP INDEX IF EXISTS idx_entry_feed;

CREATE TABLE IF NOT EXISTS entry_tag (
    namespace TEXT NOT NULL,
    entry_id  TEXT NOT NULL,
    tag       TEXT NOT NULL,
    PRIMARY KEY (namespace, entry_id, tag),
    FOREIGN KEY (namespace, entry_id) REFERENCES entry(namespace, id)
);

CREATE INDEX IF NOT EXISTS idx_tag ON entry_tag(tag);

CREATE TABLE IF NOT EXISTS entry_author (
    namespace TEXT NOT NULL,
    entry_id  TEXT NOT NULL,
    seq       INTEGER NOT NULL,   -- preserves source order
    name      TEXT,
    email     TEXT,
    uri       TEXT,
    PRIMARY KEY (namespace, entry_id, seq),
    FOREIGN KEY (namespace, entry_id) REFERENCES entry(namespace, id)
);

CREATE TABLE IF NOT EXISTS entry_enclosure (
    namespace TEXT NOT NULL,
    entry_id  TEXT NOT NULL,
    seq       INTEGER NOT NULL,
    url       TEXT,
    type      TEXT,
    length    INTEGER,
    PRIMARY KEY (namespace, entry_id, seq),
    FOREIGN KEY (namespace, entry_id) REFERENCES entry(namespace, id)
);

CREATE TABLE IF NOT EXISTS ui_state (
    key   TEXT PRIMARY KEY,
    value TEXT
);

-- Inline-image cache for the preview pane. Images referenced by
-- <img src="http(s)://..."> inside entry content are fetched once
-- and stored here, then served to wxHtmlWindow as data: URIs.
-- last_used is bumped on every cache hit; LRU eviction keeps total
-- blob bytes under image_cache's configured cap.
CREATE TABLE IF NOT EXISTS image_cache (
    url       TEXT PRIMARY KEY,
    mime_type TEXT NOT NULL,
    bytes     BLOB NOT NULL,
    size      INTEGER NOT NULL,   -- duplicate of length(bytes), but
                                  -- stored after the blob, so reading
                                  -- it walks the overflow chain:
                                  -- SUM(length(bytes)) is the cheap
                                  -- total (read from the header)
    last_used REAL NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_image_cache_lru
    ON image_cache(last_used);

-- Log entries persisted across runs. UI thread drains the in-memory
-- log into this table on every wake; startup loads back the last
-- log_retention_days worth and purges anything older.
CREATE TABLE IF NOT EXISTS log_entry (
    time    REAL    NOT NULL,
    kind    INTEGER NOT NULL,
    message TEXT    NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_log_entry_time
    ON log_entry(time);

-- The full-text index, entry_fts, and its DELETE trigger are made by
-- db_open (fts_setup): its definition depends on the SQLite version,
-- and replacing an older one means rebuilding it.

-- INSERT and UPDATE triggers once mirrored entry writes into
-- entry_fts. A trigger makes the entry upsert a multi-write
-- statement with a statement journal, and opening one inside a
-- transaction makes FTS5 flush its pending data, so every entry
-- became its own index segment: a classic import took three times
-- as long. db_add_entries now writes the index itself after all row
-- writes in a batch.
DROP TRIGGER IF EXISTS entry_fts_ai;
DROP TRIGGER IF EXISTS entry_fts_au;
)";

// PRAGMA user_version once entry_fts holds what fts_setup builds.
// Version 0 indexed raw HTML, so markup words ("class", "href")
// matched nearly every entry and "Caf&eacute;" was never "café".
static const int fts_index_version = 1;

// Full-text search index over every entry's title + link + content,
// keyed by entry rowid. The two writers of entry rows, db_add_entries
// and the classic importer (elfeed_import.cpp), index through
// db_fts_index_row at the end of each transaction; the DELETE trigger
// covers removals. The default unicode61 tokenizer case-folds and
// splits on unicode word boundaries, which matches what a feed
// reader's bare keyword filter wants.
//
// Contentless: nothing reads the indexed text back (only MATCH and
// the rowid join), and a stored copy was over a third of the file.
// contentless_delete, needed for refetch updates and the trigger,
// arrived in SQLite 3.43; an older system library (DEPS=LOCAL) gets
// the plain table that keeps its copy.
static std::string fts_create_sql(bool contentless)
{
    return std::string(
        "CREATE VIRTUAL TABLE entry_fts USING fts5("
        "title, link, content, tokenize='unicode61'") +
        (contentless ? ", content='', contentless_delete=1" : "") + ")";
}

static const char *fts_trigger_sql =
    "CREATE TRIGGER IF NOT EXISTS entry_fts_ad AFTER DELETE ON entry"
    " BEGIN DELETE FROM entry_fts WHERE rowid = old.rowid; END";

bool db_fts_index_row(sqlite3_stmt *ins, long long rowid, sqlite3_stmt *row)
{
    // Only content is HTML. Titles were stripped and decoded at parse
    // time, so a "<canvas>" left in one is text the reader sees, and
    // stripping again would make it unfindable.
    auto *content = (const char *)sqlite3_column_text(row, 2);
    std::string text = content ? html_index_text(content) : std::string();
    sqlite3_bind_int64(ins, 1, rowid);
    sqlite3_bind_value(ins, 2, sqlite3_column_value(row, 0));
    sqlite3_bind_value(ins, 3, sqlite3_column_value(row, 1));
    sqlite3_bind_text(ins, 4, text.data(), (int)text.size(), SQLITE_STATIC);
    int rc = sqlite3_step(ins);
    sqlite3_reset(ins);
    sqlite3_clear_bindings(ins);
    return rc == SQLITE_DONE;
}

// Create entry_fts, or rebuild it when it predates fts_index_version
// or could now be contentless. One transaction, with user_version set
// inside it: killed partway, the old index stays as it was and the
// next launch starts over.
static bool fts_setup(Elfeed *app, const DbProgress &progress,
                      std::string &err)
{
    sqlite3 *db = app->db;
    bool contentless = sqlite3_libversion_number() >= 3043000;

    std::string existing;
    int version = 0;
    {
        sqlite3_stmt *q = nullptr;
        if (sqlite3_prepare_v2(db,
                "SELECT sql FROM sqlite_master WHERE name='entry_fts'",
                -1, &q, nullptr) == SQLITE_OK &&
            sqlite3_step(q) == SQLITE_ROW) {
            auto *t = (const char *)sqlite3_column_text(q, 0);
            existing = t ? t : "";
        }
        sqlite3_finalize(q);
        if (sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &q, nullptr)
                == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW)
            version = sqlite3_column_int(q, 0);
        sqlite3_finalize(q);
    }
    bool stale = existing.empty() || version < fts_index_version ||
        (contentless &&
         existing.find("contentless_delete") == std::string::npos);
    if (!stale)
        return true;

    auto exec = [&](const std::string &sql) {
        char *e = nullptr;
        if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &e)
                == SQLITE_OK)
            return true;
        err = e ? e : sqlite3_errmsg(db);
        sqlite3_free(e);
        return false;
    };
    sqlite3_stmt *sel = nullptr, *ins = nullptr;
    auto fail = [&] {
        if (err.empty()) err = sqlite3_errmsg(db);
        sqlite3_finalize(sel);
        sqlite3_finalize(ins);
        if (!sqlite3_get_autocommit(db))
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        return false;
    };

    long long total = 0;
    {
        sqlite3_stmt *q = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT count(*) FROM entry", -1, &q,
                               nullptr) == SQLITE_OK &&
            sqlite3_step(q) == SQLITE_ROW)
            total = sqlite3_column_int64(q, 0);
        sqlite3_finalize(q);
    }
    // The steps after the row loop (dropping the old table first,
    // optimizing last) are each worth about a tenth of the rows.
    long long steps = total + total / 5;
    auto report = [&](long long done) {
        if (progress && total) progress(done, steps);
    };
    if (total)
        fprintf(stderr, "elfeed: rebuilding the full-text index…\n");
    report(0);

    if (!exec("BEGIN IMMEDIATE") ||
        !exec("DROP TABLE IF EXISTS entry_fts"))
        return fail();
    report(total / 10);
    if (!exec(fts_create_sql(contentless)))
        return fail();

    if (sqlite3_prepare_v2(db,
            "SELECT title, link, content, rowid FROM entry ORDER BY rowid",
            -1, &sel, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db,
            "INSERT INTO entry_fts(rowid,title,link,content)"
            " VALUES (?,?,?,?)", -1, &ins, nullptr) != SQLITE_OK)
        return fail();
    long long done = 0;
    int rc;
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        if (!db_fts_index_row(ins, sqlite3_column_int64(sel, 3), sel))
            return fail();
        if (++done % 512 == 0)
            report(total / 10 + done);
    }
    if (rc != SQLITE_DONE)
        return fail();
    sqlite3_finalize(sel);
    sqlite3_finalize(ins);
    sel = ins = nullptr;
    report(total / 10 + total);

    // Merging the segments the bulk insert left behind into one makes
    // the index smaller and its queries faster from the start.
    // fts_repair and fts_verified tracked the backfill this rebuild
    // replaces.
    if (!exec("INSERT INTO entry_fts(entry_fts) VALUES ('optimize')") ||
        !exec(fts_trigger_sql) ||
        !exec("DELETE FROM ui_state"
              " WHERE key IN ('fts_repair', 'fts_verified')") ||
        !exec("PRAGMA user_version = " +
              std::to_string(fts_index_version)) ||
        !exec("COMMIT"))
        return fail();
    report(steps);
    return true;
}

// --- Database operations ---

std::string db_open(Elfeed *app, const DbProgress &progress)
{
    // Honor a pre-set db_path (--db CLI option set it in OnInit).
    // Otherwise compute the default under user_data_dir/elfeed.db.
    if (app->db_path.empty()) {
        std::string dir = user_data_dir();
        make_directory(dir);
        app->db_path = dir + "/elfeed.db";
    } else {
        // For an explicit override, ensure the parent dir exists
        // so sqlite3_open can create the file there.
        wxFileName fn(wxString::FromUTF8(app->db_path));
        if (fn.HasName() && !fn.GetPath().empty())
            make_directory(fn.GetPath().utf8_string());
    }

    // Failures also go to the Log panel and back to the caller: a GUI
    // launch has no visible stderr, and otherwise the app would run on
    // with empty lists and silently drop every write.
    auto fail = [app](std::string msg) {
        fprintf(stderr, "elfeed: %s\n", msg.c_str());
        elfeed_log(app, LOG_ERROR, "%s", msg.c_str());
        return msg;
    };

#if defined(_WIN32) || defined(__APPLE__)
    // SQLite's Windows VFS takes UTF-8, and macOS file names are UTF-8.
    const char *open_path = app->db_path.c_str();
#else
    // wx made the directory with the name in the locale charset
    // (wxConvFileName), which under a legacy locale such as
    // ISO-8859-1 is not the UTF-8 db_path, while SQLite hands its
    // argument to open() unchanged. Give it the same bytes wx used.
    // Identity under a UTF-8 or C locale; empty when the name can't
    // be represented, in which case UTF-8 is the best remaining guess.
    wxCharBuffer native = wxString::FromUTF8(app->db_path).fn_str();
    const char *open_path = native.length() ? native.data()
                                            : app->db_path.c_str();
#endif
    int rc = sqlite3_open(open_path, &app->db);
    if (rc != SQLITE_OK) {
        std::string msg = "Cannot open database " + app->db_path + ": " +
                          sqlite3_errmsg(app->db);
        // The handle of a failed open is only good for its error
        // message. Null it so every db_* guard sees "no database"
        // rather than failing each prepare.
        sqlite3_close(app->db);
        app->db = nullptr;
        return fail(msg);
    }

    sqlite3_exec(app->db, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
    // The bundled SQLite defaults to NORMAL in WAL mode
    // (SQLITE_DEFAULT_WAL_SYNCHRONOUS=1), but a DEPS=LOCAL system
    // library defaults to FULL and fsyncs on every commit, which
    // makes per-entry tag writes crawl. NORMAL in WAL mode can lose
    // the last commits on power loss but never corrupts.
    sqlite3_exec(app->db, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr);
    // SQLite never shrinks the WAL on its own, so after a VACUUM or a
    // classic import it would otherwise stay as large as the biggest
    // transaction until exit.
    sqlite3_exec(app->db, "PRAGMA journal_size_limit=67108864",
                 nullptr, nullptr, nullptr);
    sqlite3_exec(app->db, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr);
    // Only an outside writer (the sqlite3 shell, a script) can hold
    // the lock, since this app has one connection. Without a timeout
    // a write during its transaction fails at once, and a read mark
    // or tag edit is lost. Short, because it blocks the UI thread.
    sqlite3_busy_timeout(app->db, 2000);

    // Unused memory isn't allocated, but what a large listing touches
    // stays: up to 64 MiB. The listing walks more pages than the 2 MB
    // default holds, so each requery read them all back from the OS.
    sqlite3_exec(app->db, "PRAGMA cache_size=-65536",
                 nullptr, nullptr, nullptr);

    // CREATE INDEX IF NOT EXISTS never redefines an index, so drop
    // idx_entry_date if it still has its original (date DESC, ...)
    // shape and let schema_sql rebuild it, once, packed.
    {
        sqlite3_stmt *old = nullptr;
        bool stale = false;
        if (sqlite3_prepare_v2(app->db,
                "SELECT 1 FROM sqlite_master WHERE type='index'"
                " AND name='idx_entry_date' AND sql LIKE '%date DESC%'",
                -1, &old, nullptr) == SQLITE_OK) {
            stale = sqlite3_step(old) == SQLITE_ROW;
            sqlite3_finalize(old);
        }
        if (stale)
            sqlite3_exec(app->db, "DROP INDEX idx_entry_date",
                         nullptr, nullptr, nullptr);
    }

    // A file that isn't a database, or a system SQLite without FTS5,
    // fails here. The handle stays open, since reads may still work.
    char *err = nullptr;
    rc = sqlite3_exec(app->db, schema_sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::string msg = "Cannot set up database " + app->db_path + ": " +
                          (err ? err : sqlite3_errmsg(app->db));
        sqlite3_free(err);
        return fail(msg);
    }
    // SQLite falls back to read-only when the file isn't writable, and
    // the IF NOT EXISTS schema then succeeds without writing anything.
    if (sqlite3_db_readonly(app->db, "main") == 1)
        return fail("Database " + app->db_path + " is read-only;"
                    " nothing will be saved");

    // Without FTS5 (a system SQLite built without it) this fails,
    // and db_add_entries stores entries without indexing them.
    std::string fts_err;
    if (!fts_setup(app, progress, fts_err))
        return fail("Full-text index: " + fts_err);
    return {};
}

void db_close(Elfeed *app)
{
    if (app->db) {
        sqlite3_close(app->db);
        app->db = nullptr;
    }
}

// Prepare `sql`, logging the failure. Write paths use it so a lost
// write leaves a line in the Log panel instead of vanishing.
static bool prepare_logged(Elfeed *app, const char *what, const char *sql,
                           sqlite3_stmt **stmt)
{
    if (sqlite3_prepare_v2(app->db, sql, -1, stmt, nullptr) == SQLITE_OK)
        return true;
    elfeed_log(app, LOG_ERROR, "%s: prepare: %s", what,
               sqlite3_errmsg(app->db));
    return false;
}

// Step a write statement to completion and finalize it, logging the
// failure.
static bool step_logged(Elfeed *app, const char *what, sqlite3_stmt *stmt)
{
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    if (!ok)
        elfeed_log(app, LOG_ERROR, "%s: %s", what, sqlite3_errmsg(app->db));
    sqlite3_finalize(stmt);
    return ok;
}

void db_update_feed(Elfeed *app, const Feed &feed)
{
    if (!app->db) return;
    const char *sql =
        "INSERT INTO feed (url,title,author,etag,last_modified,"
        "canonical_url,failures,last_update) VALUES (?,?,?,?,?,?,?,?)"
        " ON CONFLICT(url) DO UPDATE SET"
        " title=excluded.title,author=excluded.author,"
        " etag=excluded.etag,last_modified=excluded.last_modified,"
        " canonical_url=excluded.canonical_url,"
        " failures=excluded.failures,last_update=excluded.last_update";
    sqlite3_stmt *stmt;
    if (!prepare_logged(app, "db update feed", sql, &stmt))
        return;
    sqlite3_bind_text(stmt, 1, feed.url.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, feed.title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, feed.author.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, feed.etag.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, feed.last_modified.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, feed.canonical_url.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 7, feed.failures);
    sqlite3_bind_double(stmt, 8, feed.last_update);
    step_logged(app, "db update feed", stmt);
}

void db_set_user_title(Elfeed *app, const std::string &url,
                       const std::string &title)
{
    if (!app->db) return;
    // UPSERT: create the row if it doesn't exist, otherwise update only
    // the title_user column. NULL when title is empty so the COALESCE
    // in db_load_feed_titles falls through to the self-declared title.
    const char *sql =
        "INSERT INTO feed (url,title_user) VALUES (?,?)"
        " ON CONFLICT(url) DO UPDATE SET title_user=excluded.title_user";
    sqlite3_stmt *stmt;
    if (!prepare_logged(app, "db set title", sql, &stmt))
        return;
    sqlite3_bind_text(stmt, 1, url.c_str(), -1, SQLITE_TRANSIENT);
    if (title.empty())
        sqlite3_bind_null(stmt, 2);
    else
        sqlite3_bind_text(stmt, 2, title.c_str(), -1, SQLITE_TRANSIENT);
    step_logged(app, "db set title", stmt);
}

void db_load_feed_titles(Elfeed *app)
{
    app->feed_titles.clear();
    if (!app->db) return;
    // user-set title overrides self-declared; both NULL → no entry.
    const char *sql =
        "SELECT url, COALESCE(NULLIF(title_user,''), NULLIF(title,''))"
        " FROM feed";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *url = (const char *)sqlite3_column_text(stmt, 0);
        const char *title = (const char *)sqlite3_column_text(stmt, 1);
        if (url && title && *title)
            app->feed_titles.emplace(url, title);
    }
    sqlite3_finalize(stmt);
}

void db_load_feeds(Elfeed *app)
{
    if (!app->db) return;
    const char *sql = "SELECT url,title,author,etag,last_modified,"
                      "canonical_url,failures,last_update FROM feed";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return;

    // Build a map of existing feeds by URL for fast lookup
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *url = (const char *)sqlite3_column_text(stmt, 0);
        if (!url) continue;
        // Find existing feed entry from config
        for (auto &f : app->feeds) {
            if (f.url == url) {
                if (auto *t = (const char *)sqlite3_column_text(stmt, 1))
                    f.title = t;
                if (auto *t = (const char *)sqlite3_column_text(stmt, 2))
                    f.author = t;
                if (auto *t = (const char *)sqlite3_column_text(stmt, 3))
                    f.etag = t;
                if (auto *t = (const char *)sqlite3_column_text(stmt, 4))
                    f.last_modified = t;
                if (auto *t = (const char *)sqlite3_column_text(stmt, 5))
                    f.canonical_url = t;
                f.failures = sqlite3_column_int(stmt, 6);
                f.last_update = sqlite3_column_double(stmt, 7);
                break;
            }
        }
    }
    sqlite3_finalize(stmt);
}

// The YouTube channel a feed URL is about, as the 22 characters after
// a channel id's "UC", or empty. An uploads playlist spells the same
// characters after "UU", or after "UU" and two letters for its
// variants (UULF long-form, UUSH shorts, UULV live).
static std::string youtube_channel(const std::string &url)
{
    if (url.find("youtube.com/feeds/videos.xml?") == std::string::npos)
        return {};
    auto param = [&](const char *key) -> std::string {
        size_t i = url.find(key);
        if (i == std::string::npos) return {};
        i += std::strlen(key);
        return url.substr(i, url.find('&', i) - i);
    };
    std::string v = param("channel_id=");
    if (v.size() == 24 && v.compare(0, 2, "UC") == 0)
        return v.substr(2);
    v = param("playlist_id=");
    if (v.compare(0, 2, "UU") != 0) return {};
    if (v.size() == 24) return v.substr(2);
    if (v.size() == 26) return v.substr(4);
    return {};
}

int64_t db_reattach_redirected(Elfeed *app)
{
    if (!app->db) return 0;
    // Following a "consider updating config" hint swaps the configured
    // URL for its redirect target. db_add_entries moves the entries
    // the new URL still serves, but older ones stay with the old,
    // now unconfigured URL, so the feed seems to lose its history: no
    // unread count, no Mark All as Read, absent from its == filter,
    // and deleted by Purge Unsubscribed Feeds. The old row's
    // canonical_url records where it redirected, which is the
    // evidence that the two are one feed; db_add_entries writes the
    // same when it moves an entry to a URL that never redirected
    // from it. Once moved, the old URL has no entries, so later runs
    // find nothing to do.
    //
    // Entries keep their namespace, the host they were fetched from,
    // so after a redirect across hosts whatever both URLs served is
    // already stored twice (fetch_process_results doesn't suggest that
    // edit, but substack-style moves happen). Those old copies stay
    // where they are, matched by link, rather than doubling up in the
    // feed's own listing; the rest of the history moves.
    std::unordered_set<std::string> configured;
    std::unordered_map<std::string, std::string> channels;
    for (auto &f : app->feeds) {
        configured.insert(f.url);
        // Several configured playlists of one channel (uploads and
        // shorts) leave the choice to the shortest id, the full
        // uploads list, then the first in the config.
        std::string c = youtube_channel(f.url);
        if (c.empty()) continue;
        auto [it, fresh] = channels.emplace(c, f.url);
        if (!fresh && f.url.size() < it->second.size()) it->second = f.url;
    }

    std::vector<std::pair<std::string, std::string>> moves;
    {
        sqlite3_stmt *q;
        if (sqlite3_prepare_v2(app->db,
                "SELECT url,canonical_url FROM feed",
                -1, &q, nullptr) != SQLITE_OK)
            return 0;
        while (sqlite3_step(q) == SQLITE_ROW) {
            auto *u = (const char *)sqlite3_column_text(q, 0);
            auto *c = (const char *)sqlite3_column_text(q, 1);
            if (!u || configured.count(u)) continue;
            if (c && *c && configured.count(c))
                moves.emplace_back(u, c);
            else if (!channels.empty())
                moves.emplace_back(u, std::string());
        }
        sqlite3_finalize(q);
    }

    // A YouTube channel feed replaced by its uploads playlist (the
    // playlist leaves out shorts and live streams; the channel feed
    // can't) never redirected, and the playlist serves only its
    // latest 15 videos, so db_add_entries leaves the rest behind
    // with no record. The channel id says they are one feed: in the
    // old URL, or for a user= URL, in the author URI every
    // one of its entries carries. A feed whose entries name several
    // channels is a playlist of other people's videos and stays put.
    // Matched by channel ahead of canonical_url, which a playlist
    // mixing channels could have claimed by sharing one video.
    if (!channels.empty()) {
        sqlite3_stmt *q;
        if (!prepare_logged(app, "reattach entries",
                "SELECT MIN(a.uri),MAX(a.uri) FROM entry e"
                " JOIN entry_author a"
                "  ON a.namespace=e.namespace AND a.entry_id=e.id"
                " WHERE e.feed_url=?", &q))
            return 0;
        for (auto &[from, to] : moves) {
            std::string c = youtube_channel(from);
            if (c.empty() &&
                from.find("youtube.com/feeds/videos.xml?") !=
                    std::string::npos) {
                sqlite3_bind_text(q, 1, from.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(q) == SQLITE_ROW) {
                    auto *lo = (const char *)sqlite3_column_text(q, 0);
                    auto *hi = (const char *)sqlite3_column_text(q, 1);
                    const char *mark = lo ? std::strstr(lo, "/channel/UC")
                                          : nullptr;
                    if (mark && hi && !std::strcmp(lo, hi) &&
                        std::strlen(mark + 11) == 22)
                        c = mark + 11;
                }
                sqlite3_reset(q);
            }
            auto it = c.empty() ? channels.end() : channels.find(c);
            if (it != channels.end()) to = it->second;
        }
        sqlite3_finalize(q);
        std::erase_if(moves, [](auto &m) { return m.second.empty(); });
    }
    if (moves.empty()) return 0;

    sqlite3_stmt *up;
    if (!prepare_logged(app, "reattach entries",
                        "UPDATE entry SET feed_url=?1 WHERE feed_url=?2"
                        " AND NOT EXISTS (SELECT 1 FROM entry d"
                        "  WHERE d.feed_url=?1 AND d.link=entry.link"
                        "  AND d.namespace<>entry.namespace)", &up))
        return 0;
    int64_t moved = 0;
    for (auto &[from, to] : moves) {
        sqlite3_bind_text(up, 1, to.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(up, 2, from.c_str(), -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(up);
        sqlite3_reset(up);
        if (rc != SQLITE_DONE) {
            elfeed_log(app, LOG_ERROR, "reattach entries of %s: %s",
                       from.c_str(), sqlite3_errmsg(app->db));
            continue;
        }
        int n = sqlite3_changes(app->db);
        moved += n;
        if (n > 0)
            elfeed_log(app, LOG_INFO, "%s: moved %d entries from %s,"
                       " its old URL", to.c_str(), n, from.c_str());
    }
    sqlite3_finalize(up);
    return moved;
}

namespace {

// Owns a prepared statement so every return path finalizes it. A
// leaked statement keeps the connection busy (sqlite3_close then
// fails with SQLITE_BUSY). sqlite3_finalize(nullptr) is a no-op.
struct Stmt {
    sqlite3_stmt *p = nullptr;
    Stmt() = default;
    Stmt(const Stmt &) = delete;
    Stmt &operator=(const Stmt &) = delete;
    ~Stmt() { sqlite3_finalize(p); }
    operator sqlite3_stmt *() const { return p; }
};

} // namespace

bool db_add_entries(Elfeed *app, std::vector<Entry> &entries, bool *changed)
{
    if (changed) *changed = false;
    if (!app->db || entries.empty()) return true;

    // Main row upsert. title/link/content can change on refetch; the
    // primary key (namespace,id) is stable. Date is deliberately NOT
    // updated: feeds with entries that have no published date make
    // the parser fall back to time(now), so every refetch would bump
    // the stored date forward and the entry would perpetually bubble
    // to the top of date-sorted views. Preserving first-sight date
    // also ignores the rare case where a feed corrects a published
    // date, which is an acceptable trade-off.
    //
    // NULL content never replaces stored content: the classic
    // importer carries none, and importing after a fetch would blank
    // every entry the two have in common. content_type follows
    // content so the pair stays consistent.
    //
    // The WHERE skips the write when nothing changed. Without it
    // SQLite rewrites the row anyway, and the entry's FTS document
    // gets re-tokenized, for every entry of every feed that answers
    // 200 instead of 304. sqlite3_changes() then reads 0, which is
    // how the FTS pass below knows to skip it. IS NOT rather than !=
    // because empty content and content_type are bound as NULL.
    const char *upsert =
        "INSERT INTO entry (namespace,id,feed_url,title,link,date,"
        "content,content_type)"
        " VALUES (?,?,?,?,?,?,?,?)"
        " ON CONFLICT(namespace,id) DO UPDATE SET"
        " title=excluded.title,link=excluded.link,"
        " content=COALESCE(excluded.content,content),"
        " content_type=CASE WHEN excluded.content IS NULL"
        "  THEN content_type ELSE excluded.content_type END"
        " WHERE title IS NOT excluded.title"
        "  OR link IS NOT excluded.link"
        "  OR (excluded.content IS NOT NULL AND"
        "   (content IS NOT excluded.content"
        "    OR content_type IS NOT excluded.content_type))";

    // Existence probe so we can tell INSERT from UPDATE on the upsert
    // above. SQLite reports the same `changes()` count for both paths,
    // so we precheck. This drives the merge rule: tags are applied
    // only on first sight of an entry — see elfeed-db.el's
    // elfeed-entry-merge, which preserves the existing entry's tag
    // set verbatim across a refetch. Without this, every refetch
    // would silently restore "unread" on entries the user has read.
    // Its rowid is the entry's FTS key when the upsert updates.
    const char *exists_sql =
        "SELECT rowid,feed_url FROM entry WHERE namespace=? AND id=?";

    // An existing entry moves to the fetching feed only when its
    // stored feed is no longer configured: the user replaced that URL
    // (a redirect target, a YouTube channel swapped for its uploads
    // playlist), and entries left behind would be missing from the
    // new feed's unread count, Mark All as Read and == filter. The
    // namespace is the host, so two configured feeds on one host can
    // share entries, and moving between those would swap ownership on
    // every fetch; first sight keeps them stable. A separate statement
    // rather than part of the upsert, whose changes() count decides
    // whether the FTS document is re-tokenized, and feed_url isn't in
    // the index.
    const char *move_sql = "UPDATE entry SET feed_url=? WHERE rowid=?";
    // The move is also the only evidence that the old URL and the new
    // are one feed when the old never redirected: the new URL serves
    // only its latest items, and the rest of the old history would
    // count as unsubscribed. Recording it as the old row's
    // canonical_url, where a redirect would have put it, lets
    // db_reattach_redirected move the rest. A target that is itself
    // configured stays, so two configured feeds sharing entries with
    // one old URL don't take turns claiming it.
    const char *claim_sel = "SELECT canonical_url FROM feed WHERE url=?";
    const char *claim_up = "UPDATE feed SET canonical_url=? WHERE url=?";

    // Tag insert is only used when an entry is new (see above).
    const char *tag_sql =
        "INSERT OR IGNORE INTO entry_tag (namespace,entry_id,tag)"
        " VALUES (?,?,?)";

    // Authors and enclosures come from the feed. When a refetched
    // entry's list differs from the stored one, wipe the rows for
    // this (namespace,entry_id) and re-insert, so a swapped list
    // leaves no stale rows. An unchanged list is left alone: deleting
    // and re-inserting it gave the rows new rowids and dirtied pages
    // for every entry of every feed that answered 200.
    const char *author_sel =
        "SELECT name,email,uri FROM entry_author"
        " WHERE namespace=? AND entry_id=? ORDER BY seq";
    const char *enc_sel =
        "SELECT url,type,length FROM entry_enclosure"
        " WHERE namespace=? AND entry_id=? ORDER BY seq";
    const char *author_del =
        "DELETE FROM entry_author WHERE namespace=? AND entry_id=?";
    const char *author_ins =
        "INSERT INTO entry_author (namespace,entry_id,seq,name,email,uri)"
        " VALUES (?,?,?,?,?,?)";
    const char *enc_del =
        "DELETE FROM entry_enclosure WHERE namespace=? AND entry_id=?";
    const char *enc_ins =
        "INSERT INTO entry_enclosure (namespace,entry_id,seq,url,type,length)"
        " VALUES (?,?,?,?,?,?)";

    // Single-row VALUES, not INSERT ... SELECT: a SELECT source makes
    // it a multi-write statement, which would flush FTS5's pending
    // data per entry all over again. REPLACE covers updated entries
    // and an entry seen twice in one batch.
    const char *fts_sel =
        "SELECT title,link,content FROM entry WHERE rowid=?";
    const char *fts_ins =
        "INSERT OR REPLACE INTO entry_fts(rowid,title,link,content)"
        " VALUES (?,?,?,?)";

    Stmt stmt, exists_stmt, move_stmt, claim_sel_stmt, claim_up_stmt;
    Stmt tag_stmt;
    Stmt auth_sel_stmt, auth_del_stmt, auth_ins_stmt;
    Stmt enc_sel_stmt, enc_del_stmt, enc_ins_stmt;
    Stmt fts_sel_stmt, fts_ins_stmt;

    // Without FTS5, db_open can't create entry_fts. Store entries anyway and
    // skip indexing: only bare-word filters need the index, and
    // rejecting every batch would store nothing at all.
    bool have_fts = false;
    {
        Stmt q;
        if (sqlite3_prepare_v2(app->db,
                "SELECT 1 FROM sqlite_master WHERE name='entry_fts'",
                -1, &q.p, nullptr) == SQLITE_OK)
            have_fts = sqlite3_step(q) == SQLITE_ROW;
    }

    // A database created with FTS5 but opened by a library without
    // it can't prepare even the entry upsert (the DELETE trigger
    // names entry_fts). Say so rather than dropping every entry
    // silently.
    auto prep = [&](const char *sql, Stmt &out) {
        if (sqlite3_prepare_v2(app->db, sql, -1, &out.p, nullptr)
            == SQLITE_OK)
            return true;
        elfeed_log(app, LOG_ERROR, "db add entries: prepare: %s",
                   sqlite3_errmsg(app->db));
        return false;
    };
    if (!prep(upsert, stmt) ||
        !prep(exists_sql, exists_stmt) ||
        !prep(move_sql, move_stmt) ||
        !prep(claim_sel, claim_sel_stmt) || !prep(claim_up, claim_up_stmt) ||
        !prep(tag_sql, tag_stmt) ||
        !prep(author_sel, auth_sel_stmt) ||
        !prep(author_del, auth_del_stmt) || !prep(author_ins, auth_ins_stmt) ||
        !prep(enc_sel, enc_sel_stmt) ||
        !prep(enc_del, enc_del_stmt) || !prep(enc_ins, enc_ins_stmt) ||
        (have_fts && (!prep(fts_sel, fts_sel_stmt) ||
                      !prep(fts_ins, fts_ins_stmt))))
        return false;

    // The batch is all or nothing. On SQLITE_FULL, SQLITE_IOERR and
    // the like SQLite may already have rolled the transaction back
    // and dropped to autocommit; carrying on would commit the rest
    // statement by statement, leaving entry rows without their
    // first-sight tags, which the existence probe then makes
    // permanent.
    auto fail = [&](const char *what) {
        elfeed_log(app, LOG_ERROR, "db add entries: %s: %s",
                   what, sqlite3_errmsg(app->db));
        if (!sqlite3_get_autocommit(app->db))
            sqlite3_exec(app->db, "ROLLBACK", nullptr, nullptr, nullptr);
        return false;
    };
    auto step = [](sqlite3_stmt *s) {
        int rc = sqlite3_step(s);
        sqlite3_reset(s);
        return rc == SQLITE_DONE || rc == SQLITE_ROW;
    };

    // The inserts bind empty strings, never NULL, but treat NULL as
    // empty anyway so rows written by anything else still compare.
    auto col = [](sqlite3_stmt *s, int i) {
        auto *t = (const char *)sqlite3_column_text(s, i);
        return std::string(t ? t : "");
    };
    // Whether the stored rows equal the parsed list: 1 equal, 0 not,
    // -1 on a read error.
    auto same_authors = [&](const Entry &e) {
        sqlite3_bind_text(auth_sel_stmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(auth_sel_stmt, 2, e.id.c_str(), -1, SQLITE_TRANSIENT);
        size_t i = 0;
        int rc, same = 1;
        while ((rc = sqlite3_step(auth_sel_stmt)) == SQLITE_ROW) {
            if (i >= e.authors.size() ||
                col(auth_sel_stmt, 0) != e.authors[i].name ||
                col(auth_sel_stmt, 1) != e.authors[i].email ||
                col(auth_sel_stmt, 2) != e.authors[i].uri) {
                same = 0;
                break;
            }
            i++;
        }
        sqlite3_reset(auth_sel_stmt);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) return -1;
        return same && i == e.authors.size() ? 1 : 0;
    };
    auto same_enclosures = [&](const Entry &e) {
        sqlite3_bind_text(enc_sel_stmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(enc_sel_stmt, 2, e.id.c_str(), -1, SQLITE_TRANSIENT);
        size_t i = 0;
        int rc, same = 1;
        while ((rc = sqlite3_step(enc_sel_stmt)) == SQLITE_ROW) {
            if (i >= e.enclosures.size() ||
                col(enc_sel_stmt, 0) != e.enclosures[i].url ||
                col(enc_sel_stmt, 1) != e.enclosures[i].type ||
                sqlite3_column_int64(enc_sel_stmt, 2) !=
                    (sqlite3_int64)e.enclosures[i].length) {
                same = 0;
                break;
            }
            i++;
        }
        sqlite3_reset(enc_sel_stmt);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) return -1;
        return same && i == e.enclosures.size() ? 1 : 0;
    };

    std::unordered_set<std::string> configured;
    for (auto &f : app->feeds) configured.insert(f.url);
    // Old URLs whose claim this batch already settled.
    std::unordered_set<std::string> claimed;

    if (sqlite3_exec(app->db, "BEGIN", nullptr, nullptr, nullptr)
        != SQLITE_OK)
        return fail("begin");

    // Reported only after COMMIT: a rolled-back batch changed nothing.
    bool any_change = false;

    // Rowids whose title, link or content was written, for the FTS
    // pass after the loop.
    std::vector<sqlite3_int64> fts_rowids;

    for (auto &e : entries) {
        // First-sight check: tags only flow through on INSERT, not on
        // UPDATE. Once a tag set exists for an entry, it's the user's
        // (and the database's) — fetched tags from a refetch are
        // discarded so the user's read state is preserved.
        sqlite3_bind_text(exists_stmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(exists_stmt, 2, e.id.c_str(), -1, SQLITE_TRANSIENT);
        int erc = sqlite3_step(exists_stmt);
        bool existed = erc == SQLITE_ROW;
        sqlite3_int64 rowid =
            existed ? sqlite3_column_int64(exists_stmt, 0) : 0;
        std::string stored_feed = existed ? col(exists_stmt, 1) : "";
        sqlite3_reset(exists_stmt);
        if (erc != SQLITE_ROW && erc != SQLITE_DONE)
            return fail("lookup");

        sqlite3_bind_text(stmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, e.id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, e.feed_url.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, e.title.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, e.link.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(stmt, 6, e.date);
        if (!e.content.empty())
            sqlite3_bind_text(stmt, 7, e.content.c_str(), -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(stmt, 7);
        if (!e.content_type.empty())
            sqlite3_bind_text(stmt, 8, e.content_type.c_str(), -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(stmt, 8);
        int urc = sqlite3_step(stmt);
        bool written = urc == SQLITE_DONE && sqlite3_changes(app->db) > 0;
        sqlite3_reset(stmt);
        if (urc != SQLITE_DONE) {
            // A constraint failure (say, a feed row that isn't there)
            // only aborts this statement, so skip the one entry and
            // keep the batch; its side-table rows would fail the
            // foreign key anyway.
            if ((urc & 0xff) == SQLITE_CONSTRAINT &&
                !sqlite3_get_autocommit(app->db)) {
                elfeed_log(app, LOG_ERROR, "db insert entry [%s %s]: %s",
                           e.namespace_.c_str(), e.id.c_str(),
                           sqlite3_errmsg(app->db));
                continue;
            }
            return fail("insert entry");
        }
        if (written && have_fts)
            fts_rowids.push_back(existed ? rowid
                                         : sqlite3_last_insert_rowid(app->db));
        any_change |= written || !existed;

        if (existed && stored_feed != e.feed_url &&
            configured.count(e.feed_url) && !configured.count(stored_feed)) {
            sqlite3_bind_text (move_stmt, 1, e.feed_url.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(move_stmt, 2, rowid);
            if (!step(move_stmt)) return fail("move entry");
            any_change = true;
            if (claimed.insert(stored_feed).second) {
                sqlite3_bind_text(claim_sel_stmt, 1, stored_feed.c_str(), -1, SQLITE_TRANSIENT);
                int crc = sqlite3_step(claim_sel_stmt);
                std::string target =
                    crc == SQLITE_ROW ? col(claim_sel_stmt, 0) : "";
                sqlite3_reset(claim_sel_stmt);
                if (crc != SQLITE_ROW && crc != SQLITE_DONE)
                    return fail("read old feed");
                if (crc == SQLITE_ROW && !configured.count(target)) {
                    sqlite3_bind_text(claim_up_stmt, 1, e.feed_url.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(claim_up_stmt, 2, stored_feed.c_str(), -1, SQLITE_TRANSIENT);
                    if (!step(claim_up_stmt)) return fail("record move");
                }
            }
        }

        if (!existed) {
            for (auto &tag : e.tags) {
                sqlite3_bind_text(tag_stmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(tag_stmt, 2, e.id.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(tag_stmt, 3, tag.c_str(), -1, SQLITE_TRANSIENT);
                if (!step(tag_stmt)) return fail("insert tag");
            }
        }

        int same = existed ? same_authors(e) : 1;
        if (same < 0) return fail("read authors");
        any_change |= !same;
        if (existed && !same) {
            sqlite3_bind_text(auth_del_stmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(auth_del_stmt, 2, e.id.c_str(), -1, SQLITE_TRANSIENT);
            if (!step(auth_del_stmt)) return fail("delete authors");
        }
        for (size_t i = 0; (!existed || !same) && i < e.authors.size(); i++) {
            const Author &a = e.authors[i];
            sqlite3_bind_text(auth_ins_stmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(auth_ins_stmt, 2, e.id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int (auth_ins_stmt, 3, (int)i);
            sqlite3_bind_text(auth_ins_stmt, 4, a.name.c_str(),  -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(auth_ins_stmt, 5, a.email.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(auth_ins_stmt, 6, a.uri.c_str(),   -1, SQLITE_TRANSIENT);
            if (!step(auth_ins_stmt)) return fail("insert author");
        }

        same = existed ? same_enclosures(e) : 1;
        if (same < 0) return fail("read enclosures");
        any_change |= !same;
        if (existed && !same) {
            sqlite3_bind_text(enc_del_stmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(enc_del_stmt, 2, e.id.c_str(), -1, SQLITE_TRANSIENT);
            if (!step(enc_del_stmt)) return fail("delete enclosures");
        }
        for (size_t i = 0; (!existed || !same) && i < e.enclosures.size(); i++) {
            const Enclosure &enc = e.enclosures[i];
            sqlite3_bind_text (enc_ins_stmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text (enc_ins_stmt, 2, e.id.c_str(),         -1, SQLITE_TRANSIENT);
            sqlite3_bind_int  (enc_ins_stmt, 3, (int)i);
            sqlite3_bind_text (enc_ins_stmt, 4, enc.url.c_str(),  -1, SQLITE_TRANSIENT);
            sqlite3_bind_text (enc_ins_stmt, 5, enc.type.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(enc_ins_stmt, 6, (sqlite3_int64)enc.length);
            if (!step(enc_ins_stmt)) return fail("insert enclosure");
        }
    }

    // Index after every row write in the batch: any statement with a
    // statement journal (the upsert, the tag inserts) flushes FTS5's
    // pending data, so interleaving would cut a segment per entry.
    for (sqlite3_int64 r : fts_rowids) {
        sqlite3_bind_int64(fts_sel_stmt, 1, r);
        if (sqlite3_step(fts_sel_stmt) != SQLITE_ROW) {
            sqlite3_reset(fts_sel_stmt);
            return fail("read entry for index");
        }
        bool ok = db_fts_index_row(fts_ins_stmt, r, fts_sel_stmt);
        sqlite3_reset(fts_sel_stmt);
        if (!ok) return fail("index entry");
    }

    if (sqlite3_exec(app->db, "COMMIT", nullptr, nullptr, nullptr)
        != SQLITE_OK)
        return fail("commit");
    if (changed) *changed = any_change;
    return true;
}

// Case-insensitive substring search, ASCII folding only. Used for
// = / ~ feed patterns, which are not regex because real-world values
// are URLs full of regex metacharacters (? . + etc.), and for bare /
// ! patterns that can't be used as a regex.
static bool icontains(const std::string &hay, const std::string &needle)
{
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    auto lc = [](unsigned char c) -> unsigned char {
        return (c >= 'A' && c <= 'Z') ? (unsigned char)(c | 0x20) : c;
    };
    for (size_t i = 0; i + needle.size() <= hay.size(); i++) {
        size_t j = 0;
        for (; j < needle.size(); j++)
            if (lc((unsigned char)hay[i + j]) !=
                lc((unsigned char)needle[j])) break;
        if (j == needle.size()) return true;
    }
    return false;
}

// Most feeds an = filter may resolve to and still go into the SQL as
// `feed_url IN (...)`. One feed walks idx_entry_feed_date in date
// order and streams like the date index does. Several need a sort of
// all their entries, and with no ANALYZE statistics the planner picks
// that even when a date-index walk that stops at the row cap is far
// cheaper, so broad patterns (the first keystroke of `=e`) stay on
// the in-memory path.
static const size_t max_feed_in = 4;

// Picks the must_have tag to drive db_query_entries' scan through
// idx_tag, or nullptr to keep walking the date index. Costs are rows
// touched: the date walk visits every entry in the date range, or
// with a cap and matches spread evenly through it, about
// cap * range / tagged; the tag drive visits each tagged entry, at
// several times the price per row (two index seeks, a table read and
// a sort). Both counts are LIMITed, so the probes stay well under a
// millisecond or two even at 300k entries.
static const std::string *pick_drive_tag(Elfeed *app, const Filter &filter,
                                         int limit)
{
    const int64_t max_tagged = 5000;  // above this, sorting them all loses
    const int64_t tag_row_cost = 4;
    const int64_t max_range_probe = 100000;

    auto count = [app](const char *sql, const std::vector<double> &nums,
                       const std::string *text, int64_t cap) -> int64_t {
        Stmt s;
        if (sqlite3_prepare_v2(app->db, sql, -1, &s.p, nullptr) != SQLITE_OK)
            return -1;
        int i = 1;
        if (text)
            sqlite3_bind_text(s, i++, text->c_str(), -1, SQLITE_TRANSIENT);
        for (double d : nums) sqlite3_bind_double(s, i++, d);
        sqlite3_bind_int64(s, i, cap);
        return sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : -1;
    };

    const std::string *best = nullptr;
    int64_t tagged = max_tagged + 1;
    for (auto &tag : filter.must_have) {
        int64_t n = count("SELECT count(*) FROM (SELECT 1 FROM entry_tag"
                          " WHERE tag=? LIMIT ?)", {}, &tag, max_tagged + 1);
        if (n >= 0 && n < tagged) {
            best = &tag;
            tagged = n;
        }
    }
    if (!best) return nullptr;
    if (tagged == 0) return best;  // nothing matches; skip the date walk

    // The date walk costs more than the tag drive once the range holds
    // more than `need` entries.
    double frac = (limit > 0 && limit < tagged) ? (double)limit / tagged : 1;
    double need = (double)(tag_row_cost * tagged) / frac;
    if (need >= (double)max_range_probe) return nullptr;

    std::string sql = "SELECT count(*) FROM (SELECT 1 FROM entry e";
    std::vector<double> nums;
    time_t now = time(nullptr);
    if (filter.after > 0) {
        sql += " WHERE e.date >= ?";
        nums.push_back(filter_cutoff(filter, false, (double)now));
    }
    if (filter.before > 0) {
        sql += nums.empty() ? " WHERE" : " AND";
        sql += " e.date <= ?";
        nums.push_back(filter_cutoff(filter, true, (double)now));
    }
    sql += " LIMIT ?)";
    int64_t range = count(sql.c_str(), nums, nullptr, (int64_t)need + 1);
    return range > (int64_t)need ? best : nullptr;
}

void db_query_entries(Elfeed *app, const Filter &filter,
                      std::vector<Entry> &out,
                      int default_limit,
                      bool ascending)
{
    if (!app->db) return;
    out.clear();

    // Classify bare patterns: simple alnum+underscore words go
    // through FTS5 (fast, index-backed, also searches content);
    // patterns with regex metacharacters fall through to the
    // in-memory regex path (same behavior as before FTS landed).
    // A single "c++ #1w"-style filter thus still works: the `c++`
    // goes in-memory, nothing goes to FTS, everything else
    // (date, tags, limit) is unchanged.
    //
    // ASCII ranges rather than std::isalnum: wx sets a UTF-8 LC_CTYPE
    // on macOS, where isalnum accepts some UTF-8 bytes, so a word like
    // `fête` went to FTS there and to the substring path everywhere
    // else. At least one letter or digit is required because unicode61
    // drops underscores, and `_` alone would be an empty phrase that
    // matches nothing.
    auto is_fts_simple = [](const std::string &p) {
        bool alnum = false;
        for (char c : p) {
            bool a = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9');
            if (!a && c != '_') return false;
            alnum |= a;
        }
        return alnum;
    };
    // Empty patterns are skipped: a lone `!`, typed on the way to
    // `!word`, parses as an empty pattern, which matches every row and
    // so emptied the list after scanning all of it.
    std::string fts_match;
    std::vector<std::string> regex_matches;
    std::vector<std::string> regex_not_matches;
    for (auto &p : filter.matches) {
        if (p.empty()) {
            continue;
        } else if (is_fts_simple(p)) {
            if (!fts_match.empty()) fts_match += " ";
            fts_match += "\"";
            fts_match += p;
            fts_match += "\"";
        } else {
            regex_matches.push_back(p);
        }
    }
    // `!` terms never go to FTS, even alongside a plain word that
    // could anchor a NOT there: FTS would hide whole-token matches in
    // the body too, so `linux !sponsor` would keep "Sponsored: ..."
    // titles and drop entries that mention a sponsor in passing,
    // while `!sponsor` alone hides those titles. One meaning,
    // substring over title and link, whatever else the filter holds.
    for (auto &p : filter.not_matches)
        if (!p.empty()) regex_not_matches.push_back(p);
    bool use_fts = !fts_match.empty();

    // Resolve = and == terms to feed URLs up front, with the same
    // test the per-row check below uses, so a narrow term (the `==`
    // a Feeds panel pick writes) reads only that feed's entries
    // instead of every entry in the date range. The feed table, not
    // app->feed_titles, supplies the URLs: untitled feeds are absent
    // from the latter, and the foreign key on entry.feed_url
    // guarantees every entry's feed is in the former.
    auto find_feed_title = [&](const std::string &url) -> std::string {
        auto it = app->feed_titles.find(url);
        return it != app->feed_titles.end() ? it->second : std::string{};
    };
    // `==` terms name a feed exactly (by URL, not title), and OR with
    // the `=` substrings.
    auto feed_hit = [&](const std::string &url, const std::string &title) {
        for (auto &term : filter.exact_feeds)
            if (filter_feed_term_matches(url, term)) return true;
        for (auto &pat : filter.feeds)
            if (icontains(url, pat) || icontains(title, pat)) return true;
        return false;
    };
    bool feed_terms = !filter.feeds.empty() || !filter.exact_feeds.empty();
    std::vector<std::string> feed_in;
    bool feeds_in_sql = false;
    if (feed_terms) {
        Stmt fstmt;
        if (sqlite3_prepare_v2(app->db, "SELECT url FROM feed", -1,
                               &fstmt.p, nullptr) == SQLITE_OK) {
            int rc;
            while ((rc = sqlite3_step(fstmt)) == SQLITE_ROW) {
                auto *u = (const char *)sqlite3_column_text(fstmt, 0);
                if (!u) continue;
                std::string url = u;
                if (feed_hit(url, find_feed_title(url)))
                    feed_in.push_back(std::move(url));
                if (feed_in.size() > max_feed_in) break;
            }
            feeds_in_sql = (rc == SQLITE_ROW || rc == SQLITE_DONE) &&
                           feed_in.size() <= max_feed_in;
        }
        if (feeds_in_sql && feed_in.empty())
            return;  // no feed matches, so no entry can
    }

    // Build query: FTS MATCH + date range + tag filters go into
    // SQL, and = when it resolved to a few feeds. Regex/substring
    // filters (leftover complex patterns, broad = and all ~) apply
    // in the C++ scan below.
    //
    // Tags ride along as a char(1)-separated bundle via a correlated
    // subquery. Previously we collected entries first and then ran a
    // separate batched `... OR (ns=? AND id=?) OR ...` query — two
    // bound parameters per entry that silently blew past
    // SQLITE_LIMIT_VARIABLE_NUMBER (999 on older SQLite, 32766 on
    // current) on a power-user DB, at which point prepare failed
    // and every entry's Tags column went blank with no log trail.
    // The correlated subquery hits the entry_tag PK index once per
    // outer row and has no parameter-count concern at all. char(1)
    // (SOH) as separator is unambiguous: tags come from user
    // config / RSS <category> / Atom term="" and never contain
    // control bytes. group_concat over zero rows returns NULL,
    // which our sqlite3_column_text reader handles as "no tags".
    const char *columns =
        "SELECT e.namespace, e.id, e.feed_url, e.title, e.link, e.date,"
        " (SELECT group_concat(tag, char(1)) FROM entry_tag"
        "  WHERE namespace=e.namespace AND entry_id=e.id) AS tags_joined";
    std::string sql = " FROM entry e";
    if (use_fts) {
        // The rowid JOIN uses the implicit PK on entry_fts.rowid;
        // MATCH narrows to matching rows before the entry scan
        // ever touches them. Note: we deliberately don't alias
        // entry_fts here — FTS5's MATCH operator resolves its
        // left-hand side as either a table name or a column name,
        // and an alias loses against "column on entry_fts" in
        // that resolution. Keeping the full table name lets
        // `entry_fts MATCH ?` parse as the table-wide match.
        sql += " JOIN entry_fts ON entry_fts.rowid = e.rowid";
    }

    // Parameters in placeholder order, whatever their type.
    struct Bind {
        bool text;
        double d;
        std::string s;
    };
    std::vector<std::string> where;
    std::vector<Bind> binds;

    // Explicit `#N` in the filter wins; otherwise fall back to
    // the caller's viewport-derived default (0 = unlimited).
    int effective_limit =
        filter.limit > 0 ? filter.limit : default_limit;

    // FTS MATCH goes first in the WHERE so the planner uses the
    // full-text index as the driving table. Bare table name is
    // required on the LHS — see the comment on the JOIN above
    // for why an alias doesn't work here.
    if (use_fts) {
        where.push_back("entry_fts MATCH ?");
        binds.push_back({true, 0, fts_match});
    }
    if (feeds_in_sql) {
        std::string in = "e.feed_url IN (";
        for (size_t i = 0; i < feed_in.size(); i++) {
            in += i ? ",?" : "?";
            binds.push_back({true, 0, feed_in[i]});
        }
        where.push_back(in + ")");
    }
    if (filter.after > 0) {
        double cutoff = filter_cutoff(filter, false, (double)time(nullptr));
        where.push_back("e.date >= ?");
        binds.push_back({false, cutoff, {}});
    }
    if (filter.before > 0) {
        double cutoff = filter_cutoff(filter, true, (double)time(nullptr));
        where.push_back("e.date <= ?");
        binds.push_back({false, cutoff, {}});
    }

    // Tag filters via subquery. Bind the tag value as a parameter
    // rather than interpolating into the SQL — even though the
    // tag string ultimately comes from the local user (filter bar
    // or `preset` config, never from feed content, which goes
    // through the parameterized db_tag write path), an apostrophe
    // in a tag would otherwise break the prepared statement
    // (e.g. an autotag like `o'connor`) and a `' OR '1'='1`-shape
    // input would change the WHERE's logical structure.
    //
    // A must_have tag can instead drive the scan through idx_tag. The
    // EXISTS form walks the date index and probes entry_tag once per
    // entry in the date range, however few carry the tag, so `+unread`
    // with no @age probes every entry. Driving from the tag reads only
    // the tagged entries but must sort them all before the first row,
    // which loses badly when a cap would stop the date walk early. So
    // count the sparsest tag's rows and the date range's entries (both
    // cheap covering-index probes, each bounded) and pick by estimated
    // rows touched. Skipped for FTS and a feed list, whose own index
    // already narrows the scan, and CROSS JOIN pins the join order.
    const std::string *drive_tag = nullptr;
    if (!filter.must_have.empty() && !use_fts && !feeds_in_sql)
        drive_tag = pick_drive_tag(app, filter, effective_limit);
    if (drive_tag) {
        sql = " FROM entry_tag t0 CROSS JOIN entry e"
              " ON e.namespace=t0.namespace AND e.id=t0.entry_id";
        where.insert(where.begin(), "t0.tag=?");
        binds.insert(binds.begin(), Bind{true, 0, *drive_tag});
    }
    for (auto &tag : filter.must_have) {
        if (&tag == drive_tag) continue;
        where.push_back(
            "EXISTS (SELECT 1 FROM entry_tag t WHERE"
            " t.namespace=e.namespace AND t.entry_id=e.id AND"
            " t.tag=?)");
        binds.push_back({true, 0, tag});
    }
    for (auto &tag : filter.must_not_have) {
        where.push_back(
            "NOT EXISTS (SELECT 1 FROM entry_tag t WHERE"
            " t.namespace=e.namespace AND t.entry_id=e.id AND"
            " t.tag=?)");
        binds.push_back({true, 0, tag});
    }

    if (!where.empty()) {
        sql += " WHERE ";
        for (size_t i = 0; i < where.size(); i++) {
            if (i > 0) sql += " AND ";
            sql += where[i];
        }
    }

    // idx_entry_date `(date ASC, namespace DESC, id DESC)` scanned in
    // reverse, or for a single feed idx_entry_feed_date, drives the
    // scan and rows stream in display order. ASC is a forward scan
    // of idx_entry_date, which yields the tiebreak columns
    // descending, so SQLite adds a sorter for each run of equal
    // dates; rows still stream. The FTS path, a list of
    // several feeds and a tag-driven scan sort every candidate before
    // the first row in either direction.
    const char *order = ascending
        ? " ORDER BY e.date ASC, e.namespace, e.id"
        : " ORDER BY e.date DESC, e.namespace, e.id";
    sql += order;

    // Where rows stream, the cap is enforced by stopping the step
    // loop below once enough rows pass, which is as cheap as a SQL
    // LIMIT and still right when C++ filters drop rows. Where SQLite
    // must sort first, stopping early saves nothing, so cap the sort
    // itself: pick the top N rowids by sort key alone, then fetch
    // full rows for just those. A plain LIMIT on the full query would
    // push content and the tag subquery through a top-N sorter for
    // every candidate, which costs nearly as much as no cap when rows
    // arrive in ascending rowid order and the view is newest-first.
    // LIMIT counts rows considered, not rows kept, so this is only
    // done when no C++ filter follows; otherwise a strict `+unread
    // c++` would return far fewer than N entries although more
    // matched further down.
    bool post_filter = !regex_matches.empty() ||
                       !regex_not_matches.empty() ||
                       (feed_terms && !feeds_in_sql) ||
                       !filter.not_feeds.empty();
    bool sorts = use_fts || drive_tag ||
                 (feeds_in_sql && feed_in.size() > 1);
    if (effective_limit > 0 && sorts && !post_filter)
        sql = std::string(columns) +
              " FROM entry e WHERE e.rowid IN (SELECT e.rowid" + sql +
              " LIMIT " + std::to_string(effective_limit) + ")" + order;
    else
        sql = columns + sql;

    Stmt stmt;
    if (sqlite3_prepare_v2(app->db, sql.c_str(), -1, &stmt.p, nullptr)
        != SQLITE_OK) {
        // Log and bail instead of silently returning an empty list,
        // which would look exactly like "the filter matched zero
        // entries."
        elfeed_log(app, LOG_ERROR, "db_query_entries prepare: %s",
                   sqlite3_errmsg(app->db));
        return;
    }

    int bind_idx = 1;
    for (auto &b : binds) {
        if (b.text)
            sqlite3_bind_text(stmt, bind_idx++, b.s.c_str(),
                              -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_double(stmt, bind_idx++, b.d);
    }

    // Pre-compile bare and `!` patterns once. The previous code did
    // `std::regex re(pat, ...)` *inside* the per-entry scan loop,
    // which compiled the same regex once per candidate row —
    // easily a one-second stall on a 10k-row filter with a single
    // bare word. Each pattern tries regex first, falls back to
    // literal substring if the regex doesn't compile (user typed
    // something like `c++` or an unbalanced bracket).
    //
    // A pattern with no regex metacharacter (`self-hosted`, `café`)
    // skips std::regex entirely. Its icase regex is the same test as
    // icontains, since std::regex folds case through the global C++
    // locale and nothing changes that from "C", but regex_search costs
    // about 50x more per row and is quadratic in title length.
    struct Matcher {
        bool have_regex = false;
        std::regex re;
        std::string literal;
    };
    auto build_matchers =
        [](const std::vector<std::string> &pats) {
        std::vector<Matcher> out;
        out.reserve(pats.size());
        for (auto &p : pats) {
            Matcher m;
            m.literal = p;
            if (p.find_first_of("^$\\.*+?()[]{}|") == std::string::npos) {
                out.push_back(std::move(m));
                continue;
            }
            try {
                m.re = std::regex(p, std::regex_constants::icase);
                m.have_regex = true;
            } catch (...) {
                m.have_regex = false;
            }
            out.push_back(std::move(m));
        }
        return out;
    };
    // Only complex (non-FTS) patterns reach the in-memory matcher
    // — simple words were already matched in SQL via FTS.
    std::vector<Matcher> match_matchers     = build_matchers(regex_matches);
    std::vector<Matcher> not_match_matchers = build_matchers(regex_not_matches);
    // libc++ throws regex_error(error_complexity) from regex_search
    // when backtracking blows its budget, e.g. `(\w+\s?)+:` against
    // an ordinary title that doesn't match. Uncaught, that ends the
    // app from the filter's debounce timer. Each throw costs a few
    // milliseconds of backtracking first, so retrying per row would
    // freeze instead: the pattern drops to the literal match for the
    // rest of this query.
    //
    // A real regex sees only the first regex_span bytes of each field.
    // std::regex_search retries at every start position, so a pattern
    // led by an unbounded quantifier (`\w+ing`, `.+rust`) is quadratic
    // in field length: seconds per row on a feed-supplied title tens
    // of KB long, with the UI frozen. A title or link worth searching
    // says what it is well within this. match_not_eol keeps `$` from
    // matching at the cut.
    const size_t regex_span = 512;
    auto regex_head = [&](const std::string &s, const std::regex &re) {
        if (s.size() <= regex_span) return std::regex_search(s, re);
        return std::regex_search(s.begin(), s.begin() + regex_span, re,
                                 std::regex_constants::match_not_eol);
    };
    auto matches_in = [app, &regex_head](Matcher &m,
                                         const std::string &title,
                                         const std::string &link) {
        if (m.have_regex) {
            try {
                return regex_head(title, m.re) || regex_head(link, m.re);
            } catch (const std::regex_error &) {
                m.have_regex = false;
                elfeed_log(app, LOG_ERROR,
                           "Filter pattern too complex, matching it"
                           " literally: %s", m.literal.c_str());
            }
        }
        return icontains(title, m.literal) || icontains(link, m.literal);
    };

    // Tags arrive as column 6, a char(1)-separated bundle produced
    // by the SELECT's correlated group_concat subquery. Authors /
    // enclosures still load on-demand from the preview/download
    // paths via db_entry_load_details.

    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        Entry e;
        if (auto *t = (const char *)sqlite3_column_text(stmt, 0))
            e.namespace_ = t;
        if (auto *t = (const char *)sqlite3_column_text(stmt, 1))
            e.id = t;
        if (auto *t = (const char *)sqlite3_column_text(stmt, 2))
            e.feed_url = t;
        if (auto *t = (const char *)sqlite3_column_text(stmt, 3))
            e.title = t;
        if (auto *t = (const char *)sqlite3_column_text(stmt, 4))
            e.link = t;
        e.date = sqlite3_column_double(stmt, 5);

        // In-memory filtering comes before tags are copied, so a
        // broad scan that rejects most rows doesn't pay for them.
        // Content isn't in this query at all: db_entry_load_content
        // loads it for the preview. Matchers are pre-compiled above
        // the scan loop.
        bool keep = true;
        for (auto &m : match_matchers) {
            if (!matches_in(m, e.title, e.link)) {
                keep = false;
                break;
            }
        }
        if (keep) {
            for (auto &m : not_match_matchers) {
                if (matches_in(m, e.title, e.link)) {
                    keep = false;
                    break;
                }
            }
        }

        // Feed titles come from a hash map rather than a linear scan
        // of app->feeds — when feed filters are active the previous
        // scan ran O(feeds) for every kept entry. feed_titles is
        // already html_strip'd and reflects user_title overrides, so
        // it's also the right string to match against from a "what
        // the user sees" standpoint.

        // Feed URL/title match (= prefix), unless the SQL already
        // restricted the rows to exactly the matching feeds.
        if (keep && feed_terms && !feeds_in_sql &&
            !feed_hit(e.feed_url, find_feed_title(e.feed_url)))
            keep = false;

        // Feed URL/title NOT match (~ prefix)
        if (keep && !filter.not_feeds.empty()) {
            std::string feed_title = find_feed_title(e.feed_url);
            for (auto &pat : filter.not_feeds) {
                if (icontains(e.feed_url, pat) ||
                    icontains(feed_title, pat)) {
                    keep = false;
                    break;
                }
            }
        }
        if (!keep) continue;

        if (auto *t = (const char *)sqlite3_column_text(stmt, 6)) {
            // Split on char(1). Sort afterward to match the old
            // behavior's "ORDER BY tag" stability — the attr /
            // color-by-tag path picks "first matching tag" as a
            // priority, so callers rely on a deterministic order.
            size_t len = (size_t)sqlite3_column_bytes(stmt, 6);
            size_t start = 0;
            for (size_t j = 0; j < len; j++) {
                if (t[j] == '\x01') {
                    e.tags.emplace_back(t + start, j - start);
                    start = j + 1;
                }
            }
            if (start < len)
                e.tags.emplace_back(t + start, len - start);
            std::sort(e.tags.begin(), e.tags.end());
        }

        out.push_back(std::move(e));
        // Post-filter cap: stop once we've collected enough passing
        // entries (see post_filter above).
        if (effective_limit > 0 && (int)out.size() >= effective_limit)
            break;
    }

    // A step error (I/O, full disk under the FTS sorter's temp file,
    // corruption) would otherwise end the loop like the last row and
    // show a truncated list as if it were complete.
    if (rc != SQLITE_ROW && rc != SQLITE_DONE)
        elfeed_log(app, LOG_ERROR, "db_query_entries: %s",
                   sqlite3_errmsg(app->db));
}

void db_entry_load_details(Elfeed *app, Entry &e)
{
    // Populate authors + enclosures for a single entry. Used by
    // the preview pane and the download action. Cheap because it
    // runs for 1 entry (or at most a small multi-selection),
    // unlike the old path which ran for every row of every
    // live-typing requery. Safe to call repeatedly — we re-clear
    // each time so a second call after tag changes still reflects
    // the DB state.
    e.authors.clear();
    e.enclosures.clear();
    if (!app->db) return;

    sqlite3_stmt *astmt = nullptr, *estmt = nullptr;
    if (sqlite3_prepare_v2(app->db,
            "SELECT name,email,uri FROM entry_author"
            " WHERE namespace=? AND entry_id=? ORDER BY seq",
            -1, &astmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(astmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(astmt, 2, e.id.c_str(),         -1, SQLITE_TRANSIENT);
        while (sqlite3_step(astmt) == SQLITE_ROW) {
            Author a;
            if (auto *t = (const char *)sqlite3_column_text(astmt, 0)) a.name  = t;
            if (auto *t = (const char *)sqlite3_column_text(astmt, 1)) a.email = t;
            if (auto *t = (const char *)sqlite3_column_text(astmt, 2)) a.uri   = t;
            e.authors.push_back(std::move(a));
        }
        sqlite3_finalize(astmt);
    }

    if (sqlite3_prepare_v2(app->db,
            "SELECT url,type,length FROM entry_enclosure"
            " WHERE namespace=? AND entry_id=? ORDER BY seq",
            -1, &estmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(estmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(estmt, 2, e.id.c_str(),         -1, SQLITE_TRANSIENT);
        while (sqlite3_step(estmt) == SQLITE_ROW) {
            Enclosure enc;
            if (auto *t = (const char *)sqlite3_column_text(estmt, 0)) enc.url  = t;
            if (auto *t = (const char *)sqlite3_column_text(estmt, 1)) enc.type = t;
            enc.length = sqlite3_column_int64(estmt, 2);
            e.enclosures.push_back(std::move(enc));
        }
        sqlite3_finalize(estmt);
    }
}

void db_entry_load_content(Elfeed *app, Entry &e)
{
    e.content.clear();
    e.content_type.clear();
    if (!app->db) return;
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db,
            "SELECT content, content_type FROM entry"
            " WHERE namespace=? AND id=?",
            -1, &stmt, nullptr) != SQLITE_OK) {
        elfeed_log(app, LOG_ERROR, "db load content: %s",
                   sqlite3_errmsg(app->db));
        return;
    }
    sqlite3_bind_text(stmt, 1, e.namespace_.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, e.id.c_str(),         -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        if (auto *t = (const char *)sqlite3_column_text(stmt, 0))
            e.content = t;
        if (auto *t = (const char *)sqlite3_column_text(stmt, 1))
            e.content_type = t;
    }
    sqlite3_finalize(stmt);
}

void db_entry_dates_since(Elfeed *app, double since,
                          std::vector<double> &out)
{
    out.clear();
    if (!app->db) return;
    sqlite3_stmt *stmt;
    // Just the date column — no joins to tag/author/enclosure, and
    // no deserialization of entry content. Fast even at 100k rows.
    if (sqlite3_prepare_v2(app->db,
            "SELECT date FROM entry WHERE date >= ?",
            -1, &stmt, nullptr) != SQLITE_OK) return;
    sqlite3_bind_double(stmt, 1, since);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.push_back(sqlite3_column_double(stmt, 0));
    sqlite3_finalize(stmt);
}

int64_t db_reclaim_space(Elfeed *app)
{
    if (!app->db) return 0;
    auto db_size = [&]() -> int64_t {
        wxFileName fn(wxString::FromUTF8(app->db_path));
        return fn.FileExists() ? (int64_t)fn.GetSize().GetValue() : 0;
    };
    int64_t before = db_size();

    // The image cache is explicitly a cache: preview-pane fetches
    // re-populate on demand, so dropping it is user-safe. Clearing
    // it before VACUUM lets the rewrite skip all those blob rows
    // and gives the freed pages back to the OS rather than parking
    // them on SQLite's freelist.
    char *err = nullptr;
    if (sqlite3_exec(app->db, "DELETE FROM image_cache",
                     nullptr, nullptr, &err) != SQLITE_OK) {
        elfeed_log(app, LOG_ERROR, "Reclaim space: clear image cache: %s",
                   err ? err : sqlite3_errmsg(app->db));
        sqlite3_free(err);
        return -1;
    }
    // VACUUM rebuilds the DB file in place — repacks every page,
    // recomputes indexes, and truncates the trailing freelist.
    // Holds a write lock for the duration. Caller must not have
    // any in-flight prepared statements on the connection.
    if (sqlite3_exec(app->db, "VACUUM", nullptr, nullptr, &err)
        != SQLITE_OK) {
        // Most likely SQLITE_FULL: VACUUM needs room for a temporary
        // copy of the whole database.
        elfeed_log(app, LOG_ERROR, "Reclaim space: %s",
                   err ? err : sqlite3_errmsg(app->db));
        sqlite3_free(err);
        return -1;
    }
    // In WAL mode VACUUM writes every page through the WAL, and the
    // checkpoint copies them back without shrinking the WAL, which
    // would leave a -wal file as large as the database until exit.
    sqlite3_exec(app->db, "PRAGMA wal_checkpoint(TRUNCATE)",
                 nullptr, nullptr, nullptr);

    int64_t after = db_size();
    return before > after ? before - after : 0;
}

bool db_purge_unsubscribed(Elfeed *app, bool dry_run, PurgeCounts &out)
{
    out = {};
    if (!app->db) return true;
    // Same shape as db_apply_autotags: the config's URLs go in a temp
    // table so the deletes are set-based statements rather than one
    // round trip per entry, and a failure anywhere rolls the whole
    // purge back. The error text is captured at the failing call
    // because the ROLLBACK resets sqlite3_errmsg.
    auto fail = [app](const char *what, char *err) {
        elfeed_log(app, LOG_ERROR, "db purge unsubscribed: %s: %s", what,
                   err ? err : sqlite3_errmsg(app->db));
        sqlite3_free(err);
        if (!sqlite3_get_autocommit(app->db))
            sqlite3_exec(app->db, "ROLLBACK", nullptr, nullptr, nullptr);
        return false;
    };
    auto exec = [app](const char *sql, char **err) {
        return sqlite3_exec(app->db, sql, nullptr, nullptr, err)
               == SQLITE_OK;
    };
    auto count = [app](const char *sql, int64_t &n) {
        sqlite3_stmt *q;
        if (sqlite3_prepare_v2(app->db, sql, -1, &q, nullptr) != SQLITE_OK)
            return false;
        bool ok = sqlite3_step(q) == SQLITE_ROW;
        if (ok) n = sqlite3_column_int64(q, 0);
        sqlite3_finalize(q);
        return ok;
    };

    char *err = nullptr;
    if (!exec("BEGIN IMMEDIATE", &err))
        return fail("begin", err);
    if (!exec("CREATE TEMP TABLE purge_keep (url TEXT PRIMARY KEY)", &err))
        return fail("stage", err);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db,
            "INSERT OR IGNORE INTO temp.purge_keep VALUES (?)",
            -1, &stmt, nullptr) != SQLITE_OK)
        return fail("stage", nullptr);
    bool staged = true;
    for (auto &f : app->feeds) {
        sqlite3_bind_text(stmt, 1, f.url.c_str(), -1, SQLITE_TRANSIENT);
        staged = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_reset(stmt);
        if (!staged) break;
    }
    sqlite3_finalize(stmt);
    if (!staged)
        return fail("stage", nullptr);

    // Tags the config hands out come back by themselves on whatever
    // feed still earns them, and unread is just state, so only the
    // others are worth carrying over or warning about: starred and
    // the like, but also whatever a dead feed's old config stanza or
    // a classic import put there, which nothing can tell apart.
    if (!exec("CREATE TEMP TABLE purge_ctag (tag TEXT PRIMARY KEY)", &err))
        return fail("stage", err);
    if (sqlite3_prepare_v2(app->db,
            "INSERT OR IGNORE INTO temp.purge_ctag VALUES (?)",
            -1, &stmt, nullptr) != SQLITE_OK)
        return fail("stage", nullptr);
    auto stage_tag = [&](const std::string &tag) {
        sqlite3_bind_text(stmt, 1, tag.c_str(), -1, SQLITE_TRANSIENT);
        bool ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_reset(stmt);
        return ok;
    };
    staged = stage_tag("unread");
    for (auto &f : app->feeds) {
        for (auto &t : f.autotags) staged = staged && stage_tag(t);
        for (auto &r : f.tag_rules)
            if (!r.remove) staged = staged && stage_tag(r.tag);
    }
    sqlite3_finalize(stmt);
    if (!staged)
        return fail("stage", nullptr);

    // Entries are stored under the configured URL even when it
    // redirects, so a configured feed's canonical_url names another
    // feed row. That row's entries are still the same publication's
    // history: a configured http:// URL redirecting to an https://
    // one the user once subscribed to directly, or a classic import
    // made under the target. db_add_entries moves them over as the
    // feed serves them again, but older ones only sit there, and
    // deleting them would lose history of a feed the user still
    // reads. The reverse direction, an unconfigured row redirecting
    // (or otherwise tied) to a configured feed, needs nothing here:
    // on_purge_unsubscribed runs db_reattach_redirected first, and
    // what stays behind is a second copy, matched by link, of entries
    // the configured feed has.
    if (!exec("INSERT OR IGNORE INTO temp.purge_keep"
              " SELECT canonical_url FROM feed"
              " WHERE url IN (SELECT url FROM temp.purge_keep)"
              "  AND canonical_url IS NOT NULL AND canonical_url<>''",
              &err))
        return fail("stage", err);

    if (!count("SELECT COUNT(*) FROM entry WHERE feed_url NOT IN"
               " (SELECT url FROM temp.purge_keep)", out.entries) ||
        !count("SELECT COUNT(*) FROM feed WHERE url NOT IN"
               " (SELECT url FROM temp.purge_keep)", out.feeds))
        return fail("count", nullptr);

    // A doomed entry is often a second copy of one a configured feed
    // has, matched by link: what db_reattach_redirected leaves behind
    // after a move across hosts. A tag the user put on the old copy
    // carries over to the kept one, so starring it under the old URL
    // isn't undone. Entries with nowhere to carry their tags are
    // counted, so the confirmation can say what goes. Staged as
    // tables because entry.link has no index: one scan of entry
    // finds every kept copy, where a correlated lookup per tagged
    // entry would scan once each.
    if (!exec("CREATE TEMP TABLE purge_tagged AS"
              " SELECT d.namespace, d.id, d.link, t.tag FROM entry d"
              " JOIN entry_tag t ON t.namespace=d.namespace"
              "  AND t.entry_id=d.id"
              " WHERE d.feed_url NOT IN (SELECT url FROM temp.purge_keep)"
              "  AND t.tag NOT IN (SELECT tag FROM temp.purge_ctag)",
              &err) ||
        !exec("CREATE TEMP TABLE purge_dest AS"
              " SELECT namespace, id, link FROM entry"
              " WHERE feed_url IN (SELECT url FROM temp.purge_keep)"
              "  AND link IN (SELECT link FROM temp.purge_tagged"
              "   WHERE link<>'')", &err))
        return fail("stage tags", err);
    if (!count("SELECT COUNT(*) FROM (SELECT DISTINCT namespace, id"
               " FROM temp.purge_tagged WHERE COALESCE(link,'') NOT IN"
               " (SELECT link FROM temp.purge_dest))", out.tagged))
        return fail("count", nullptr);
    if (dry_run && out.tagged > 0) {
        if (sqlite3_prepare_v2(app->db,
                "SELECT tag FROM temp.purge_tagged"
                " WHERE COALESCE(link,'') NOT IN"
                "  (SELECT link FROM temp.purge_dest)"
                " GROUP BY tag ORDER BY COUNT(*) DESC, tag",
                -1, &stmt, nullptr) != SQLITE_OK)
            return fail("count", nullptr);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            auto *t = (const char *)sqlite3_column_text(stmt, 0);
            out.tags.emplace_back(t ? t : "");
        }
        sqlite3_finalize(stmt);
    }
    if (dry_run && out.entries > 0) {
        if (sqlite3_prepare_v2(app->db,
                "SELECT feed_url, COUNT(*) FROM entry WHERE feed_url NOT IN"
                " (SELECT url FROM temp.purge_keep)"
                " GROUP BY feed_url ORDER BY 2 DESC, 1",
                -1, &stmt, nullptr) != SQLITE_OK)
            return fail("count", nullptr);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            auto *u = (const char *)sqlite3_column_text(stmt, 0);
            out.by_feed.emplace_back(u ? u : "",
                                     sqlite3_column_int64(stmt, 1));
        }
        sqlite3_finalize(stmt);
    }
    if (dry_run || (out.entries == 0 && out.feeds == 0)) {
        // Discards the temp table along with everything else.
        exec("ROLLBACK", nullptr);
        return true;
    }

    // foreign_keys is on and the child tables have no ON DELETE
    // CASCADE, so the children go first, then entries, then feeds.
    // The doomed keys are listed once rather than recomputing the
    // NOT IN for each child table. Deleting entry rows fires
    // entry_fts_ad, which removes their index documents.
    static const char *const steps[][2] = {
        {"list",
         "CREATE TEMP TABLE purge_entry (namespace TEXT, id TEXT,"
         " PRIMARY KEY (namespace, id)) WITHOUT ROWID"},
        {"list",
         "INSERT INTO temp.purge_entry SELECT namespace, id FROM entry"
         " WHERE feed_url NOT IN (SELECT url FROM temp.purge_keep)"},
        {"carry tags",
         "INSERT OR IGNORE INTO entry_tag (namespace, entry_id, tag)"
         " SELECT d.namespace, d.id, t.tag FROM temp.purge_dest d"
         " JOIN temp.purge_tagged t ON t.link=d.link"},
        {"delete tags",
         "DELETE FROM entry_tag WHERE (namespace, entry_id) IN"
         " (SELECT namespace, id FROM temp.purge_entry)"},
        {"delete authors",
         "DELETE FROM entry_author WHERE (namespace, entry_id) IN"
         " (SELECT namespace, id FROM temp.purge_entry)"},
        {"delete enclosures",
         "DELETE FROM entry_enclosure WHERE (namespace, entry_id) IN"
         " (SELECT namespace, id FROM temp.purge_entry)"},
        {"delete entries",
         "DELETE FROM entry WHERE feed_url NOT IN"
         " (SELECT url FROM temp.purge_keep)"},
        {"delete feeds",
         "DELETE FROM feed WHERE url NOT IN"
         " (SELECT url FROM temp.purge_keep)"},
        {"drop", "DROP TABLE temp.purge_entry"},
        {"drop", "DROP TABLE temp.purge_dest"},
        {"drop", "DROP TABLE temp.purge_tagged"},
        {"drop", "DROP TABLE temp.purge_ctag"},
        {"drop", "DROP TABLE temp.purge_keep"},
        {"commit", "COMMIT"},
    };
    for (auto &s : steps)
        if (!exec(s[1], &err))
            return fail(s[0], err);
    return true;
}

void db_feed_newest_entry_dates(
    Elfeed *app, std::unordered_map<std::string, double> &out)
{
    out.clear();
    if (!app->db) return;
    sqlite3_stmt *stmt;
    // A covering scan of idx_entry_feed_date: still one index entry
    // per entry (SQLite has no skip scan for MAX per group), but no
    // table seeks, so a few milliseconds at 100k entries.
    if (sqlite3_prepare_v2(app->db,
            "SELECT feed_url, MAX(date) FROM entry GROUP BY feed_url",
            -1, &stmt, nullptr) != SQLITE_OK) return;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        auto *u = (const char *)sqlite3_column_text(stmt, 0);
        if (u) out[u] = sqlite3_column_double(stmt, 1);
    }
    sqlite3_finalize(stmt);
}

void db_feed_unread_counts(
    Elfeed *app, std::unordered_map<std::string, int64_t> &out)
{
    out.clear();
    if (!app->db) return;
    sqlite3_stmt *stmt;
    // Drive from idx_tag so the cost scales with the number of
    // unread entries rather than the whole entry table; each tag
    // row then joins to its entry by primary key for the feed_url.
    if (sqlite3_prepare_v2(app->db,
            "SELECT e.feed_url, COUNT(*) FROM entry_tag t"
            " JOIN entry e ON e.namespace=t.namespace AND e.id=t.entry_id"
            " WHERE t.tag='unread' GROUP BY e.feed_url",
            -1, &stmt, nullptr) != SQLITE_OK) return;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        auto *u = (const char *)sqlite3_column_text(stmt, 0);
        if (u) out[u] = sqlite3_column_int64(stmt, 1);
    }
    sqlite3_finalize(stmt);
}

int64_t db_feed_mark_read(Elfeed *app, const std::string &url)
{
    if (!app->db) return 0;
    // One statement so hundreds of entries cost one fsync rather than
    // one per db_untag. Walking idx_tag visits only unread rows, each
    // checked against its entry by primary key.
    //
    // Only the configured URL: entries are stored under it even after
    // a redirect, so rows under the canonical URL belong to whatever
    // feed is subscribed there. The Feeds panel's Unread column
    // (unread_for) counts the same key, and the confirmation promises
    // that number.
    const char *sql =
        "DELETE FROM entry_tag WHERE tag='unread' AND EXISTS"
        " (SELECT 1 FROM entry e WHERE e.namespace=entry_tag.namespace"
        "  AND e.id=entry_tag.entry_id AND e.feed_url=?)";
    sqlite3_stmt *stmt;
    if (!prepare_logged(app, "db mark feed read", sql, &stmt))
        return -1;
    sqlite3_bind_text(stmt, 1, url.c_str(), -1, SQLITE_TRANSIENT);
    if (!step_logged(app, "db mark feed read", stmt)) return -1;
    return sqlite3_changes(app->db);
}

void db_tag_unread_counts(
    Elfeed *app, std::unordered_map<std::string, int64_t> &out)
{
    out.clear();
    if (!app->db) return;
    sqlite3_stmt *stmt;
    // Same shape as db_feed_unread_counts: idx_tag finds the unread
    // rows, and the primary key's (namespace, entry_id) prefix finds
    // each one's other tags without touching the entry table.
    if (sqlite3_prepare_v2(app->db,
            "SELECT t.tag, COUNT(*) FROM entry_tag u"
            " JOIN entry_tag t ON t.namespace=u.namespace"
            "  AND t.entry_id=u.entry_id"
            " WHERE u.tag='unread' GROUP BY t.tag",
            -1, &stmt, nullptr) != SQLITE_OK) return;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        auto *t = (const char *)sqlite3_column_text(stmt, 0);
        if (t) out[t] = sqlite3_column_int64(stmt, 1);
    }
    sqlite3_finalize(stmt);
}

int64_t db_tag_mark_read(Elfeed *app, const std::string &tag)
{
    if (!app->db) return 0;
    // One statement for the same fsync reason as db_feed_mark_read.
    const char *sql =
        "DELETE FROM entry_tag WHERE tag='unread' AND EXISTS"
        " (SELECT 1 FROM entry_tag t WHERE t.namespace=entry_tag.namespace"
        "  AND t.entry_id=entry_tag.entry_id AND t.tag=?)";
    sqlite3_stmt *stmt;
    if (!prepare_logged(app, "db mark tag read", sql, &stmt))
        return -1;
    sqlite3_bind_text(stmt, 1, tag.c_str(), -1, SQLITE_TRANSIENT);
    if (!step_logged(app, "db mark tag read", stmt)) return -1;
    return sqlite3_changes(app->db);
}

int64_t db_apply_autotags(Elfeed *app, bool dry_run)
{
    if (!app->db) return 0;
    // Autotags live in the config, not the DB, so stage the
    // (feed_url, tag) pairs in a temp table and let one set-based
    // statement join them against idx_entry_feed_date (CROSS JOIN
    // pins that order; left to itself the planner scans every entry
    // and probes the temp table instead). A VALUES list
    // of bound parameters would hit SQLITE_MAX_VARIABLE_NUMBER (999
    // on older distro builds) with enough feeds. Only the configured
    // url goes in: entries are stored under it even after a
    // redirect, and rows under the canonical URL belong to whatever
    // feed is subscribed there.
    //
    // Any failure returns -1 after logging, so the dry run doesn't
    // read as "nothing to do". The error text is captured at the
    // failing call because the ROLLBACK that follows resets
    // sqlite3_errmsg.
    auto fail = [app](const char *what, char *err) -> int64_t {
        elfeed_log(app, LOG_ERROR, "db apply feed tags: %s: %s", what,
                   err ? err : sqlite3_errmsg(app->db));
        sqlite3_free(err);
        if (!sqlite3_get_autocommit(app->db))
            sqlite3_exec(app->db, "ROLLBACK", nullptr, nullptr, nullptr);
        return -1;
    };
    char *err = nullptr;
    if (sqlite3_exec(app->db, "BEGIN IMMEDIATE", nullptr, nullptr, &err)
        != SQLITE_OK)
        return fail("begin", err);
    if (sqlite3_exec(app->db,
            "CREATE TEMP TABLE autotag (feed_url TEXT, tag TEXT,"
            " PRIMARY KEY (feed_url, tag))",
            nullptr, nullptr, &err) != SQLITE_OK)
        return fail("stage", err);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db,
            "INSERT OR IGNORE INTO temp.autotag VALUES (?,?)",
            -1, &stmt, nullptr) != SQLITE_OK)
        return fail("stage", nullptr);
    bool staged = true;
    for (auto &f : app->feeds) {
        for (auto &tag : f.autotags) {
            sqlite3_bind_text(stmt, 1, f.url.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, tag.c_str(), -1, SQLITE_TRANSIENT);
            staged = sqlite3_step(stmt) == SQLITE_DONE;
            sqlite3_reset(stmt);
            if (!staged) break;
        }
        if (!staged) break;
    }
    sqlite3_finalize(stmt);
    if (!staged)
        return fail("stage", nullptr);

    // Distinct entries rather than (entry, tag) pairs: the user
    // thinks in entries, and a feed with two autotags would otherwise
    // read as twice its size. Counted inside the transaction so the
    // figure matches what the INSERT below does.
    int64_t n = -1;
    if (sqlite3_prepare_v2(app->db,
            "SELECT COUNT(*) FROM (SELECT DISTINCT e.namespace, e.id"
            " FROM temp.autotag a CROSS JOIN entry e"
            "  ON e.feed_url=a.feed_url"
            " WHERE NOT EXISTS (SELECT 1 FROM entry_tag t"
            "  WHERE t.namespace=e.namespace AND t.entry_id=e.id"
            "  AND t.tag=a.tag))",
            -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW)
            n = sqlite3_column_int64(stmt, 0);
        sqlite3_finalize(stmt);
    }
    if (n < 0)
        return fail("count", nullptr);
    if (dry_run || n == 0) {
        // Discards the temp table along with everything else.
        sqlite3_exec(app->db, "ROLLBACK", nullptr, nullptr, nullptr);
        return n;
    }
    // The entry_tag primary key lets OR IGNORE skip tags an entry
    // already has, whether from first sight or added by hand.
    if (sqlite3_exec(app->db,
            "INSERT OR IGNORE INTO entry_tag (namespace,entry_id,tag)"
            " SELECT e.namespace, e.id, a.tag"
            " FROM temp.autotag a CROSS JOIN entry e"
            "  ON e.feed_url=a.feed_url",
            nullptr, nullptr, &err) != SQLITE_OK)
        return fail("insert", err);
    if (sqlite3_exec(app->db, "DROP TABLE temp.autotag",
                     nullptr, nullptr, &err) != SQLITE_OK)
        return fail("drop", err);
    if (sqlite3_exec(app->db, "COMMIT", nullptr, nullptr, &err)
        != SQLITE_OK)
        return fail("commit", err);
    return n;
}

static bool tag_write(Elfeed *app, const char *what, const char *sql,
                      const std::string &ns, const std::string &id,
                      const std::string &tag)
{
    if (!app->db) return false;
    sqlite3_stmt *stmt;
    if (!prepare_logged(app, what, sql, &stmt))
        return false;
    sqlite3_bind_text(stmt, 1, ns.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, tag.c_str(), -1, SQLITE_TRANSIENT);
    return step_logged(app, what, stmt);
}

bool db_tag(Elfeed *app, const std::string &ns, const std::string &id,
            const std::string &tag)
{
    return tag_write(app, "db tag",
        "INSERT OR IGNORE INTO entry_tag (namespace,entry_id,tag)"
        " VALUES (?,?,?)", ns, id, tag);
}

bool db_untag(Elfeed *app, const std::string &ns, const std::string &id,
              const std::string &tag)
{
    return tag_write(app, "db untag",
        "DELETE FROM entry_tag WHERE namespace=? AND entry_id=? AND tag=?",
        ns, id, tag);
}

bool db_tag_entries(Elfeed *app, const std::vector<const Entry *> &entries,
                    const std::vector<std::string> &tags, bool add)
{
    if (!app->db || entries.empty() || tags.empty()) return true;
    // IMMEDIATE takes the write lock up front, so the busy timeout
    // applies here rather than failing the first write mid-loop.
    if (sqlite3_exec(app->db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr)
        != SQLITE_OK) {
        elfeed_log(app, LOG_ERROR, "db tag entries: begin: %s",
                   sqlite3_errmsg(app->db));
        return false;
    }
    // Stop at the first failure: after SQLITE_FULL or an I/O error
    // SQLite may already have rolled back, and the rest of the loop
    // would then apply statement by statement in autocommit.
    bool ok = true;
    for (const Entry *e : entries) {
        for (const auto &t : tags) {
            ok = add ? db_tag(app, e->namespace_, e->id, t)
                     : db_untag(app, e->namespace_, e->id, t);
            if (!ok) break;
        }
        if (!ok) break;
    }
    if (ok && sqlite3_exec(app->db, "COMMIT", nullptr, nullptr, nullptr)
              != SQLITE_OK) {
        elfeed_log(app, LOG_ERROR, "db tag entries: commit: %s",
                   sqlite3_errmsg(app->db));
        ok = false;
    }
    if (!ok && !sqlite3_get_autocommit(app->db))
        sqlite3_exec(app->db, "ROLLBACK", nullptr, nullptr, nullptr);
    return ok;
}

void db_all_tags(Elfeed *app, std::vector<std::string> &out)
{
    out.clear();
    if (!app->db) return;
    // Covered by idx_tag, so this walks the index without touching
    // the table.
    const char *sql = "SELECT DISTINCT tag FROM entry_tag ORDER BY tag";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *t = (const char *)sqlite3_column_text(stmt, 0);
        if (t) out.push_back(t);
    }
    sqlite3_finalize(stmt);
}

void db_save_ui_state(Elfeed *app, const char *key, const char *value)
{
    if (!app->db) return;
    const char *sql =
        "INSERT INTO ui_state (key,value) VALUES (?,?)"
        " ON CONFLICT(key) DO UPDATE SET value=excluded.value";
    sqlite3_stmt *stmt;
    if (!prepare_logged(app, "db save ui state", sql, &stmt))
        return;
    sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, value, -1, SQLITE_TRANSIENT);
    step_logged(app, "db save ui state", stmt);
}

std::string db_load_ui_state(Elfeed *app, const char *key)
{
    if (!app->db) return {};
    const char *sql = "SELECT value FROM ui_state WHERE key=?";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return {};
    sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
    std::string result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        if (auto *t = (const char *)sqlite3_column_text(stmt, 0))
            result = t;
    }
    sqlite3_finalize(stmt);
    return result;
}

// ---- Log persistence ---------------------------------------------

void db_log_load(Elfeed *app, double since_epoch, size_t max_rows,
                 std::vector<LogEntry> &out)
{
    if (!app->db) return;
    // Newest first so the LIMIT keeps the recent end, then reversed.
    // Ordered by time, rowid: workers stamp entries to second
    // resolution so ties happen; rowid keeps insertion order stable
    // within a tied second.
    const char *sql =
        "SELECT time, kind, message FROM log_entry"
        " WHERE time >= ? ORDER BY time DESC, rowid DESC LIMIT ?";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return;
    sqlite3_bind_double(stmt, 1, since_epoch);
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)max_rows);
    size_t first = out.size();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        LogEntry e;
        e.time = sqlite3_column_double(stmt, 0);
        e.kind = (LogKind)sqlite3_column_int(stmt, 1);
        if (auto *t = (const char *)sqlite3_column_text(stmt, 2))
            e.message = t;
        out.push_back(std::move(e));
    }
    sqlite3_finalize(stmt);
    std::reverse(out.begin() + (ptrdiff_t)first, out.end());
}

bool db_log_save(Elfeed *app, const std::vector<LogEntry> &entries)
{
    // Without a database there is nothing to store and nothing to
    // retry; failing would make log_drain_to_db re-copy the whole log
    // on every tick of a session run without one.
    if (!app->db) return true;
    if (entries.empty()) return true;
    // No elfeed_log on failure: the message would join the very batch
    // that failed and grow it on every retry.
    if (sqlite3_exec(app->db, "BEGIN", nullptr, nullptr, nullptr)
        != SQLITE_OK)
        return false;
    const char *sql =
        "INSERT INTO log_entry (time, kind, message) VALUES (?,?,?)";
    Stmt stmt;
    bool ok = sqlite3_prepare_v2(app->db, sql, -1, &stmt.p, nullptr)
              == SQLITE_OK;
    for (size_t i = 0; ok && i < entries.size(); i++) {
        const LogEntry &e = entries[i];
        sqlite3_bind_double(stmt, 1, e.time);
        sqlite3_bind_int(stmt, 2, (int)e.kind);
        sqlite3_bind_text(stmt, 3, e.message.c_str(), -1,
                          SQLITE_TRANSIENT);
        ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_reset(stmt);
    }
    if (ok && sqlite3_exec(app->db, "COMMIT", nullptr, nullptr, nullptr)
                  == SQLITE_OK)
        return true;
    // After SQLITE_FULL or an I/O error SQLite may already have rolled
    // back, and then this ROLLBACK fails harmlessly.
    if (!sqlite3_get_autocommit(app->db))
        sqlite3_exec(app->db, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
}

void db_log_purge(Elfeed *app, double older_than_epoch)
{
    if (!app->db) return;
    const char *sql = "DELETE FROM log_entry WHERE time < ?";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return;
    sqlite3_bind_double(stmt, 1, older_than_epoch);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void db_log_clear(Elfeed *app)
{
    if (!app->db) return;
    sqlite3_exec(app->db, "DELETE FROM log_entry",
                 nullptr, nullptr, nullptr);
}
