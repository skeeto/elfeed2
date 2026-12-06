// HTTP client for POSIX (macOS, Linux, BSD) using cpp-httplib + mbedTLS.
// On Windows, see http_win.cpp instead.

#include <httplib.h>

#include "http.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <exception>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <vector>

#ifdef CPPHTTPLIB_MBEDTLS_SUPPORT
#include <mbedtls/error.h>
#include <mbedtls/oid.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#ifndef MBEDTLS_SSL_KEEP_PEER_CERTIFICATE
#error "verify_peer needs the peer chain kept after the handshake"
#endif
#endif

// Common system CA bundle locations. First file that exists wins.
static const char *kCaPaths[] = {
    "/etc/ssl/cert.pem",                                      // macOS, *BSD
    "/etc/ssl/certs/ca-certificates.crt",                     // Debian, Ubuntu
    "/etc/pki/tls/certs/ca-bundle.crt",                       // Fedora, RHEL
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",      // newer RHEL
    "/opt/homebrew/etc/ca-certificates/cert.pem",             // Homebrew, arm64
    "/usr/local/etc/ca-certificates/cert.pem",                // Homebrew, x86_64
    nullptr,
};

struct CaState {
    std::string path;    // empty: let httplib find the system store
    std::string error;   // reported once through http_init
#ifdef CPPHTTPLIB_MBEDTLS_SUPPORT
    mbedtls_x509_crt chain;
    bool have_chain = false;
#endif
};

// Built on first use by whichever thread gets there first (fetch
// worker setup, the download thread, or a detached preview-image
// thread, which never calls http_init), and immutable afterwards, so
// workers read it without a lock. Deliberately leaked: detached image
// threads may still be verifying certificates during static
// destruction.
static const CaState &ca_state()
{
    static const CaState *state = [] {
        auto *s = new CaState;
#ifdef CPPHTTPLIB_MBEDTLS_SUPPORT
        // PSA initializes lazily on the first TLS 1.3 handshake
        // otherwise, which is exactly when 16 workers arrive at once.
        psa_crypto_init();
        mbedtls_x509_crt_init(&s->chain);
#endif
        for (const char **p = kCaPaths; *p; p++) {
            struct stat st;
            if (stat(*p, &st) == 0 && S_ISREG(st.st_mode)) {
                s->path = *p;
                break;
            }
        }
        if (s->path.empty()) {
            s->error = "no system CA bundle found";
            return s;
        }
#ifdef CPPHTTPLIB_MBEDTLS_SUPPORT
        // httplib's own loader rejects the whole bundle when any one
        // certificate fails to parse (an Ed25519 or RSA-PSS private
        // root added with update-ca-certificates is enough), failing
        // every HTTPS request. mbedTLS reports that case as a positive
        // count of skipped certificates; trust the rest.
        int ret = mbedtls_x509_crt_parse_file(&s->chain, s->path.c_str());
        if (ret < 0) {
            char buf[128];
            mbedtls_strerror(ret, buf, sizeof(buf));
            s->error = s->path + ": " + buf;
            s->path.clear();
        } else {
            s->have_chain = true;
            if (ret > 0)
                s->error = s->path + ": " + std::to_string(ret) +
                           " certificate(s) could not be parsed and are"
                           " not trusted";
        }
#endif
        return s;
    }();
    return *state;
}

std::string http_init()
{
    const CaState &ca = ca_state();
    static std::atomic<bool> reported{false};
    if (reported.exchange(true)) return {};
    return ca.error;
}

