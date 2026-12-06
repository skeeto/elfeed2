#include "image_cache.hpp"

#include "data_uri_handler.hpp"
#include "elfeed.hpp"
#include "http.hpp"
#include "util.hpp"

#include <wx/base64.h>

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <vector>

// Total-bytes budget for cached images. LRU-evicted down to this cap
// after each successful insert. 256 MiB is generous enough that a
// typical reading session stays entirely in-cache, while still being
// small enough to hold in a DB that also holds entries. Tunable via
// config later if it matters.
static constexpr int64_t kCacheCapBytes = 256LL * 1024 * 1024;

// Upper bound for inlining an image as a data: URI in the preview
// pane. Above this, we leave the tag's original http src alone and
// render an adjacent link so the user can open the image in a
// browser. The wxHtmlWindow path (base64-encode → splice into HTML
// → HTML-parse → base64-decode → wxImage-decode → layout) all runs
// synchronously on the UI thread, so a multi-megabyte GIF freezes
// the app for upwards of a second when you visit the entry. Small
// images still inline fine and render instantly.
static constexpr size_t kInlineMaxBytes = 1 * 1024 * 1024;

// The same concern measured in decoded pixels, which the byte cap
// doesn't bound: a 51 KB 1-bit PNG can be 16000x16000. Per image, and
// for the whole page along with the bytes inlined, since every image
// cell keeps its own full-size bitmap. Generous enough for any real
// photo and for a post with dozens of them.
static constexpr int64_t kInlineMaxPixels = 32LL * 1000 * 1000;
static constexpr int64_t kPageMaxPixels = 100LL * 1000 * 1000;
static constexpr int64_t kPageMaxBytes = 24LL * 1024 * 1024;

// Largest box, in HTML pixels, an <img> may be drawn in other than at
// its natural size. On MSW, wxHtmlImageCell::Draw rescales its bitmap
// to the cell with a bicubic filter whenever the two differ, and the
// cell comes from WIDTH and HEIGHT as written: a 1x1 GIF given
// height="1000000" took 15 s and 2.5 GB. A box over these limits loses
// both attributes. Leaves headroom for the DPI scale wx multiplies in.
static constexpr int kCellMaxSide = 8192;
static constexpr int64_t kCellMaxPixels = 8LL * 1000 * 1000;

// Image fetch threads at once. 4 matches our fetch workers; beyond
// that the benefit tapers off and publishers' CDNs dislike it.
static constexpr size_t kMaxConcurrent = 4;

// Seconds before a render re-queues an image whose fetch failed.
// Long enough that the re-render showing the failure doesn't retry
// immediately; short enough that reopening the entry later does.
static constexpr int64_t kFailRetrySeconds = 60;

// How stale a cached image's last_used may get before a hit bumps it.
// Eviction only needs a rough order, and each bump is a write that
// re-reads the row's whole blob, which a render repeated for every
// arriving image did for every cached image on the page.
static constexpr int64_t kBumpIntervalSeconds = 60 * 60;

// 1x1 transparent GIF standing in for images still being fetched.
// GIF because wxInitAllImageHandlers always includes a decoder for it.
static constexpr const char *kPlaceholderUri =
    "data:image/gif;base64,"
    "R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7";

// A src that DataURIHandler refuses, so wx draws its broken-image
// bitmap, for images whose own src the preview must not load.
static constexpr const char *kUnloadableUri = "data:,";

