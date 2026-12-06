// HTTP client for Windows using WinHTTP + the system CA store (Schannel).
// On POSIX, see http_posix.cpp instead.

#include "http.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#include <windows.h>
#include <winhttp.h>

std::string http_init() { return {}; }

static std::wstring to_wide(const std::string &s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(),
                                nullptr, 0);
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
    return out;
}

static std::string from_wide(const std::wstring &s)
{
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(),
                                nullptr, 0, nullptr, nullptr);
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n,
                        nullptr, nullptr);
    return out;
}

static std::string win_error(DWORD err)
{
    LPWSTR msg = nullptr;
    DWORD n = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_FROM_HMODULE,
        GetModuleHandleW(L"winhttp.dll"), err,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        (LPWSTR)&msg, 0, nullptr);
    std::string out;
    if (n > 0 && msg) {
        out = from_wide(std::wstring(msg, n));
        while (!out.empty() &&
               (out.back() == '\r' || out.back() == '\n' || out.back() == ' '))
            out.pop_back();
    } else {
        out = "Windows error " + std::to_string((unsigned)err);
    }
    if (msg) LocalFree(msg);
    return out;
}

// Query a single response header. Returns empty if not present.
static std::string query_header(HINTERNET req, const wchar_t *name)
{
    DWORD size = 0;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_CUSTOM, name, nullptr, &size,
                        WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0)
        return {};
    std::wstring buf(size / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_CUSTOM, name, buf.data(),
                             &size, WINHTTP_NO_HEADER_INDEX))
        return {};
    buf.resize(size / sizeof(wchar_t));
    // Strip trailing null if present
    while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
    return from_wide(buf);
}

namespace {

struct Handle {
    HINTERNET h = nullptr;
    explicit Handle(HINTERNET h) : h(h) {}
    ~Handle() { if (h) WinHttpCloseHandle(h); }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    explicit operator bool() const { return h != nullptr; }
};

// In-flight request handles, so http_abort can cancel a worker blocked
// in a synchronous WinHTTP call (closing the request handle from
// another thread is WinHTTP's documented way to do that) instead of
// letting a quitting app wait out the timeouts.
struct LiveReq {
    HINTERNET hreq;
    const std::atomic<bool> *active;
    bool closed;
};
std::mutex g_live_mutex;
std::vector<LiveReq *> g_live;

// Owns the request handle. If http_abort closed it, it must not be
// closed again, and after ok() turns false the handle must not be
// used: the value may be stale.
class LiveGuard {
    LiveReq rec_;
    bool registered_ = false;
public:
    LiveGuard(HINTERNET hreq, const std::atomic<bool> *active)
        : rec_{hreq, active, false}
    {
        if (!active) return;
        std::lock_guard lock(g_live_mutex);
        if (!active->load()) return;
        g_live.push_back(&rec_);
        registered_ = true;
    }
    HINTERNET get() const { return rec_.hreq; }
    bool ok() const
    {
        return !rec_.active || (registered_ && rec_.active->load());
    }
    ~LiveGuard()
    {
        std::lock_guard lock(g_live_mutex);
        if (registered_) {
            for (size_t i = 0; i < g_live.size(); i++) {
                if (g_live[i] == &rec_) {
                    g_live.erase(g_live.begin() + (ptrdiff_t)i);
                    break;
                }
            }
        }
        if (!rec_.closed) WinHttpCloseHandle(rec_.hreq);
    }
    LiveGuard(const LiveGuard &) = delete;
    LiveGuard &operator=(const LiveGuard &) = delete;
};

struct Target {
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = 0;
    bool https = false;
};

bool crack_url(const std::string &url, Target &t, std::string &error)
{
    auto wurl = to_wide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength  = DWORD(-1);
    uc.dwUrlPathLength   = DWORD(-1);
    uc.dwExtraInfoLength = DWORD(-1);
    uc.dwSchemeLength    = DWORD(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc)) {
        error = "bad URL: " + win_error(GetLastError());
        return false;
    }
    t.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    t.path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength)
        t.path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    // The fragment is client-side only and must not reach the request
    // line; a query straight after the host still needs its "/".
    size_t hash = t.path.find(L'#');
    if (hash != std::wstring::npos) t.path.erase(hash);
    if (t.path.empty() || t.path[0] != L'/') t.path.insert(0, L"/");
    // Anything else would be sent to the host as HTTP anyway.
    if (uc.nScheme != INTERNET_SCHEME_HTTP &&
        uc.nScheme != INTERNET_SCHEME_HTTPS) {
        error = "invalid URL";
        return false;
    }
    t.https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    t.port = uc.nPort;
    return true;
}