#ifdef CPPHTTPLIB_MBEDTLS_SUPPORT
// Chain and hostname verification against the bundle parsed once in
// ca_state. httplib's built-in verification on this backend reparses
// the bundle for every connection, and for IP-literal hosts it
// switches mbedTLS to VERIFY_NONE and then only matches the name in a
// certificate nobody validated, so any self-signed certificate naming
// the IP was accepted. mbedtls_x509_crt_verify matches IP literals
// against iPAddress SANs itself.
static httplib::SSLVerifierResponse
verify_peer(httplib::tls::session_t session, const std::string &host)
{
    using R = httplib::SSLVerifierResponse;
    auto *crt =
        static_cast<mbedtls_x509_crt *>(httplib::tls::get_peer_cert(session));
    if (!crt) return R::CertificateRejected;
    auto &chain = const_cast<mbedtls_x509_crt &>(ca_state().chain);
    uint32_t flags = 0;
    if (mbedtls_x509_crt_verify(crt, &chain, nullptr, host.c_str(), &flags,
                                nullptr, nullptr) != 0 || flags)
        return R::CertificateRejected;
    // The usage checks mbedTLS applies during a verifying handshake
    // (which this one is not): a leaf restricted to other purposes
    // must not authenticate a TLS server.
    if (mbedtls_x509_crt_check_extended_key_usage(
            crt, MBEDTLS_OID_SERVER_AUTH,
            MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH)) != 0)
        return R::CertificateRejected;
    if (mbedtls_x509_crt_check_key_usage(
            crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) != 0 &&
        mbedtls_x509_crt_check_key_usage(
            crt, MBEDTLS_X509_KU_KEY_ENCIPHERMENT) != 0 &&
        mbedtls_x509_crt_check_key_usage(
            crt, MBEDTLS_X509_KU_KEY_AGREEMENT) != 0)
        return R::CertificateRejected;
    return R::CertificateAccepted;
}
#endif

static char ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
}

struct UrlParts {
    std::string origin;  // lower-case scheme://host[:port], for httplib
    std::string host;    // without IPv6 brackets, for verification
    std::string path;    // path?query, never empty, no fragment
};

// Split and validate an http(s) URL. httplib's Client constructor
// throws on other lower-case schemes, treats mixed-case ones as a host
// name, and leaves its implementation null (so the next call
// segfaults) for a bad port, which includes any user:pass@ userinfo.
// Everything it would mishandle is rejected here instead, on every
// redirect hop. Userinfo is rejected outright: it never worked, and
// "user:123@host" would otherwise silently connect to host "user".
static bool split_url(const std::string &url, UrlParts &u)
{
    size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return false;
    std::string scheme;
    for (size_t i = 0; i < scheme_end; i++)
        scheme += ascii_lower(url[i]);
    if (scheme != "http" && scheme != "https") return false;

    size_t auth_start = scheme_end + 3;
    size_t auth_end = url.find_first_of("/?#", auth_start);
    if (auth_end == std::string::npos) auth_end = url.size();
    std::string auth = url.substr(auth_start, auth_end - auth_start);
    for (unsigned char c : auth)
        if (c <= 0x20 || c == 0x7f || c == '@') return false;

    std::string hostpart, port;
    size_t rest;
    if (!auth.empty() && auth[0] == '[') {
        size_t close = auth.find(']');
        if (close == std::string::npos) return false;
        u.host = auth.substr(1, close - 1);
        hostpart = auth.substr(0, close + 1);
        rest = close + 1;
    } else {
        rest = auth.find(':');
        if (rest == std::string::npos) rest = auth.size();
        u.host = auth.substr(0, rest);
        hostpart = u.host;
    }
    if (u.host.empty()) return false;
    if (rest < auth.size()) {
        if (auth[rest] != ':') return false;
        port = auth.substr(rest + 1);
        if (port.size() > 5) return false;
        for (char c : port)
            if (c < '0' || c > '9') return false;
        // An empty port means the default, as in browsers.
        if (!port.empty()) {
            long n = std::stol(port);
            if (n < 1 || n > 65535) return false;
        }
    }
    u.origin = scheme + "://" + hostpart;
    if (!port.empty()) u.origin += ":" + port;

    // The fragment is client-side only and must not reach the request
    // line. A query directly after the host still needs a "/" path, or
    // httplib drops it along with the host.
    u.path = url.substr(auth_end);
    size_t hash = u.path.find('#');
    if (hash != std::string::npos) u.path.erase(hash);
    if (u.path.empty() || u.path[0] != '/') u.path.insert(0, "/");
    return true;
}