namespace {

// ---- MIME sniffing -----------------------------------------------

// Derive a MIME type from the leading bytes of an image. We prefer
// this over the HTTP Content-Type header because some CDNs return
// generic "application/octet-stream" or wrong types entirely. For
// the handful of formats feed content uses, magic-number sniffing
// is reliable.
std::string sniff_mime(const std::string &b)
{
    auto u = [&](size_t i) { return (unsigned char)b[i]; };
    if (b.size() >= 8 && u(0) == 0x89 && b[1] == 'P' &&
        b[2] == 'N' && b[3] == 'G')
        return "image/png";
    if (b.size() >= 3 && u(0) == 0xFF && u(1) == 0xD8 && u(2) == 0xFF)
        return "image/jpeg";
    if (b.size() >= 6 &&
        (b.compare(0, 6, "GIF87a") == 0 || b.compare(0, 6, "GIF89a") == 0))
        return "image/gif";
    if (b.size() >= 12 &&
        b.compare(0, 4, "RIFF") == 0 && b.compare(8, 4, "WEBP") == 0)
        return "image/webp";
    // Crude SVG detect: first non-whitespace should open with "<" and
    // the first few hundred bytes should mention "<svg". Guards
    // against random HTML being mistaken for SVG.
    size_t head = std::min<size_t>(b.size(), 512);
    std::string prefix = b.substr(0, head);
    if (prefix.find("<svg") != std::string::npos)
        return "image/svg+xml";
    return "";  // unknown
}

// ---- Image dimensions ---------------------------------------------

struct Dims {
    int w = 0, h = 0;  // 0: unknown
};

static int clamp_dim(long long v)
{
    return v > 0 && v <= INT_MAX ? (int)v : 0;
}

// Natural pixel size from an image's header, zeros if the format is
// unknown or the header is malformed. Only formats wxWidgets 3.2 can
// decode matter: anything else draws as a broken image anyway. The
// bytes come straight off the network, so every read is bounds-
// checked against the buffer.
Dims natural_size(const std::string &b)
{
    auto u = [&](size_t i) { return (unsigned char)b[i]; };
    auto be16 = [&](size_t i) { return (long)u(i) << 8 | u(i + 1); };
    auto be32 = [&](size_t i) {
        return (long long)u(i) << 24 | u(i + 1) << 16 | u(i + 2) << 8 |
               u(i + 3);
    };
    long long w = 0, h = 0;
    if (b.size() >= 24 && u(0) == 0x89 && b.compare(1, 3, "PNG") == 0 &&
        b.compare(12, 4, "IHDR") == 0) {
        // IHDR is always the first chunk; width and height lead it.
        w = be32(16);
        h = be32(20);
    } else if (b.size() >= 10 && b.compare(0, 3, "GIF") == 0) {
        // wx draws the first frame, sized by its image descriptor,
        // which may differ from the logical screen and may even exceed
        // it. Skip the global color table and any extension blocks to
        // reach it; the screen size is the fallback. Little-endian.
        w = u(7) << 8 | u(6);
        h = u(9) << 8 | u(8);
        size_t i = 13;
        if (b.size() > 10 && (u(10) & 0x80)) i += 3 * (2 << (u(10) & 7));
        while (i < b.size()) {
            if (u(i) == 0x2C) {  // image descriptor
                if (i + 9 <= b.size()) {
                    w = u(i + 6) << 8 | u(i + 5);
                    h = u(i + 8) << 8 | u(i + 7);
                }
                break;
            }
            if (u(i) != 0x21) break;  // not an extension either
            i += 2;                   // introducer and label
            while (i < b.size() && u(i) != 0) i += u(i) + 1;  // sub-blocks
            i++;                      // block terminator
        }
    } else if (b.size() >= 4 && u(0) == 0xFF && u(1) == 0xD8) {
        // Walk the marker segments up to the first SOFn frame header.
        // APPn (Exif thumbnails, ICC profiles) and the rest are
        // skipped by their length field.
        size_t i = 2;
        for (;;) {
            if (i >= b.size() || u(i) != 0xFF) return {};
            while (i < b.size() && u(i) == 0xFF) i++;  // fill bytes
            if (i >= b.size()) return {};
            int m = u(i++);
            if (m == 0x01 || (m >= 0xD0 && m <= 0xD8))
                continue;  // standalone markers carry no length
            if (m == 0xD9 || m == 0xDA)
                return {};  // end of image, or scan data before a frame
            if (i + 2 > b.size()) return {};
            long len = be16(i);
            if (len < 2) return {};
            bool sof = m >= 0xC0 && m <= 0xCF &&
                       m != 0xC4 && m != 0xC8 && m != 0xCC;
            if (sof) {
                // length(2) precision(1) height(2) width(2)
                if (len < 7 || i + 7 > b.size()) return {};
                h = be16(i + 3);
                w = be16(i + 5);
                break;
            }
            i += len;
        }
    }
    return {clamp_dim(w), clamp_dim(h)};
}

// ---- DB helpers (UI thread) --------------------------------------

// Groups a render's last_used bumps into one commit. A savepoint
// rather than BEGIN, so it also nests inside a transaction already
// open. If a failed write made SQLite roll the transaction back,
// RELEASE finds no savepoint and does nothing. Not for inserts: a
// SQLITE_FULL can roll back the whole batch, taking rows cache_put
// already reported stored, which would then be refetched forever.
struct CacheBatch {
    sqlite3 *db;
    explicit CacheBatch(sqlite3 *db) : db(db)
    {
        if (db) sqlite3_exec(db, "SAVEPOINT image_cache", nullptr,
                             nullptr, nullptr);
    }
    ~CacheBatch()
    {
        if (db && sqlite3_exec(db, "RELEASE image_cache", nullptr,
                               nullptr, nullptr) != SQLITE_OK &&
            !sqlite3_get_autocommit(db)) {
            // Commit refused: drop the batch rather than leave the
            // connection inside a transaction.
            sqlite3_exec(db, "ROLLBACK TO image_cache", nullptr,
                         nullptr, nullptr);
            sqlite3_exec(db, "RELEASE image_cache", nullptr,
                         nullptr, nullptr);
        }
    }
    CacheBatch(const CacheBatch &) = delete;
    CacheBatch &operator=(const CacheBatch &) = delete;
};

// Look up `url`. On a hit, *size is the image's byte count, and bytes
// holds them unless they are over kInlineMaxBytes, in which case the
// image is only ever shown as a link and its bytes are not wanted.
//
// Such images are stored with an empty blob and their real size, so a
// revisit doesn't download them again, while they don't take cache
// space from images that do get shown. length(bytes) comes from the
// record header, and the CASEs read the size column, which sits past
// the blob, and the blob itself only when needed.
bool cache_get(Elfeed *app, const std::string &url,
               std::string &mime, std::string &bytes, size_t *size)
{
    if (!app->db) return false;
    const char *sql =
        "SELECT mime_type, length(bytes),"
        " CASE WHEN length(bytes) = 0 THEN size END,"
        " CASE WHEN length(bytes) <= ?2 THEN bytes END"
        " FROM image_cache WHERE url = ?1";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, url.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)kInlineMaxBytes);
    bool hit = false;
    bool shed = false;  // an oversize row from before rows could be empty
    bytes.clear();
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        if (auto *t = (const char *)sqlite3_column_text(stmt, 0))
            mime = t;
        sqlite3_int64 n = sqlite3_column_int64(stmt, 1);
        if (n == 0) n = sqlite3_column_int64(stmt, 2);
        else shed = n > (sqlite3_int64)kInlineMaxBytes;
        if (n > 0) {
            *size = (size_t)n;
            if (sqlite3_column_type(stmt, 3) == SQLITE_BLOB)
                bytes.assign((const char *)sqlite3_column_blob(stmt, 3),
                             sqlite3_column_bytes(stmt, 3));
            hit = true;
        }
    }
    sqlite3_finalize(stmt);
    if (!hit) return false;

    // Bump last_used so LRU eviction keeps freshly-viewed images
    // resident, dropping a stale oversize payload on the way. Separate
    // UPDATE so a stray error on the read side still returns cached
    // bytes.
    int64_t now = time(nullptr);
    auto [bumped, fresh] = app->image_bumped.try_emplace(url, 0);
    if (!fresh && !shed && now - bumped->second < kBumpIntervalSeconds)
        return true;
    bumped->second = now;
    const char *bump = shed
        ? "UPDATE image_cache SET last_used = ?, bytes = x'' WHERE url = ?"
        : "UPDATE image_cache SET last_used = ? WHERE url = ?";
    sqlite3_stmt *bstmt;
    if (sqlite3_prepare_v2(app->db, bump, -1, &bstmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_double(bstmt, 1, (double)now);
        sqlite3_bind_text(bstmt, 2, url.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(bstmt);
        sqlite3_finalize(bstmt);
    }
    return true;
}

// Store an image, oversize ones without their bytes (see cache_get).
// Returns whether the row is in the cache afterwards: if not, the
// caller has to record a failure, or every re-render would queue the
// same fetch again.
bool cache_put(Elfeed *app, const std::string &url,
               const std::string &mime, const std::string &bytes)
{
    if (!app->db || bytes.empty()) return false;
    const char *sql =
        "INSERT OR REPLACE INTO image_cache"
        " (url, mime_type, bytes, size, last_used)"
        " VALUES (?, ?, ?, ?, ?)";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, url.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, mime.c_str(), -1, SQLITE_TRANSIENT);
    if (bytes.size() > kInlineMaxBytes)
        sqlite3_bind_zeroblob(stmt, 3, 0);
    else
        sqlite3_bind_blob(stmt, 3, bytes.data(), (int)bytes.size(),
                          SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, (int64_t)bytes.size());
    sqlite3_bind_double(stmt, 5, (double)time(nullptr));
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) return false;
    app->image_bumped[url] = time(nullptr);

    // LRU-evict until we're under the cap. Prepare the two hot
    // statements once outside the loop and rebind each round —
    // preparing-inside-the-loop was compiling the same SQL from
    // scratch on every eviction pass, which is exactly the work
    // SQLite prepared statements exist to skip. Cheap because
    // idx_image_cache_lru makes ORDER BY last_used O(log n) and
    // we stop as soon as the running total dips below the cap.
    // length(bytes), not the size column: it counts what is actually
    // stored, and reads only record headers, where size would walk
    // each blob's overflow chain to reach the column after it.
    sqlite3_stmt *sum_stmt = nullptr;
    sqlite3_prepare_v2(app->db,
        "SELECT COALESCE(SUM(length(bytes)),0) FROM image_cache",
        -1, &sum_stmt, nullptr);

    auto read_total = [&]() -> int64_t {
        int64_t t = 0;
        if (sum_stmt) {
            sqlite3_reset(sum_stmt);
            if (sqlite3_step(sum_stmt) == SQLITE_ROW)
                t = sqlite3_column_int64(sum_stmt, 0);
        }
        return t;
    };

    int64_t total = read_total();
    if (total > kCacheCapBytes) {
        // last_used has one-second resolution, so the oldest 16 can
        // include the row just written; spare it explicitly.
        sqlite3_stmt *evict_stmt = nullptr;
        sqlite3_prepare_v2(app->db,
            "DELETE FROM image_cache WHERE url IN"
            " (SELECT url FROM image_cache WHERE url != ?"
            "  ORDER BY last_used ASC LIMIT ?)",
            -1, &evict_stmt, nullptr);
        while (total > kCacheCapBytes && evict_stmt) {
            // Delete the 16 oldest rows per round; cheap if we're
            // only a little over cap, but quickly converges after
            // a big import.
            sqlite3_reset(evict_stmt);
            sqlite3_bind_text(evict_stmt, 1, url.c_str(), -1,
                              SQLITE_TRANSIENT);
            sqlite3_bind_int(evict_stmt, 2, 16);
            if (sqlite3_step(evict_stmt) != SQLITE_DONE) break;
            if (sqlite3_changes(app->db) == 0) break;
            total = read_total();
        }
        if (evict_stmt) sqlite3_finalize(evict_stmt);
    }
    if (sum_stmt) sqlite3_finalize(sum_stmt);
    return true;
}