void CALLBACK on_redirect(HINTERNET, DWORD_PTR context, DWORD status,
                          LPVOID, DWORD)
{
    if (status == WINHTTP_CALLBACK_STATUS_REDIRECT && context)
        *(bool *)context = true;
}

// WinHTTP's default policy refuses https to http redirects, which
// the POSIX backend follows (as browsers and curl -L do), so a podcast
// enclosure behind an https tracking prefix that hands off to an http
// CDN failed only on Windows. fetch.cpp keeps such a redirect out of
// its "consider updating config" advice.
void allow_downgrade_redirects(HINTERNET session)
{
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY,
                     &policy, sizeof(policy));
}

// WINHTTP_ACCESS_TYPE_DEFAULT_PROXY reads only the machine-wide
// netsh proxy, so on a network where Windows Settings configure a
// proxy (manually, by PAC script or by WPAD), browsers worked and every
// request here went direct and failed. AUTOMATIC_PROXY follows the
// user's settings, but only on 8.1 and later; older WinHTTP rejects it.
HINTERNET open_session(const std::wstring &user_agent)
{
    HINTERNET s = WinHttpOpen(user_agent.c_str(),
                              WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    if (s) return s;
    return WinHttpOpen(user_agent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
}

// At WinHTTP's default MEDIUM level, hosts it deems intranet (with a
// proxy configured, those it bypasses, which for "<local>" means every
// dot-less name) get the logged-on user's NTLM/Negotiate credentials
// without the app seeing a challenge. Image and enclosure URLs come
// from feed content, so an <img src="http://fileserver/x.png"> could
// collect a NetNTLM response for whoever answers to that name. HIGH
// still authenticates to loopback. A failure leaves the default.
void set_autologon(HINTERNET hreq, bool allow)
{
    if (allow) return;
    DWORD level = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
    WinHttpSetOption(hreq, WINHTTP_OPTION_AUTOLOGON_POLICY,
                     &level, sizeof(level));
}

// Send and wait for the response headers. Two documented results ask
// for a retry on the same handle rather than failure: a TLS server
// requesting a client certificate, even an optional one (nginx
// ssl_verify_client optional), which curl and browsers just decline;
// and RESEND_REQUEST. Returns false with the error left in
// GetLastError().
bool send_request(HINTERNET hreq, DWORD_PTR context)
{
    for (int attempt = 0;; attempt++) {
        if (WinHttpSendRequest(hreq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                               WINHTTP_NO_REQUEST_DATA, 0, 0, context) &&
            WinHttpReceiveResponse(hreq, nullptr))
            return true;
        DWORD err = GetLastError();
        if (attempt == 2) break;
        if (err == ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED) {
            if (!WinHttpSetOption(hreq, WINHTTP_OPTION_CLIENT_CERT_CONTEXT,
                                  WINHTTP_NO_CLIENT_CERT_CONTEXT, 0)) {
                SetLastError(err);
                return false;
            }
        } else if (err != ERROR_WINHTTP_RESEND_REQUEST) {
            SetLastError(err);
            return false;
        }
    }
    return false;
}

} // namespace

void http_abort(const std::atomic<bool> *active)
{
    std::lock_guard lock(g_live_mutex);
    for (auto *r : g_live) {
        if (r->active == active && !r->closed) {
            WinHttpCloseHandle(r->hreq);
            r->closed = true;
        }
    }
}

static void fetch_impl(const HttpRequest &req, HttpResponse &out)
{
    Target t;
    if (!crack_url(req.url, t, out.error)) return;

    auto wua = to_wide(req.user_agent.empty()
                           ? std::string("elfeed2")
                           : req.user_agent);
    Handle session(open_session(wua));
    if (!session) {
        out.error = "WinHttpOpen: " + win_error(GetLastError());
        return;
    }

    DWORD timeout_ms = (DWORD)req.timeout_seconds * 1000;
    WinHttpSetTimeouts(session.h, timeout_ms, timeout_ms,
                       timeout_ms, timeout_ms);
    // The timeouts above are per operation; a server that keeps
    // sending would otherwise never time out. See HttpRequest.
    // GetTickCount, not GetTickCount64, keeps the exe loadable on XP;
    // the unsigned difference is wrap-safe.
    bool bounded = req.timeout_seconds > 0;
    DWORD start = GetTickCount();
    DWORD budget_ms = 10 * timeout_ms;

    // Automatic redirect following (default), bound the count.
    DWORD max_redirs = (DWORD)req.max_redirects;
    WinHttpSetOption(session.h, WINHTTP_OPTION_MAX_HTTP_AUTOMATIC_REDIRECTS,
                     &max_redirs, sizeof(max_redirs));
    allow_downgrade_redirects(session.h);

    Handle conn(WinHttpConnect(session.h, t.host.c_str(), t.port, 0));
    if (!conn) {
        out.error = "WinHttpConnect: " + win_error(GetLastError());
        return;
    }

    DWORD flags = t.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET h = WinHttpOpenRequest(conn.h, L"GET", t.path.c_str(),
                                     nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!h) {
        out.error = "WinHttpOpenRequest: " + win_error(GetLastError());
        return;
    }
    LiveGuard live(h, req.active);
    if (!live.ok()) {
        out.error = "cancelled";
        return;
    }
    HINTERNET hreq = live.get();
    set_autologon(hreq, req.allow_autologon);

    auto add_header = [&](const std::string &line) {
        auto wh = to_wide(line);
        WinHttpAddRequestHeaders(hreq, wh.c_str(), (DWORD)-1,
                                 WINHTTP_ADDREQ_FLAG_ADD);
    };
    if (!req.etag.empty())
        add_header("If-None-Match: " + req.etag);
    if (!req.last_modified.empty())
        add_header("If-Modified-Since: " + req.last_modified);
    // Enable WinHTTP's built-in decompression. Many feed servers
    // send gzipped content regardless of Accept-Encoding, and the
    // previous identity-only path fell over on those (pugixml
    // getting raw gzip bytes errored as "No document element
    // found"). WINHTTP_OPTION_DECOMPRESSION (Windows 8.1+) tells
    // WinHTTP to add Accept-Encoding: gzip, deflate for us and
    // decompress the response transparently before we read it.
    DWORD decomp =
        WINHTTP_DECOMPRESSION_FLAG_GZIP |
        WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
    // Before 8.1 this fails, and gzip sent unasked arrives raw.
    bool decompressing =
        WinHttpSetOption(hreq, WINHTTP_OPTION_DECOMPRESSION,
                         &decomp, sizeof(decomp));

    // WINHTTP_OPTION_URL is rebuilt from the cracked components, so it
    // never equals some spellings of the configured URL (no path,
    // default port, a fragment); report it only after a real redirect.
    // In synchronous mode the callback runs on this thread.
    bool redirected = false;
    WinHttpSetStatusCallback(hreq, on_redirect,
                             WINHTTP_CALLBACK_FLAG_REDIRECT, 0);

    if (!send_request(hreq, (DWORD_PTR)&redirected)) {
        DWORD err = GetLastError();
        out.error = live.ok() ? "WinHttp: " + win_error(err) : "cancelled";
        return;
    }
    if (!live.ok()) {
        out.error = "cancelled";
        return;
    }

    DWORD status = 0, status_size = sizeof(status);
    WinHttpQueryHeaders(hreq,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &status_size, WINHTTP_NO_HEADER_INDEX);
    std::string etag = query_header(hreq, L"ETag");
    std::string last_modified = query_header(hreq, L"Last-Modified");

    // WinHTTP removes Content-Length when it decompresses, so a
    // present one describes exactly the bytes we will read.
    std::string content_length = query_header(hreq, L"Content-Length");

    // Final URL after redirects
    std::string final_url;
    if (redirected) {
        DWORD size = 0;
        WinHttpQueryOption(hreq, WINHTTP_OPTION_URL, nullptr, &size);
        if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && size > 0) {
            std::wstring final(size / sizeof(wchar_t), L'\0');
            if (WinHttpQueryOption(hreq, WINHTTP_OPTION_URL, final.data(),
                                   &size)) {
                while (!final.empty() && final.back() == L'\0')
                    final.pop_back();
                final_url = from_wide(final);
            }
        }
    }

    // A failure here must not look like the end of the body: a
    // truncated 200 would be parsed, and its validators stored, so
    // the entries it lost wouldn't come back until the feed changed.
    // Status and validators are published only once the body is whole.
    std::string body;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hreq, &avail)) {
            DWORD err = GetLastError();
            out.error = live.ok()
                            ? "WinHttpQueryDataAvailable: " + win_error(err)
                            : "cancelled";
            return;
        }
        if (avail == 0) break;  // end of body
        if (avail > req.max_body_bytes - body.size()) {
            out.error = "response too large";
            return;
        }
        if (bounded && GetTickCount() - start > budget_ms) {
            out.error = "timed out";
            return;
        }
        size_t old = body.size();
        body.resize(old + avail);
        DWORD got = 0;
        if (!WinHttpReadData(hreq, body.data() + old, avail, &got)) {
            DWORD err = GetLastError();
            out.error = live.ok() ? "WinHttpReadData: " + win_error(err)
                                  : "cancelled";
            return;
        }
        body.resize(old + got);
    }
    // A peer closing early ends the body like a normal end of stream.
    // A 304 may carry the Content-Length of the representation it
    // stands for (RFC 9110 8.6) and, like 204 and 1xx, has no body.
    bool has_body = status >= 200 && status != 204 && status != 304;
    if (has_body && !content_length.empty() &&
        std::strtoull(content_length.c_str(), nullptr, 10) != body.size()) {
        out.error = "connection closed after " + std::to_string(body.size()) +
                    " of " + content_length + " bytes";
        return;
    }

    // Otherwise the parser reports "No document element found", which
    // points nowhere near the cause.
    if (!decompressing && body.size() >= 2 && (unsigned char)body[0] == 0x1f &&
        (unsigned char)body[1] == 0x8b) {
        out.error = "gzip response needs Windows 8.1 or later";
        return;
    }

    out.status = (int)status;
    out.body = std::move(body);
    out.etag = std::move(etag);
    out.last_modified = std::move(last_modified);
    out.final_url = std::move(final_url);
}