// Resolve a Location header (possibly relative) against a base URL.
// Handles the cases that show up in real-world 3xx Location values;
// full RFC 3986 normalization is overkill for feed fetching.
//
//   absolute:         "https://host/new"    -> use as-is
//   scheme-relative:  "//host/new"          -> prepend base scheme
//   origin-relative:  "/new/path"           -> base origin + loc
//   query-relative:   "?q=1"                -> base path + loc
//   fragment-only:    "#x"                  -> base
//   path-relative:    "new/file"            -> base directory + loc
//
// Absolute URLs come back with a lower-case scheme, since schemes are
// case-insensitive and the result is compared against configured URLs
// and stored as the canonical URL. split_url strips fragments later.
static std::string resolve_url(const std::string &base,
                               const std::string &loc)
{
    if (loc.empty()) return base;

    // Absolute URL, any scheme. Non-http(s) ones fail in split_url
    // rather than being glued onto the base path as a relative name.
    size_t colon = loc.find("://");
    if (colon != std::string::npos && colon > 0 &&
        loc.find_first_of("/?#") > colon) {
        bool is_scheme = true;
        for (size_t i = 0; i < colon; i++) {
            char c = loc[i];
            bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
            bool other = (c >= '0' && c <= '9') || c == '+' || c == '-' ||
                         c == '.';
            if (!alpha && (i == 0 || !other)) { is_scheme = false; break; }
        }
        if (is_scheme) {
            std::string out = loc;
            for (size_t i = 0; i < colon; i++) out[i] = ascii_lower(out[i]);
            return out;
        }
    }

    size_t scheme_end = base.find("://");
    if (scheme_end == std::string::npos) return loc;

    // Scheme-relative.
    if (loc.size() >= 2 && loc[0] == '/' && loc[1] == '/')
        return base.substr(0, scheme_end + 1) + loc;

    size_t host_start = scheme_end + 3;
    size_t path_start = base.find_first_of("/?#", host_start);
    std::string origin = (path_start == std::string::npos)
                             ? base
                             : base.substr(0, path_start);

    // Origin-relative.
    if (loc[0] == '/') return origin + loc;

    std::string base_path = (path_start == std::string::npos)
                                ? std::string("/")
                                : base.substr(path_start);
    if (loc[0] == '#') {
        size_t hash = base.find('#');
        return hash == std::string::npos ? base : base.substr(0, hash);
    }
    // Trim off ?query / #fragment before finding the last slash.
    size_t q = base_path.find_first_of("?#");
    if (q != std::string::npos) base_path.erase(q);
    if (base_path.empty() || base_path[0] != '/') base_path.insert(0, "/");
    if (loc[0] == '?') return origin + base_path + loc;

    // Path-relative: keep the base's directory, drop its filename.
    size_t slash = base_path.rfind('/');
    std::string dir = base_path.substr(0, slash + 1);
    return origin + dir + loc;
}

#ifdef SO_NOSIGPIPE
// cpp-httplib sends with flags 0 (its mbedTLS send callback ignores
// CPPHTTPLIB_SEND_FLAGS), and after a failed request it sends a TLS
// close_notify. If the peer has already reset the connection that
// send raises SIGPIPE, whose default action kills the whole app. On
// macOS and the BSDs the socket itself can opt out.
static void no_sigpipe(socket_t sock)
{
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
}
struct SigpipeBlock {};
#else
static void no_sigpipe(socket_t) {}
// Linux has no per-socket option, and ignoring SIGPIPE process-wide
// would leak into yt-dlp / curl children. Block it for this thread
// for the duration of the request instead: a SIGPIPE raised by send()
// is then left pending on the thread (the send fails with EPIPE), and
// is consumed here before the old mask comes back.
class SigpipeBlock {
    sigset_t old_;
    bool was_pending_ = false;
public:
    SigpipeBlock()
    {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &set, &old_);
        sigset_t pending;
        sigpending(&pending);
        was_pending_ = sigismember(&pending, SIGPIPE);
    }
    ~SigpipeBlock()
    {
        if (!was_pending_) {
            sigset_t pending;
            sigpending(&pending);
            if (sigismember(&pending, SIGPIPE)) {
                sigset_t set;
                sigemptyset(&set);
                sigaddset(&set, SIGPIPE);
                struct timespec zero = {0, 0};
                while (sigtimedwait(&set, nullptr, &zero) == -1 &&
                       errno == EINTR) {}
            }
        }
        pthread_sigmask(SIG_SETMASK, &old_, nullptr);
    }
    SigpipeBlock(const SigpipeBlock &) = delete;
    SigpipeBlock &operator=(const SigpipeBlock &) = delete;
};
#endif