// ---- Background fetcher -----------------------------------------

// Fetch queued URLs until the queue is empty, then exit. The result
// stays in image_in_flight until image_cache_process_results has
// stored it, so a render in between doesn't queue it again.
//
// Elfeed may be destroyed while a fetch is in progress (quit), so it
// is reached only through the link, under its lock: see ImageWorkerLink.
void fetch_worker(std::shared_ptr<Elfeed::ImageWorkerLink> link)
{
    for (;;) {
        std::string url;
        {
            std::lock_guard<std::mutex> lg(link->mutex);
            Elfeed *app = link->app;
            if (!app) return;
            std::lock_guard<std::mutex> g(app->image_mutex);
            if (app->image_queue.empty()) {
                app->image_workers--;
                return;
            }
            url = std::move(app->image_queue.front());
            app->image_queue.pop_front();
        }

        HttpDownloadRequest req;
        req.url = url;
        req.user_agent = elfeed_user_agent();
        req.timeout_seconds = 30;

        std::string body;
        body.reserve(64 * 1024);
        req.write = [&body](const char *data, size_t n) {
            // Cap per-image memory so a malicious 4 GiB PNG doesn't
            // blow up the process. 16 MiB is way more than enough for
            // any image a feed reader should display.
            constexpr size_t kMax = 16 * 1024 * 1024;
            if (body.size() + n > kMax) return false;
            body.append(data, n);
            return true;
        };
        req.progress = nullptr;

        HttpDownloadResult res = http_download(req);

        // A cancelled or failed transfer may still carry status 200
        // and a truncated body (the WinHTTP backend sets the status
        // before reading), which would sniff fine and be cached for
        // good.
        Elfeed::ImageInboxItem item;
        item.url = std::move(url);
        if (res.status == 200 && res.error.empty() && !res.cancelled &&
            !body.empty()) {
            item.mime = sniff_mime(body);
            if (!item.mime.empty()) item.bytes = std::move(body);
        }

        std::lock_guard<std::mutex> lg(link->mutex);
        Elfeed *app = link->app;
        if (!app) return;
        {
            std::lock_guard<std::mutex> g(app->image_mutex);
            app->image_inbox.push_back(std::move(item));
        }
        app_wake_ui(app);
    }
}