// Nothing above the HTTP layer catches exceptions, and these run on
// bare worker threads where an escaping one is std::terminate.
HttpResponse http_fetch(const HttpRequest &req)
{
    HttpResponse out;
    try {
        fetch_impl(req, out);
    } catch (const std::exception &e) {
        out = HttpResponse{};
        out.error = e.what();
    }
    return out;
}

// --- Streaming download -----------------------------------------------

static void download_impl(const HttpDownloadRequest &req,
                          HttpDownloadResult &out)
{
    Target t;
    if (!crack_url(req.url, t, out.error)) return;

    auto wua = to_wide(req.user_agent.empty() ? std::string("elfeed2")
                                              : req.user_agent);
    Handle session(open_session(wua));
    if (!session) {
        out.error = "WinHttpOpen: " + win_error(GetLastError());
        return;
    }
    if (req.timeout_seconds > 0) {
        DWORD ms = (DWORD)req.timeout_seconds * 1000;
        WinHttpSetTimeouts(session.h, ms, ms, ms, ms);
    } else {
        // Long-lived download: WinHTTP's 30 s receive default would
        // fail a merely slow server. Same limits as cpp-httplib's
        // defaults on POSIX, where the connect is capped at 30 s.
        WinHttpSetTimeouts(session.h, 0, 30000, 30000, 300000);
    }
    DWORD max_redirs = (DWORD)req.max_redirects;
    WinHttpSetOption(session.h, WINHTTP_OPTION_MAX_HTTP_AUTOMATIC_REDIRECTS,
                     &max_redirs, sizeof(max_redirs));
    allow_downgrade_redirects(session.h);

    Handle conn(WinHttpConnect(session.h, t.host.c_str(), t.port, 0));
    if (!conn) {
        out.error = "WinHttpConnect: " + win_error(GetLastError());
        return;
    }

    DWORD flags = t.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET h = WinHttpOpenRequest(conn.h, L"GET", t.path.c_str(),
                                     nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!h) {
        out.error = "WinHttpOpenRequest: " + win_error(GetLastError());
        return;
    }
    LiveGuard live(h, req.active);
    if (!live.ok()) {
        out.cancelled = true;
        return;
    }
    HINTERNET hreq = live.get();
    set_autologon(hreq, false);

    if (!send_request(hreq, 0)) {
        DWORD err = GetLastError();
        if (live.ok())
            out.error = "WinHttp: " + win_error(err);
        else
            out.cancelled = true;
        return;
    }
    if (!live.ok()) {
        out.cancelled = true;
        return;
    }

    DWORD status = 0, status_size = sizeof(status);
    WinHttpQueryHeaders(hreq,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &status_size, WINHTTP_NO_HEADER_INDEX);
    out.status = (int)status;

    // Parsed from the string: WINHTTP_QUERY_FLAG_NUMBER is a DWORD,
    // which wraps for enclosures of 4 GiB and up.
    uint64_t total = 0;
    {
        std::string cl = query_header(hreq, L"Content-Length");
        if (!cl.empty()) total = std::strtoull(cl.c_str(), nullptr, 10);
    }

    // In synchronous mode WinHttpQueryDataAvailable is the call that
    // waits on the network, so a reset or stall surfaces there. It
    // used to end the loop like end-of-body, and a truncated file was
    // reported as a finished download.
    std::vector<char> buf;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hreq, &avail)) {
            DWORD err = GetLastError();
            if (live.ok())
                out.error = "WinHttpQueryDataAvailable: " + win_error(err);
            else
                out.cancelled = true;
            return;
        }
        if (avail == 0) break;  // end of stream
        buf.resize(avail);
        DWORD got = 0;
        if (!WinHttpReadData(hreq, buf.data(), avail, &got)) {
            DWORD err = GetLastError();
            if (live.ok())
                out.error = "WinHttpReadData: " + win_error(err);
            else
                out.cancelled = true;
            return;
        }
        if (req.write && !req.write(buf.data(), got)) {
            out.cancelled = true;
            return;
        }
        out.bytes += got;
        if (req.progress && !req.progress(out.bytes, total)) {
            out.cancelled = true;
            return;
        }
    }
    // A close-delimited body can't be checked, but a short one with a
    // Content-Length can (no decompression on this path).
    if (total && out.bytes != total)
        out.error = "connection closed after " + std::to_string(out.bytes) +
                    " of " + std::to_string(total) + " bytes";
}

HttpDownloadResult http_download(const HttpDownloadRequest &req)
{
    HttpDownloadResult out;
    try {
        download_impl(req, out);
    } catch (const std::exception &e) {
        out.error = e.what();
    }
    // The status is known before the body is read, but a body cut
    // short must not look like a 200: the image cache keys off status
    // alone. POSIX never sets it in these cases.
    if (!out.error.empty() || out.cancelled) out.status = 0;
    return out;
}
