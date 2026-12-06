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
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <vector>

#ifdef CPPHTTPLIB_ZLIB_SUPPORT
#include <zlib.h>
#endif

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
    mutable std::atomic<bool> reported{false};
#ifdef CPPHTTPLIB_MBEDTLS_SUPPORT
    mbedtls_x509_crt chain;
    bool have_chain = false;
    CaState() { mbedtls_x509_crt_init(&chain); }
    ~CaState() { mbedtls_x509_crt_free(&chain); }
#endif
};

static bool is_regular_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static std::shared_ptr<const CaState>
build_ca_state(const std::string &ca_file)
{
    auto s = std::make_shared<CaState>();
    if (!ca_file.empty()) {
        // A missing ca-file falls back to the system bundle rather
        // than failing every request: that is the trust the user had
        // before adding the line, and the log says why.
        if (is_regular_file(ca_file.c_str()))
            s->path = ca_file;
        else
            s->error = "ca-file " + ca_file +
                       ": not a readable file; using the system bundle";
    }
    for (const char **p = kCaPaths; s->path.empty() && *p; p++)
        if (is_regular_file(*p)) s->path = *p;
    if (s->path.empty()) {
        if (s->error.empty()) s->error = "no system CA bundle found";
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
}

// The current CA state is built on first use by whichever thread gets
// there first (fetch worker setup, the download thread, or a detached
// preview-image thread, which never calls http_init), and dropped on
// every config load so the next request re-reads the bundle: a reload
// must pick up a ca-file that has since appeared or gained a root, not
// only a changed path. A state is immutable once built; each client
// holds a reference to the one it was configured with, so a reload
// mid-fetch neither frees a chain a handshake is reading nor mixes
// stores within one connection. The holder is deliberately leaked:
// detached image threads may still reach for it during static
// destruction.
struct CaHolder {
    std::mutex mutex;
    std::string ca_file;  // from config, applied on next use
    std::shared_ptr<const CaState> state;  // null: build on next use
};

static CaHolder &ca_holder()
{
    static CaHolder *holder = [] {
#ifdef CPPHTTPLIB_MBEDTLS_SUPPORT
        // PSA initializes lazily on the first TLS 1.3 handshake
        // otherwise, which is exactly when 16 workers arrive at once.
        psa_crypto_init();
#endif
        return new CaHolder;
    }();
    return *holder;
}

static std::shared_ptr<const CaState> ca_state()
{
    CaHolder &h = ca_holder();
    std::lock_guard lock(h.mutex);
    // Parsing the bundle under the lock makes concurrent first users
    // wait for one parse instead of each doing its own.
    if (!h.state)
        h.state = build_ca_state(h.ca_file);
    return h.state;
}

void http_set_ca_file(const std::string &path)
{
    CaHolder &h = ca_holder();
    std::lock_guard lock(h.mutex);
    h.ca_file = path;
    h.state.reset();
}

std::string http_init()
{
    auto ca = ca_state();
    if (ca->reported.exchange(true)) return {};
    return ca->error;
}

#ifdef CPPHTTPLIB_MBEDTLS_SUPPORT
// Chain and hostname verification against the bundle parsed once in
// build_ca_state. httplib's built-in verification on this backend
// reparses the bundle for every connection, and for IP-literal hosts
// it switches mbedTLS to VERIFY_NONE and then only matches the name in a
// certificate nobody validated, so any self-signed certificate naming
// the IP was accepted. mbedtls_x509_crt_verify matches IP literals
// against iPAddress SANs itself.
static httplib::SSLVerifierResponse
verify_peer(httplib::tls::session_t session, const std::string &host,
            const CaState &ca)
{
    using R = httplib::SSLVerifierResponse;
    auto *crt =
        static_cast<mbedtls_x509_crt *>(httplib::tls::get_peer_cert(session));
    if (!crt) return R::CertificateRejected;
    auto &chain = const_cast<mbedtls_x509_crt &>(ca.chain);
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

// Percent-encode only what can't appear raw in a request line:
// controls, space, non-ASCII, and the printables browsers also escape
// in paths. Reserved characters and existing escapes pass through, so
// the server sees the URL as configured, as WinHTTP sends it.
// httplib's own encode_path (switched off in configure_client) also
// escaped ; , + and ', which breaks path parameters and URLs signed
// over their exact text. httplib still re-encodes the query itself,
// with no switch to turn that off.
static std::string escape_target(const std::string &s)
{
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c <= 0x20 || c >= 0x7f || c == '"' || c == '<' || c == '>' ||
            c == '`' || c == '{' || c == '}') {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        } else {
            out += char(c);
        }
    }
    return out;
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
    u.path = escape_target(u.path);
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

// split_url already escaped the path. A template so the requires
// check can fail quietly on an older distro httplib without the knob,
// where encode_path then leaves those escapes alone anyway.
template <class Client>
static void disable_path_encode(Client &cli)
{
    if constexpr (requires { cli.set_path_encode(false); })
        cli.set_path_encode(false);
}

// The receiver checks the deadline only once body bytes arrive, so a
// server trickling the status line and headers would get past it.
// Older distro httplib lacks the knob and keeps only that check.
template <class Client>
static void set_deadline(Client &cli, time_t msec)
{
    if constexpr (requires { cli.set_max_timeout(msec); })
        cli.set_max_timeout(msec);
}

// Settings shared by feed fetches and downloads.
static void configure_client(httplib::Client &cli, const UrlParts &u)
{
    cli.set_follow_location(false);  // we handle redirects
    disable_path_encode(cli);
    cli.set_compress(false);
    cli.set_keep_alive(false);
    cli.set_socket_options(no_sigpipe);

    std::shared_ptr<const CaState> ca = ca_state();
#ifdef CPPHTTPLIB_MBEDTLS_SUPPORT
    if (ca->have_chain) {
        // Verification is done by verify_peer, so httplib's own pass
        // (bundle reparse per connection, VERIFY_NONE for IPs) is off.
        cli.enable_server_certificate_verification(false);
        std::string host = u.host;
        cli.set_session_verifier([host, ca](httplib::tls::session_t s) {
            return verify_peer(s, host, *ca);
        });
        return;
    }
#else
    (void)u;
#endif
    // TLS: verify server cert against the system CA bundle, or with no
    // bundle found, httplib's own idea of the system store.
    if (!ca->path.empty())
        cli.set_ca_cert_path(ca->path.c_str());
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

// httplib percent-decodes every response header value but Location,
// so a validator can come back with a raw CR or LF in it. Sent back,
// that makes httplib refuse to write the request at all, and the feed
// would fail on every fetch from then on. Drop such a value instead,
// both on receipt and for one already stored.
static bool valid_header_value(const std::string &v)
{
    for (unsigned char c : v)
        if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
    return true;
}

// Content-Encoding handling for http_fetch. httplib's own decoder
// fails the whole response with "Failed to read connection" for any
// coding but exact lower-case "gzip" and "deflate", including the
// harmless "identity", "GZIP", "x-gzip", or a bogus "UTF-8" that
// browsers shrug off. Decode the zlib codings here and hand anything
// else to the parser untouched.
[[maybe_unused]] static bool wants_inflate(const std::string &header)
{
    int codings = 0;
    bool zlib = false;
    size_t i = 0;
    while (i <= header.size()) {
        size_t end = header.find(',', i);
        if (end == std::string::npos) end = header.size();
        std::string t;
        for (size_t j = i; j < end; j++)
            if (header[j] != ' ' && header[j] != '\t')
                t += ascii_lower(header[j]);
        if (!t.empty() && t != "identity") {
            codings++;
            zlib = t == "gzip" || t == "x-gzip" || t == "deflate";
        }
        i = end + 1;
    }
    // Stacked codings are vanishingly rare; leave them raw.
    return codings == 1 && zlib;
}

#ifdef CPPHTTPLIB_ZLIB_SUPPORT
// Same zlib setup as httplib's gzip_decompressor: gzip or zlib-wrapped
// deflate, autodetected, and anything after the end of the stream is
// ignored.
class Inflater {
    z_stream z_{};
    bool ok_ = false;
    bool done_ = false;
public:
    Inflater() { ok_ = inflateInit2(&z_, 32 + 15) == Z_OK; }
    ~Inflater() { if (ok_) inflateEnd(&z_); }
    Inflater(const Inflater &) = delete;
    Inflater &operator=(const Inflater &) = delete;

    template <class Sink>
    bool feed(const char *data, size_t n, Sink &&sink)
    {
        if (!ok_) return false;
        char buf[16384];
        while (n > 0 && !done_) {
            uInt chunk = (uInt)std::min<size_t>(n, 1u << 30);
            z_.next_in = (Bytef *)data;
            z_.avail_in = chunk;
            do {
                z_.next_out = (Bytef *)buf;
                z_.avail_out = sizeof(buf);
                int r = inflate(&z_, Z_NO_FLUSH);
                if (r != Z_OK && r != Z_STREAM_END && r != Z_BUF_ERROR)
                    return false;
                size_t got = sizeof(buf) - z_.avail_out;
                if (got && !sink(buf, got)) return false;
                if (r == Z_STREAM_END) { done_ = true; break; }
                if (r == Z_BUF_ERROR) break;
            } while (z_.avail_in > 0 || z_.avail_out == 0);
            data += chunk;
            n -= chunk;
        }
        return true;
    }
};
#endif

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
        int64_t left_ms = 0;
        if (bounded) {
            left_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - clock::now()).count();
            if (left_ms < 1000) {
                out.error = "timed out";
                return;
            }
            secs = std::min<time_t>(secs, (time_t)(left_ms / 1000));
        }
        cli.set_connection_timeout(secs, 0);
        cli.set_read_timeout(secs, 0);
        cli.set_write_timeout(secs, 0);
        if (bounded) set_deadline(cli, (time_t)left_ms);
        configure_client(cli, u);
        // The body goes through a receiver (below) so the response size
        // can be capped here, after decoding. That also skips httplib's
        // up-front reserve(Content-Length), which threw bad_alloc on a
        // bogus huge length. Decoding is ours (see wants_inflate), and
        // with a receiver httplib wouldn't ask for compression anyway,
        // so ask explicitly. Older distro httplib never asks at all.
        cli.set_decompress(false);

        httplib::Headers headers;
#ifdef CPPHTTPLIB_ZLIB_SUPPORT
        headers.emplace("Accept-Encoding", "gzip, deflate");
#endif
        if (!req.user_agent.empty())
            headers.emplace("User-Agent", req.user_agent);
        if (!req.etag.empty() && valid_header_value(req.etag))
            headers.emplace("If-None-Match", req.etag);
        if (!req.last_modified.empty() && valid_header_value(req.last_modified))
            headers.emplace("If-Modified-Since", req.last_modified);

        LiveGuard live(cli, req.active);
        if (!live.ok(req.active)) {
            out.error = "cancelled";
            return;
        }
        std::string body;
        bool too_large = false, too_slow = false, bad_coding = false;
        auto append = [&](const char *data, size_t n) {
            if (n > req.max_body_bytes - body.size()) {
                too_large = true;
                return false;
            }
            body.append(data, n);
            return true;
        };
#ifdef CPPHTTPLIB_ZLIB_SUPPORT
        std::unique_ptr<Inflater> inflater;
#endif
        auto on_response = [&](const httplib::Response &resp) {
#ifdef CPPHTTPLIB_ZLIB_SUPPORT
            // A redirect's body is thrown away, so don't let a broken
            // one fail the hop.
            if (!is_redirect_status(resp.status) &&
                wants_inflate(resp.get_header_value("Content-Encoding")))
                inflater = std::make_unique<Inflater>();
#else
            (void)resp;
#endif
            return true;
        };
        auto receive = [&](const char *data, size_t n) {
            if (bounded && clock::now() > deadline) {
                too_slow = true;
                return false;
            }
            if (req.active && !req.active->load()) return false;
#ifdef CPPHTTPLIB_ZLIB_SUPPORT
            if (inflater) {
                if (inflater->feed(data, n, append)) return true;
                bad_coding = !too_large;
                return false;
            }
#endif
            return append(data, n);
        };
        auto res = cli.Get(u.path, headers, on_response, receive);
        if (!res) {
            if (too_large)
                out.error = "response too large";
            else if (too_slow || (bounded && clock::now() >= deadline))
                out.error = "timed out";
            else if (bad_coding)
                out.error = "corrupt compressed response";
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
        // A percent escape in a validator is still lost (httplib keeps
        // no raw value), which only costs full refetches of that feed.
        auto etag_it = res->headers.find("ETag");
        if (etag_it != res->headers.end() &&
            valid_header_value(etag_it->second))
            out.etag = etag_it->second;
        auto lm_it = res->headers.find("Last-Modified");
        if (lm_it != res->headers.end() && valid_header_value(lm_it->second))
            out.last_modified = lm_it->second;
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