// Make `urls`, the shown entry's uncached images in document order,
// the fetch queue. Queued URLs the entry no longer wants are dropped,
// so moving on from an image-heavy entry doesn't leave its images
// ahead of the next one's. At most kMaxConcurrent threads fetch: one
// thread and connection per image let a single entry with a few
// hundred images exhaust file descriptors, and with thousands, the
// process's thread limit.
void prefetch(Elfeed *app, const std::vector<std::string> &urls)
{
    std::lock_guard<std::mutex> g(app->image_mutex);
    std::unordered_set<std::string> queued(app->image_queue.begin(),
                                           app->image_queue.end());
    std::unordered_set<std::string> wanted(urls.begin(), urls.end());
    for (auto &u : queued)
        if (!wanted.count(u)) app->image_in_flight.erase(u);

    std::deque<std::string> queue;
    for (auto &u : urls) {
        // A URL in flight but not queued is being fetched right now,
        // or waiting in the inbox.
        if (queued.erase(u) || app->image_in_flight.insert(u).second)
            queue.push_back(u);
    }
    app->image_queue = std::move(queue);

    while (app->image_workers < (int)kMaxConcurrent &&
           (size_t)app->image_workers < app->image_queue.size()) {
        try {
            std::thread(fetch_worker, app->image_link.link).detach();
        } catch (const std::system_error &) {
            break;
        }
        app->image_workers++;
    }
    if (app->image_workers == 0) {
        // Nothing will drain the queue; let a later render try again.
        for (auto &u : app->image_queue) app->image_in_flight.erase(u);
        app->image_queue.clear();
    }
}

// ---- HTML scanner -------------------------------------------------

// Case-insensitive byte compare at a position. Takes the full
// haystack + offset rather than a substring so the caller doesn't
// allocate a temporary std::string for every comparison — the
// previous `iequals(s.substr(i, 3), "img", 3)` style allocated
// once per `<` in the HTML body while scanning for image tags,
// which added up for content-heavy feeds.
static bool iequals_at(const std::string &s, size_t pos,
                       const char *lit, size_t n)
{
    if (pos + n > s.size()) return false;
    for (size_t i = 0; i < n; i++)
        if (std::tolower((unsigned char)s[pos + i]) !=
            std::tolower((unsigned char)lit[i])) return false;
    return true;
}

enum class Tag { img, a, a_end, table, table_end, list, list_end };

// Locate the next <img>, <a>, <table>, <ul> or <ol>, or the closing
// tag of one of the others (case-insensitive), starting at `from`.
// Returns npos if none. We don't try to parse HTML generally; we just
// skip to a literal tag start. Anchors are tracked only so a shrunk
// image already inside a link doesn't get a second one, tables and
// lists because a shrunk image inside one has to be sized differently.
size_t find_tag(const std::string &s, size_t from, Tag *kind)
{
    // Must be followed by whitespace or '>' to count as a tag, so
    // <abbr> and <address> don't pass for <a>.
    auto name_ends = [&](size_t j) {
        if (j >= s.size()) return true;
        char c = s[j];
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
               c == '\f' || c == '>' || c == '/';
    };
    for (size_t i = from; i + 1 < s.size(); i++) {
        if (s[i] != '<') continue;
        if (iequals_at(s, i + 1, "img", 3) && name_ends(i + 4)) {
            *kind = Tag::img;
            return i;
        }
        if (iequals_at(s, i + 1, "a", 1) && name_ends(i + 2)) {
            *kind = Tag::a;
            return i;
        }
        if (iequals_at(s, i + 1, "/a", 2) && name_ends(i + 3)) {
            *kind = Tag::a_end;
            return i;
        }
        if (iequals_at(s, i + 1, "table", 5) && name_ends(i + 6)) {
            *kind = Tag::table;
            return i;
        }
        if (iequals_at(s, i + 1, "/table", 6) && name_ends(i + 7)) {
            *kind = Tag::table_end;
            return i;
        }
        if ((iequals_at(s, i + 1, "ul", 2) || iequals_at(s, i + 1, "ol", 2)) &&
            name_ends(i + 3)) {
            *kind = Tag::list;
            return i;
        }
        if ((iequals_at(s, i + 1, "/ul", 3) || iequals_at(s, i + 1, "/ol", 3)) &&
            name_ends(i + 4)) {
            *kind = Tag::list_end;
            return i;
        }
    }
    return std::string::npos;
}

// Whitespace as wxHtmlTag's attribute parser sees it. Never the C
// library's isspace: wx sets LC_CTYPE to UTF-8 on macOS, where
// isspace(0xA0) is true and would cut a UTF-8 character in half, as
// in "à" (C3 A0), leaving bytes FromUTF8 rejects along with the page.
bool tag_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// One attribute of a tag. [beg, end) is the value without quotes;
// has_value is false for a bare name, or a '=' with nothing after it.
struct Attr {
    size_t at, name_end;  // name
    size_t beg, end;      // value
    size_t stop;          // just past the attribute, closing quote included
    bool has_value;
};

// Walk the attributes of the tag starting at s[from] ('<') left to
// right, as wxHtmlTag's constructor does, calling f(Attr) for each
// until f returns false (the walk goes on to find the end). Values are skipped whole, so neither a '>'
// nor an attribute name inside a quoted value counts. Returns the
// index of the tag's closing '>', or npos if a quote is never closed
// or the tag never ends.
template <class F>
size_t walk_attrs(const std::string &s, size_t from, F f)
{
    size_t i = from + 1;
    while (i < s.size() && !tag_space(s[i]) && s[i] != '>') i++;  // name
    bool done = false;
    for (;;) {
        while (i < s.size() && tag_space(s[i])) i++;
        if (i >= s.size()) return std::string::npos;
        if (s[i] == '>') return i;
        Attr a{};
        a.at = i;
        while (i < s.size() && !tag_space(s[i]) && s[i] != '=' &&
               s[i] != '>')
            i++;
        a.name_end = i;
        size_t j = i;
        while (j < s.size() && tag_space(s[j])) j++;
        if (j < s.size() && s[j] == '=') {
            j++;
            while (j < s.size() && tag_space(s[j])) j++;
            if (j >= s.size()) return std::string::npos;
            char q = s[j];
            if (q == '"' || q == '\'') {
                size_t e = s.find(q, j + 1);
                if (e == std::string::npos) return std::string::npos;
                a.beg = j + 1;
                a.end = e;
                i = e + 1;
                a.has_value = true;
            } else if (q != '>') {
                size_t e = j;
                while (e < s.size() && !tag_space(s[e]) && s[e] != '>') e++;
                a.beg = j;
                a.end = e;
                i = e;
                a.has_value = true;
            } else {
                i = j;  // "name=>": wx drops the attribute
            }
        }
        a.stop = i;
        if (!done) done = !f(a);
    }
}