// Settings shared by feed fetches and downloads.
static void configure_client(httplib::Client &cli, const UrlParts &u)
{
    cli.set_follow_location(false);  // we handle redirects
    cli.set_compress(false);
    cli.set_keep_alive(false);
    cli.set_socket_options(no_sigpipe);

    const CaState &ca = ca_state();
#ifdef CPPHTTPLIB_MBEDTLS_SUPPORT
    if (ca.have_chain) {
        // Verification is done by verify_peer, so httplib's own pass
        // (bundle reparse per connection, VERIFY_NONE for IPs) is off.
        cli.enable_server_certificate_verification(false);
        std::string host = u.host;
        cli.set_session_verifier([host](httplib::tls::session_t s) {
            return verify_peer(s, host);
        });
        return;
    }
#else
    (void)u;
#endif
    // TLS: verify server cert against the system CA bundle, or with no
    // bundle found, httplib's own idea of the system store.
    if (!ca.path.empty())
        cli.set_ca_cert_path(ca.path.c_str());
    cli.enable_server_certificate_verification(true);
}

// In-flight clients, so http_abort can interrupt a worker blocked in a
// read instead of waiting out its timeout (quitting mid-fetch otherwise
// leaves a windowless process holding the instance lock).
namespace {
struct LiveClient {
    httplib::Client *cli;
    const std::atomic<bool> *active;
};
std::mutex g_live_mutex;
std::vector<LiveClient> g_live;

class LiveGuard {
    httplib::Client *cli_;
    bool registered_ = false;
public:
    // False from ok() means the owner was already stopped: don't start.
    LiveGuard(httplib::Client &cli, const std::atomic<bool> *active)
        : cli_(&cli)
    {
        if (!active) return;
        std::lock_guard lock(g_live_mutex);
        if (!active->load()) return;
        g_live.push_back({cli_, active});
        registered_ = true;
    }
    bool ok(const std::atomic<bool> *active) const
    {
        return !active || (registered_ && active->load());
    }
    ~LiveGuard()
    {
        if (!registered_) return;
        std::lock_guard lock(g_live_mutex);
        for (size_t i = 0; i < g_live.size(); i++) {
            if (g_live[i].cli == cli_) {
                g_live.erase(g_live.begin() + (ptrdiff_t)i);
                break;
            }
        }
    }
    LiveGuard(const LiveGuard &) = delete;
    LiveGuard &operator=(const LiveGuard &) = delete;
};
} // namespace

void http_abort(const std::atomic<bool> *active)
{
    std::lock_guard lock(g_live_mutex);
    for (auto &l : g_live)
        if (l.active == active) l.cli->stop();
}

// 304 answers our validators and must end the loop even if a server
// echoes a Location; 300 and 305 aren't redirects to follow either.
static bool is_redirect_status(int status)
{
    return status == 301 || status == 302 || status == 303 ||
           status == 307 || status == 308;
}

