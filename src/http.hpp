#ifndef ELFEED_HTTP_HPP
#define ELFEED_HTTP_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

struct HttpRequest {
    std::string url;
    std::string etag;            // If-None-Match
    std::string last_modified;   // If-Modified-Since
    std::string user_agent;
    // Bounds each connect / network wait. The whole request, redirects
    // included, is abandoned after 10x this, so a server trickling
    // bytes can't hold a worker indefinitely.
    int timeout_seconds = 30;
    int max_redirects = 5;
    // Decompressed body cap; larger responses fail ("response too
    // large") instead of growing until allocation fails.
    size_t max_body_bytes = (size_t)100 << 20;
    // Optional. Once this reads false the request fails as
    // "cancelled"; http_abort interrupts one already blocked.
    const std::atomic<bool> *active = nullptr;
    // Windows only: answer NTLM/Negotiate challenges from intranet
    // hosts with the user's logon credentials, as WinHTTP does by
    // default. For URLs the user configured; never for feed content.
    bool allow_autologon = false;
};

struct HttpResponse {
    int status = 0;              // 0 on transport error (see `error`)
    std::string body;
    std::string etag;
    std::string last_modified;
    std::string final_url;       // after redirects (may be empty if unchanged)
    std::string error;           // empty on success
};

// Perform a single HTTP GET. Synchronous; call from a worker thread.
HttpResponse http_fetch(const HttpRequest &req);

// Interrupt every in-flight http_fetch / http_download whose `active`
// is this pointer, so a quitting app needn't wait out the timeouts.
// Store false into *active first: that also stops requests not yet
// started. Thread-safe.
void http_abort(const std::atomic<bool> *active);

// Initialize the HTTP subsystem (loads CA bundle on POSIX, etc.).
// Returns empty string on success, or an error message on failure.
// Safe to call multiple times; each CA configuration's error is
// reported by one call only. The request functions initialize on
// demand, so this exists to surface the error, not as a precondition.
std::string http_init();

#ifndef _WIN32
// CA bundle for HTTPS from the `ca-file` directive, or empty for the
// auto-detected system bundle. Takes effect on the next request;
// requests already connected keep the bundle they started with.
// WinHTTP always uses the Windows certificate store, so Windows has
// no such setting.
void http_set_ca_file(const std::string &path);
#endif

// Streaming HTTP GET. Bytes are delivered via `write`; callers stream
// them to disk. Both `write` and `progress` return false to cancel.
// For use from a worker thread — the call blocks for the full transfer.
struct HttpDownloadRequest {
    std::string url;
    std::string user_agent;
    // 0 = long-lived: connect capped at 30 s, a stall at 5 min.
    int timeout_seconds = 0;
    int max_redirects = 5;
    const std::atomic<bool> *active = nullptr;  // as in HttpRequest
    std::function<bool(const char *data, size_t n)> write;
    std::function<bool(uint64_t current, uint64_t total)> progress;
};

struct HttpDownloadResult {
    int status = 0;
    uint64_t bytes = 0;
    bool cancelled = false;
    std::string error;
};

HttpDownloadResult http_download(const HttpDownloadRequest &req);

#endif