// Index of the '>' closing the tag at s[from]. One stray quote must
// not swallow the rest of the document, so an unclosed quote falls
// back to the first '>'.
size_t find_tag_end(const std::string &s, size_t from)
{
    size_t e = walk_attrs(s, from, [](const Attr &) { return true; });
    return e != std::string::npos ? e : s.find('>', from);
}

// Locate the first `name` attribute (case-insensitive) in a complete
// tag. On success [*beg, *end) spans the value without its quotes,
// and *at, if given, is where the name starts. wx takes the first of
// duplicate attributes, so a first match without a value counts as
// absent rather than scanning on.
bool find_attr(const std::string &tag, const char *name,
               size_t *beg, size_t *end, size_t *at = nullptr)
{
    size_t n = std::strlen(name);
    bool found = false;
    walk_attrs(tag, 0, [&](const Attr &a) {
        if (a.name_end - a.at != n || !iequals_at(tag, a.at, name, n))
            return true;
        if (a.has_value) {
            *beg = a.beg;
            *end = a.end;
            if (at) *at = a.at;
            found = true;
        }
        return false;
    });
    return found;
}

// Drop every `name` attribute from `tag`, with its leading whitespace.
// Every one, since wx honors the first and a later duplicate would
// take its place.
void remove_attr(std::string &tag, const char *name)
{
    size_t n = std::strlen(name);
    std::string out;
    size_t copied = 0;
    walk_attrs(tag, 0, [&](const Attr &a) {
        if (a.has_value && a.name_end - a.at == n &&
            iequals_at(tag, a.at, name, n)) {
            size_t at = a.at;
            while (at > copied && tag_space(tag[at - 1])) at--;
            out.append(tag, copied, at - copied);
            copied = a.stop;
        }
        return true;
    });
    if (copied == 0) return;
    out.append(tag, copied, std::string::npos);
    tag = std::move(out);
}