static void fetch_impl(const HttpRequest &req, HttpResponse &out)
{
    using clock = std::chrono::steady_clock;
    // timeout_seconds bounds each network wait; a server that sends a
    // byte just often enough would otherwise hold the worker forever.
    // A non-positive fetch-timeout from the config keeps its old
    // meaning (whatever httplib makes of it) and gets no deadline.
    bool bounded = req.timeout_seconds > 0;
    auto deadline = clock::now() +
                    std::chrono::seconds(10 * (int64_t)req.timeout_seconds);

    // We drive redirects manually rather than relying on
    // set_follow_location(true) so we can (a) honor req.max_redirects
    // and (b) expose the final URL (cpp-httplib's Result doesn't
    // surface it). Conditional headers and User-Agent are re-sent on
    // every hop — servers past a redirect see the same preconditions,
    // which is how WinHTTP and browsers behave too.
    std::string current_url = req.url;

    for (int hop = 0; hop <= req.max_redirects; hop++) {
        UrlParts u;
        if (!split_url(current_url, u)) {
            out.error = "invalid URL";
            return;
        }

        httplib::Client cli(u.origin);
        if (!cli.is_valid()) {
            out.error = "invalid URL";
            return;
        }
        time_t secs = req.timeout_seconds;
        if (bounded) {
            auto left = std::chrono::duration_cast<std::chrono::seconds>(
                            deadline - clock::now()).count();
            if (left <= 0) {
                out.error = "timed out";
                return;
            }
            secs = std::min<time_t>(secs, (time_t)left);
        }
        cli.set_connection_timeout(secs, 0);
        cli.set_read_timeout(secs, 0);
        cli.set_write_timeout(secs, 0);
        configure_client(cli, u);
        // The body goes through a receiver (below) so the response size
        // can be capped here. That also skips httplib's up-front
        // reserve(Content-Length), which threw bad_alloc on a bogus
        // huge length. With a receiver httplib no longer asks for
        // compression itself, so ask explicitly: some feed servers
        // (Cloudflare, various nginx configs) gzip regardless, and
        // decompression still happens before the receiver sees bytes.
        cli.set_decompress(true);

        httplib::Headers headers;
#ifdef CPPHTTPLIB_ZLIB_SUPPORT
        headers.emplace("Accept-Encoding", "gzip, deflate");
#endif
        if (!req.user_agent.empty())
            headers.emplace("User-Agent", req.user_agent);
        if (!req.etag.empty())
            headers.emplace("If-None-Match", req.etag);
        if (!req.last_modified.empty())
            headers.emplace("If-Modified-Since", req.last_modified);

        LiveGuard live(cli, req.active);
        if (!live.ok(req.active)) {
            out.error = "cancelled";
            return;
        }
        std::string body;
        bool too_large = false, too_slow = false;
        auto receive = [&](const char *data, size_t n) {
            if (n > req.max_body_bytes - body.size()) {
                too_large = true;
                return false;
            }
            if (bounded && clock::now() > deadline) {
                too_slow = true;
                return false;
            }
            if (req.active && !req.active->load()) return false;
            body.append(data, n);
            return true;
        };
        auto res = cli.Get(u.path, headers, receive);
        if (!res) {
            if (too_large)
                out.error = "response too large";
            else if (too_slow)
                out.error = "timed out";
            else if (!live.ok(req.active))
                out.error = "cancelled";
            else
                out.error = httplib::to_string(res.error());
            return;
        }

        // Redirect with a Location header → follow manually.
        if (is_redirect_status(res->status)) {
            auto loc = res->headers.find("Location");
            if (loc != res->headers.end() && !loc->second.empty()) {
                current_url = resolve_url(current_url, loc->second);
                continue;
            }
        }

        // Anything else, including a Location-less redirect: final.
        out.status = res->status;
        out.body = std::move(body);
        auto etag_it = res->headers.find("ETag");
        if (etag_it != res->headers.end()) out.etag = etag_it->second;
        auto lm_it = res->headers.find("Last-Modified");
        if (lm_it != res->headers.end()) out.last_modified = lm_it->second;
        if (current_url != req.url) out.final_url = current_url;
        return;
    }

    out.error = "too many redirects";
}