// Decode the character references in an attribute value lifted from
// entry HTML. RSS descriptions and Atom type="html" content keep their
// HTML-level escaping, so a CDN URL with two query parameters arrives
// as "?w=800&amp;sig=abc" (or WordPress's "&#038;"), which the server
// would see as a parameter named "amp;sig". Only the XML names and
// numeric references, and only with their ';': that covers what
// escapes URLs, and a bare "&copy=1" in a query must stay as it is.
std::string decode_refs(const std::string &v)
{
    std::string out;
    out.reserve(v.size());
    for (size_t i = 0; i < v.size(); i++) {
        if (v[i] != '&') {
            out += v[i];
            continue;
        }
        size_t semi = v.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 10) {
            out += v[i];
            continue;
        }
        std::string ref = v.substr(i + 1, semi - i - 1);
        long cp = -1;
        if (ref == "amp") cp = '&';
        else if (ref == "lt") cp = '<';
        else if (ref == "gt") cp = '>';
        else if (ref == "quot") cp = '"';
        else if (ref == "apos") cp = '\'';
        else if (ref.size() > 1 && ref[0] == '#') {
            bool hex = ref[1] == 'x' || ref[1] == 'X';
            const char *digits = ref.c_str() + 1 + hex;
            char *e;
            long n = *digits ? std::strtol(digits, &e, hex ? 16 : 10) : -1;
            if (*digits && *e == 0 && std::isxdigit((unsigned char)*digits))
                cp = n;
        }
        if (cp <= 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out += v[i];
            continue;
        }
        if (cp < 0x80) {
            out += (char)cp;
        } else if (cp < 0x800) {
            out += (char)(0xC0 | cp >> 6);
            out += (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += (char)(0xE0 | cp >> 12);
            out += (char)(0x80 | (cp >> 6 & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        } else {
            out += (char)(0xF0 | cp >> 18);
            out += (char)(0x80 | (cp >> 12 & 0x3F));
            out += (char)(0x80 | (cp >> 6 & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        }
        i = semi;
    }
    return out;
}

bool is_http_url(const std::string &s)
{
    return iequals_at(s, 0, "http://", 7) || iequals_at(s, 0, "https://", 8);
}

// Extract the src URL from a complete <img> tag, as the one string
// used for the cache key, the failure record, the fetch and the link:
// references decoded, padding trimmed as HTML does, and an http(s)
// scheme lowercased, since the HTTP client accepts only that spelling.
// Empty if not present.
std::string extract_src(const std::string &tag)
{
    size_t beg, end;
    if (!find_attr(tag, "src", &beg, &end)) return {};
    std::string src = decode_refs(tag.substr(beg, end - beg));
    auto pad = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
    };
    size_t b = 0, e = src.size();
    while (b < e && pad(src[b])) b++;
    while (e > b && pad(src[e - 1])) e--;
    src = src.substr(b, e - b);
    if (is_http_url(src))
        for (size_t i = 0; src[i] != ':'; i++)
            src[i] = (char)std::tolower((unsigned char)src[i]);
    return src;
}

// Build a data: URI from the cached bytes.
std::string make_data_uri(const std::string &mime, const std::string &bytes)
{
    wxString b64 =
        wxBase64Encode(bytes.data(), bytes.size());
    std::string out = "data:";
    out += mime;
    out += ";base64,";
    out.append(b64.utf8_string());
    return out;
}

// Human-readable size for the "too big to inline" link label.
// Keeps the message short; a user looking at a 5.7 MB GIF knows
// why they're seeing a link instead of the picture.
std::string format_bytes(size_t n)
{
    const char *units[] = {"B", "KB", "MB", "GB"};
    int u = 0;
    double d = (double)n;
    while (d >= 1024 && u + 1 < (int)(sizeof(units) / sizeof(*units))) {
        d /= 1024;
        u++;
    }
    char buf[32];
    if (u == 0) snprintf(buf, sizeof(buf), "%zu %s", n, units[u]);
    else        snprintf(buf, sizeof(buf), "%.1f %s", d, units[u]);
    return buf;
}

// Escape a decoded URL for a double-quoted attribute of ours. wx
// decodes it again when reading the href.
std::string attr_escape(const std::string &v)
{
    std::string out;
    out.reserve(v.size());
    for (char c : v) {
        switch (c) {
        case '&': out += "&amp;";  break;
        case '"': out += "&quot;"; break;
        case '<': out += "&lt;";   break;
        case '>': out += "&gt;";   break;
        default:  out += c;
        }
    }
    return out;
}

// The size, in HTML pixels, at which wxHtmlImageCell would draw `tag`.
// Each of WIDTH and HEIGHT, if an integer as wxHtmlTag parses it,
// stands alone; the other dimension stays natural (from `bytes`)
// rather than following the aspect ratio. WIDTH may carry a "px"
// suffix, HEIGHT may not. Width zero when unknown or when WIDTH is a
// percentage, which already follows the pane.
Dims display_size(const std::string &tag, const std::string &bytes)
{
    Dims d = natural_size(bytes);
    auto parse = [](std::string v, int *out) {
        char *e;
        long n = std::strtol(v.c_str(), &e, 10);
        if (e == v.c_str() || *e != 0) return false;
        *out = clamp_dim(n);
        return true;
    };
    size_t beg, end;
    if (find_attr(tag, "width", &beg, &end) && end > beg) {
        std::string v = tag.substr(beg, end - beg);
        if (v.back() == '%') return {};
        if (v.size() > 2 && v.compare(v.size() - 2, 2, "px") == 0)
            v.resize(v.size() - 2);
        parse(v, &d.w);  // unparseable (e.g. "auto"): natural size
    }
    if (find_attr(tag, "height", &beg, &end))
        parse(tag.substr(beg, end - beg), &d.h);
    return d;
}

// Whether wxHtmlImageCell would draw `tag` scaled into a box over the
// kCellMax limits. `nat` is the bitmap's size, `pane` the container
// width a percent WIDTH is taken of (wx caps the percentage at 100),
// unknown when <= 0. A bitmap left at its natural size is never
// rescaled, so only a box differing from it counts.
bool cell_too_big(const std::string &tag, Dims nat, int pane)
{
    long long w = nat.w, h = nat.h;
    size_t beg, end;
    bool has_h = find_attr(tag, "height", &beg, &end);
    long long attr_h = 0;
    if (has_h) {
        std::string v = tag.substr(beg, end - beg);
        char *e;
        attr_h = std::strtoll(v.c_str(), &e, 10);
        has_h = e != v.c_str() && *e == 0;
    }
    if (find_attr(tag, "width", &beg, &end) && end > beg &&
        tag[end - 1] == '%') {
        long long p = std::strtoll(tag.substr(beg, end - beg).c_str(),
                                   nullptr, 10);
        p = std::clamp(p, 0LL, 100LL);
        if (pane <= 0) pane = nat.w;
        w = (long long)pane * p / 100;
        if (has_h) h = attr_h;
        else if (nat.w > 0) h = (long long)nat.h * w / nat.w;
    } else {
        Dims d = display_size(tag, {});
        if (d.w > 0) w = d.w;
        if (has_h) h = attr_h;
    }
    if (w == nat.w && h == nat.h) return false;
    return w < 0 || h < 0 || w > kCellMaxSide || h > kCellMaxSide ||
           w * h > kCellMaxPixels;
}

// Rewrite `tag` to fill the width of its container. wxHtmlImageCell
// derives a percent width's height from the bitmap's aspect ratio
// only when HEIGHT is absent, so the original height has to go too
// or the image would be squashed.
std::string fit_tag(std::string tag)
{
    remove_attr(tag, "width");
    remove_attr(tag, "height");
    tag.insert(4, " width=\"100%\"");  // after "<img"
    return tag;
}

// Rewrite `tag`, drawn at `d`, to `w` pixels wide in proportion.
std::string pin_tag(std::string tag, Dims d, int w)
{
    remove_attr(tag, "width");
    remove_attr(tag, "height");
    long long h = std::max(1LL, (long long)d.h * w / d.w);
    tag.insert(4, " width=\"" + std::to_string(w) + "\" height=\"" +
                  std::to_string(h) + "\"");  // after "<img"
    return tag;
}

// The width a <table> adds around a single column's content, in HTML
// pixels: wxHtmlTableCell puts cell spacing on both sides of the
// column, padding inside the cell and the border outside, with
// defaults of 2, 3 and 0. An image pinned to the full pane width
// inside a default table would overflow it by 10 pixels, enough for a
// horizontal scrollbar. Values are clamped so a hostile cellpadding
// can't squeeze every image in the table down to nothing; past the
// clamp the table overflows, as it would anyway. A table with several
// columns still overflows, as no subtraction can account for its
// siblings.
int table_margin(const std::string &tag)
{
    int spacing = 2, padding = 3, border = 0;
    bool seen[3] = {};
    walk_attrs(tag, 0, [&](const Attr &a) {
        static const char *const names[3] = {
            "cellspacing", "cellpadding", "border",
        };
        int *vals[3] = {&spacing, &padding, &border};
        for (int k = 0; k < 3; k++) {
            size_t n = std::strlen(names[k]);
            if (seen[k] || a.name_end - a.at != n ||
                !iequals_at(tag, a.at, names[k], n))
                continue;
            seen[k] = true;  // wx honors the first of duplicates
            std::string v = a.has_value ? tag.substr(a.beg, a.end - a.beg)
                                        : std::string();
            if (k == 2 && v.empty()) {
                border = 1;  // a bare BORDER, as wx reads it
                break;
            }
            char *e;
            long x = std::strtol(v.c_str(), &e, 10);
            if (e != v.c_str() && *e == 0)
                *vals[k] = (int)std::clamp(x, 0L, 64L);
            break;
        }
        return true;
    });
    return 2 * (spacing + padding + border);
}

// Replace the src value in `tag` with `new_src`, keeping the rest of
// the tag intact.
std::string replace_src(const std::string &tag, const std::string &new_src)
{
    size_t beg, end;
    if (!find_attr(tag, "src", &beg, &end)) return tag;
    std::string out;
    out.reserve(tag.size() + new_src.size());
    out.append(tag, 0, beg);
    out.append(new_src);
    out.append(tag, end, std::string::npos);
    return out;
}

// Build the stand-in tag for an image still being fetched.
std::string placeholder_tag(const std::string &tag)
{
    std::string out = replace_src(tag, kPlaceholderUri);
    // wxHtmlImageCell derives a percent width's height from the
    // bitmap's aspect ratio unless HEIGHT parses as an integer, so a
    // 1x1 pixel at width="100%" would reserve a blank square as tall
    // as the pane is wide, then collapse when the real image lands.
    // Pin it to one pixel. Inserted first so it shadows an unusable
    // HEIGHT (e.g. "auto"), since wx takes the first duplicate.
    size_t wb, we, hb, he;
    if (find_attr(out, "width", &wb, &we) &&
        out.find('%', wb) < we) {
        bool int_height = false;
        if (find_attr(out, "height", &hb, &he) && he > hb) {
            std::string h = out.substr(hb, he - hb);
            char *e;
            std::strtol(h.c_str(), &e, 10);
            int_height = e != h.c_str() && *e == 0;
        }
        if (!int_height)
            out.insert(4, " height=\"1\"");  // after "<img"
    }
    return out;
}

} // namespace

// ---- Public API ---------------------------------------------------

std::string image_cache_inline(Elfeed *app, const std::string &html,
                               int max_width, int list_indent,
                               ImageFit *fit)
{
    std::string out;
    out.reserve(html.size());
    std::vector<std::string> to_fetch;
    int64_t now = time(nullptr);
    *fit = {};
    bool in_link = false;
    std::vector<int> tables;  // each open table's table_margin
    int table_margins = 0;    // their sum
    int list_depth = 0;
    CacheBatch batch(app->inline_images ? app->db : nullptr);

    // Whether an image of `size` bytes, `bytes` if we have them, may
    // be inlined, charging it to the page if so. The empty string means
    // yes; otherwise it's the label for the link shown instead. wx
    // decodes every image to a full-size bitmap on the UI thread, on
    // each render, so a small PNG that unpacks to 16000x16000 costs
    // gigabytes and seconds, and so do enough ordinary photos at once.
    // Dimensions we can't read (WebP, SVG, corrupt files) mean nothing
    // wx 3.2 can decode either: it would only draw a broken image and
    // log an error.
    int64_t page_bytes = 0, page_pixels = 0;
    auto over_budget = [&](size_t size, const std::string &bytes)
        -> std::string {
        if (size > kInlineMaxBytes || bytes.empty()) return format_bytes(size);
        Dims d = natural_size(bytes);
        int64_t pixels = (int64_t)d.w * d.h;
        if (pixels > kInlineMaxPixels)
            return std::to_string(d.w) + "x" + std::to_string(d.h);
        if (pixels <= 0 ||
            page_bytes + (int64_t)size > kPageMaxBytes ||
            page_pixels + pixels > kPageMaxPixels)
            return format_bytes(size);
        page_bytes += size;
        page_pixels += pixels;
        return {};
    };

    // Shrink `tag`, drawn at `d`, if it overflows the pane, and say
    // whether it did. Every width that could be shrunk is recorded, as
    // the pane width it needs, so the caller can tell when a resize
    // changes the answer for any.
    //
    // A percent width follows the pane by itself, but not inside a
    // table or a list: wxHtmlTableCell sizes a table without a width
    // from its columns' widest content, measured with each cell laid
    // out a few pixels wide, where a percent image is a few pixels too,
    // and wxHtmlListCell measures its rows the same way. The table
    // would collapse around it (Blogger puts every captioned image in
    // one), a list to its longest line of text, or to nothing for an
    // image-only item. There it gets a width in pixels instead, which
    // needs a height to keep its shape, and a re-render on any resize.
    // Each list level indents its content by list_indent, and each
    // table level by its table_margin.
    auto shrink = [&](std::string &tag, Dims d) {
        bool pin = !tables.empty() || list_depth;
        if (d.w <= 0 || (pin && d.h <= 0)) return false;
        int indent = list_depth * std::max(list_indent, 0) + table_margins;
        fit->widths.push_back(d.w + indent);
        if (max_width <= 0 || d.w + indent <= max_width) return false;
        if (pin) {
            tag = pin_tag(tag, d, std::max(max_width - indent, 1));
            fit->pinned = true;
        } else {
            tag = fit_tag(tag);
        }
        return true;
    };

    // Shrink `tag` as above, then make sure the box it ends up in is
    // within the kCellMax limits, falling back to the bitmap's natural
    // size, which over_budget has bounded, shrunk if need be. Fitting
    // can be what overflows: a percent width takes its height from the
    // bitmap's shape, which a too-wide WIDTH may have hidden.
    auto bound = [&](std::string &tag, const std::string &bytes, Dims nat,
                     bool shrinkable) {
        std::string t = tag;
        size_t nwidths = fit->widths.size();
        bool pinned = fit->pinned;
        bool shrunk = shrinkable && shrink(t, display_size(t, bytes));
        if (!cell_too_big(t, nat, max_width)) {
            tag = std::move(t);
            return shrunk;
        }
        fit->widths.resize(nwidths);
        fit->pinned = pinned;
        remove_attr(tag, "width");
        remove_attr(tag, "height");
        return shrinkable && shrink(tag, display_size(tag, bytes));
    };

    // Feed-embedded images get the same limits and fitting as fetched
    // ones. Not linked when shrunk: a data: href goes nowhere useful.
    // wx is only ever handed the bytes measured here, re-encoded, since
    // its own reading of the src is laxer than extract_src's: it takes
    // "&#65" without the ';', for one, so a payload decode_data_uri
    // rejects could still decode there, at any size.
    auto data_image = [&](std::string tag, const std::string &src,
                          bool shrinkable) {
        std::string bytes;
        if (!decode_data_uri(src, bytes)) {
            bound(tag, {}, Dims{29, 31}, false);
            out.append(replace_src(tag, kUnloadableUri));
            return;
        }
        std::string over = over_budget(bytes.size(), bytes);
        if (!over.empty()) {
            out.append("[Image: " + over + "]");
            return;
        }
        bound(tag, bytes, natural_size(bytes), shrinkable);
        std::string mime = sniff_mime(bytes);
        if (mime.empty()) mime = "application/octet-stream";
        out.append(replace_src(tag, make_data_uri(mime, bytes)));
    };

    size_t i = 0;
    while (i < html.size()) {
        Tag kind;
        size_t tag_start = find_tag(html, i, &kind);
        if (tag_start == std::string::npos) {
            out.append(html, i, std::string::npos);
            break;
        }
        size_t tag_end = find_tag_end(html, tag_start);
        if (tag_end == std::string::npos) {
            out.append(html, i, std::string::npos);
            break;
        }

        // Everything before the tag copies through verbatim.
        out.append(html, i, tag_start - i);

        std::string tag = html.substr(tag_start, tag_end - tag_start + 1);
        if (kind == Tag::table) {
            tables.push_back(table_margin(tag));
            table_margins += tables.back();
        } else if (kind == Tag::table_end) {
            if (!tables.empty()) {
                table_margins -= tables.back();
                tables.pop_back();
            }
        } else if (kind == Tag::list) {
            list_depth++;
        } else if (kind == Tag::list_end) {
            list_depth -= list_depth > 0;
        } else if (kind != Tag::img) {
            // Links don't nest: a new <a> ends the previous one. An
            // <a name=...> target isn't clickable, so it doesn't count.
            size_t beg, end;
            in_link = kind == Tag::a && find_attr(tag, "href", &beg, &end);
        }
        if (kind != Tag::img) {
            out.append(tag);
            i = tag_end + 1;
            continue;
        }
        std::string src = extract_src(tag);

        if (iequals_at(src, 0, "data:", 5)) {
            data_image(tag, src, app->inline_images);
        } else if (!app->inline_images) {
            // wx shows its broken-image bitmap, scaled to the
            // attributes. The src is replaced, not left for
            // OnOpeningURL to refuse, because wx may read it
            // differently, e.g. "&#100ata:..." as a data: URI.
            bound(tag, {}, Dims{29, 31}, false);
            out.append(replace_src(tag, kUnloadableUri));
        } else if (!src.empty() && is_http_url(src)) {
            std::string mime, bytes;
            size_t size = 0;
            if (cache_get(app, src, mime, bytes, &size)) {
                std::string over = over_budget(size, bytes);
                if (!over.empty()) {
                    // Emit a clickable link instead — small label, no
                    // expensive render, user can open the real image
                    // in a browser if they want.
                    out.append("<a href=\"");
                    out.append(attr_escape(src));
                    out.append("\">[Image: ");
                    out.append(over);
                    out.append("]</a>");
                } else if (bound(tag, bytes, natural_size(bytes), true)) {
                    // wx scales it down to the pane, losing detail, so
                    // link the original for the browser unless a link
                    // already surrounds it.
                    std::string img = replace_src(tag,
                        make_data_uri(mime, bytes));
                    if (in_link) {
                        out.append(img);
                    } else {
                        out.append("<a href=\"");
                        out.append(attr_escape(src));
                        out.append("\">");
                        out.append(img);
                        out.append("</a>");
                    }
                } else {
                    out.append(replace_src(tag,
                        make_data_uri(mime, bytes)));
                }
            } else if (auto f = app->image_failed.find(src);
                       f != app->image_failed.end()) {
                // A blank placeholder would hide this image for good,
                // so say what happened and link the original. Retry
                // once the failure is a little stale, so a transient
                // error doesn't stick for the session, but not from
                // the re-render the failure itself triggered, which
                // would fetch every failing URL twice back to back.
                out.append("<a href=\"");
                out.append(attr_escape(src));
                out.append("\">[Image unavailable]</a>");
                fit->waiting.insert(src);
                if (now - f->second >= kFailRetrySeconds)
                    to_fetch.push_back(src);
            } else {
                // Miss: wxHtmlWindow can't load http(s) itself and
                // would draw its red-X broken-image icon, which reads
                // as an error while the fetch is merely pending. A
                // transparent pixel keeps any width/height attributes
                // reserving layout space until the re-render lands,
                // though no wider than the pane, or a horizontal
                // scrollbar would come and go with the fetch.
                shrink(tag, display_size(tag, {}));
                std::string ph = placeholder_tag(tag);
                if (cell_too_big(ph, Dims{1, 1}, max_width)) {
                    remove_attr(ph, "width");
                    remove_attr(ph, "height");
                }
                out.append(ph);
                fit->waiting.insert(src);
                to_fetch.push_back(src);
            }
        } else {
            bound(tag, {}, Dims{29, 31}, false);
            out.append(replace_src(tag, kUnloadableUri));
        }

        i = tag_end + 1;
    }

    if (app->inline_images) prefetch(app, to_fetch);

    return out;
}

void image_cache_process_results(Elfeed *app,
                                 std::vector<std::string> *changed)
{
    std::vector<Elfeed::ImageInboxItem> drained;
    {
        std::lock_guard<std::mutex> g(app->image_mutex);
        drained.swap(app->image_inbox);
    }
    int64_t now = time(nullptr);
    for (auto &item : drained) {
        if (item.mime.empty() || item.bytes.empty()) {
            // Don't cache the miss, but re-render the first time it
            // fails so the placeholder becomes a visible link. A
            // failed retry only refreshes the timestamp: the link is
            // already showing.
            auto [it, fresh] = app->image_failed.try_emplace(item.url, now);
            it->second = now;
            if (fresh) changed->push_back(item.url);
            continue;
        }
        if (!cache_put(app, item.url, item.mime, item.bytes)) {
            // Treated as a failed fetch, so the 60-second retry limit
            // applies instead of a refetch on every re-render.
            elfeed_log(app, LOG_ERROR, "Image cache write failed: %s",
                       app->db ? sqlite3_errmsg(app->db) : "no database");
            auto [it, fresh] = app->image_failed.try_emplace(item.url, now);
            it->second = now;
            if (fresh) changed->push_back(item.url);
            continue;
        }
        app->image_failed.erase(item.url);
        changed->push_back(item.url);
    }

    // Only now is each URL in the cache or image_failed, so only now
    // may a render queue it again.
    std::lock_guard<std::mutex> g(app->image_mutex);
    for (auto &item : drained) app->image_in_flight.erase(item.url);
}