// Nothing above the HTTP layer catches exceptions, and these run on
// bare worker threads where an escaping one is std::terminate.
HttpResponse http_fetch(const HttpRequest &req)
{
    [[maybe_unused]] SigpipeBlock sigpipe;
    HttpResponse out;
    try {
        fetch_impl(req, out);
    } catch (const std::exception &e) {
        out = HttpResponse{};
        out.error = e.what();
    } catch (...) {
        out = HttpResponse{};
        out.error = "unexpected exception";
    }
    return out;
}

// --- Streaming download -----------------------------------------------

static void download_impl(const HttpDownloadRequest &req,
                          HttpDownloadResult &out)
{
    // Manual redirect loop, same rationale as http_fetch: honor
    // req.max_redirects and avoid spraying partial bytes into the
    // write callback on a 3xx response.
    std::string current_url = req.url;

    for (int hop = 0; hop <= req.max_redirects; hop++) {
        UrlParts u;
        if (!split_url(current_url, u)) {
            out.error = "invalid URL";
            return;
        }

        httplib::Client cli(u.origin);
        if (!cli.is_valid()) {
            out.error = "invalid URL";
            return;
        }
        if (req.timeout_seconds > 0) {
            cli.set_connection_timeout(req.timeout_seconds, 0);
            cli.set_read_timeout(req.timeout_seconds, 0);
            cli.set_write_timeout(req.timeout_seconds, 0);
        } else {
            // Long-lived download. Only cap the initial connect.
            cli.set_connection_timeout(30, 0);
        }
        configure_client(cli, u);
        cli.set_decompress(false);

        httplib::Headers headers;
        if (!req.user_agent.empty())
            headers.emplace("User-Agent", req.user_agent);

        uint64_t total = 0;
        bool is_redirect = false;
        std::string redirect_to;

        auto on_response = [&](const httplib::Response &resp) -> bool {
            if (is_redirect_status(resp.status)) {
                auto it = resp.headers.find("Location");
                if (it != resp.headers.end() && !it->second.empty()) {
                    redirect_to = it->second;
                    is_redirect = true;
                    // Abort the body read — we'll re-issue against
                    // the new URL at the top of the loop.
                    return false;
                }
                // 3xx with no Location: treat as final response.
                return true;
            }
            auto it = resp.headers.find("Content-Length");
            if (it != resp.headers.end()) {
                try { total = std::stoull(it->second); }
                catch (...) { total = 0; }
            }
            return true;
        };

        auto on_chunk = [&](const char *data, size_t n) -> bool {
            if (req.active && !req.active->load()) {
                out.cancelled = true;
                return false;
            }
            if (req.write && !req.write(data, n)) {
                out.cancelled = true;
                return false;
            }
            out.bytes += n;
            if (req.progress && !req.progress(out.bytes, total)) {
                out.cancelled = true;
                return false;
            }
            return true;
        };

        LiveGuard live(cli, req.active);
        if (!live.ok(req.active)) {
            out.cancelled = true;
            return;
        }
        auto res = cli.Get(u.path, headers, on_response, on_chunk);

        if (is_redirect) {
            // Intentional abort from on_response — `res` will carry
            // a cancel error; ignore it and follow the Location.
            current_url = resolve_url(current_url, redirect_to);
            continue;
        }

        if (!res) {
            if (!live.ok(req.active))
                out.cancelled = true;
            else if (!out.cancelled)
                out.error = httplib::to_string(res.error());
            return;
        }
        out.status = res->status;
        return;
    }

    out.error = "too many redirects";
}

HttpDownloadResult http_download(const HttpDownloadRequest &req)
{
    [[maybe_unused]] SigpipeBlock sigpipe;
    HttpDownloadResult out;
    try {
        download_impl(req, out);
    } catch (const std::exception &e) {
        out.status = 0;
        out.error = e.what();
    } catch (...) {
        out.status = 0;
        out.error = "unexpected exception";
    }
    return out;
}
