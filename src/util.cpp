#include "util.hpp"

#include <wx/app.h>
#include <wx/dataview.h>
#include <wx/datetime.h>
#include <wx/filename.h>
#include <wx/menu.h>
#include <wx/stdpaths.h>
#include <wx/utils.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#ifdef __WXMAC__
#include <objc/message.h>
#include <objc/runtime.h>
#endif
#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif
#ifdef __WXGTK__
#include <wx/dynlib.h>
#endif

// Upper bound for any epoch we store or format: 9999-12-31T23:59:59Z
// plus one second. wxDateTime and strftime are unreliable past it, and
// no feed date is legitimately later.
static constexpr double max_epoch = 253402300800.0;

bool epoch_in_range(double epoch)
{
    return epoch > 0 && epoch < max_epoch;
}

// Thin wrapper around wxStandardPaths::Get() for macOS / Windows
// callers. Not used on Linux/BSD — see user_data_dir() and
// user_config_dir() for why (wxStandardPaths on wxGTK 3.2 ignores
// FileLayout_XDG for GetUserDataDir, so we build the path by hand).
#if !(defined(__WXGTK__) || defined(__linux__) || defined(__FreeBSD__))
static wxStandardPaths &std_paths()
{
    auto &sp = wxStandardPaths::Get();
    sp.SetFileLayout(wxStandardPaths::FileLayout_XDG);
    return sp;
}
#endif

void reveal_in_file_manager(const std::string &path)
{
    if (path.empty()) return;
    wxString p = wxString::FromUTF8(path);

#if defined(__WXMAC__)
    // `open -R` reveals (selects) the file in its Finder window. wx
    // splits this string Unix-style, so quote and backslash-escape.
    wxString q = "\"";
    for (size_t i = 0; i < p.size(); i++) {
        if (p[i] == '"' || p[i] == '\\') q += '\\';
        q += p[i];
    }
    q += "\"";
    wxExecute("/usr/bin/open -R " + q, wxEXEC_ASYNC);
#elif defined(__WXMSW__)
    // `explorer.exe /select,<path>` — comma separator, no space. wx
    // hands this string to CreateProcess verbatim, so backslashes are
    // literal and must not be doubled, and Explorer wants them rather
    // than the '/' our own path joins produce. '"' can't occur in a
    // Windows file name, so plain quotes are enough. Explorer is named
    // by full path because CreateProcess looks for a bare name in the
    // exe's own directory and the current directory first. It lives in
    // the Windows directory, not System32; the System form of the call
    // ignores a per-user Windows directory on terminal servers.
    p.Replace("/", "\\");
    wchar_t windir[MAX_PATH];
    UINT n = GetSystemWindowsDirectoryW(windir, MAX_PATH);
    wxString explorer = n > 0 && n < MAX_PATH
                            ? wxString(windir, n) + L"\\explorer.exe"
                            : wxString(L"explorer.exe");
    wxExecute("\"" + explorer + "\" /select,\"" + p + "\"", wxEXEC_ASYNC);
#else
    // Linux: no portable reveal verb; open the containing directory
    // through the system's default handler (xdg-open / kde-open). A
    // directory is opened itself: wxFileName would treat its last
    // component as a file name and open the parent.
    wxString dir = p;
    if (!wxFileName::DirExists(p)) {
        dir = wxFileName(p).GetPath();
        if (dir.empty()) dir = p;
    }
    wxLaunchDefaultApplication(dir);
#endif
}

// Quote one argument for CreateProcess by the rules the CRT and
// CommandLineToArgvW use to split it again. Works on UTF-8 bytes,
// since no continuation byte can be a quote or backslash; callers
// convert the joined line with FromUTF8. Compiled everywhere so it
// stays testable off Windows.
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

std::string elfeed_user_agent()
{
    // "Elfeed2/<ver> (+https://github.com/skeeto/elfeed2; feed reader)"
    // — the "+URL" convention identifies the source to webmasters,
    // and the "feed reader" token makes intent obvious at a glance
    // so servers (and log-reading humans) can treat us accordingly.
    return std::string("Elfeed2/") + ELFEED_VERSION +
           " (+https://github.com/skeeto/elfeed2; feed reader)";
}

// Read an environment variable as UTF-8. Windows goes through
// wxGetEnv (wide _wgetenv). Elsewhere wxGetEnv decodes with
// wxConvLibc, and wxGTK leaves LC_CTYPE at "C", so a non-ASCII
// XDG_*_HOME came back empty and was silently ignored; take the bytes
// as they are instead.
static wxString env_var(const char *name)
{
#ifdef __WXMSW__
    wxString v;
    if (!wxGetEnv(name, &v)) v.clear();
    return v;
#else
    const char *v = std::getenv(name);
    return v ? wxString::FromUTF8(v) : wxString();
#endif
}

std::string user_data_dir()
{
    wxString app = (wxTheApp && !wxTheApp->GetAppName().empty())
        ? wxTheApp->GetAppName()
        : wxString("elfeed2");

    // An explicit $XDG_DATA_HOME wins on every OS, like the first
    // rung of user_config_dir. Only the explicit variable, though:
    // the ~/.local/share fallback stays Linux-only, because applying
    // it elsewhere would silently move existing macOS / Windows
    // databases out from under users who never asked for XDG.
    wxString base = env_var("XDG_DATA_HOME");
    if (!base.empty())
        return (base + "/" + app).utf8_string();

#if defined(__WXGTK__) || defined(__linux__) || defined(__FreeBSD__)
    // wxStandardPaths::SetFileLayout(FileLayout_XDG) *should* give
    // us ~/.local/share/<app> on Linux, but on wxGTK 3.2 the layout
    // flip doesn't take effect for GetUserDataDir in practice and
    // the DB ends up at $HOME/.<app> — the pre-XDG "classic" wx
    // default. Build the XDG default by hand.
    wxString home = env_var("HOME");
    if (home.empty())
        home = wxGetHomeDir();
    return (home + "/.local/share/" + app).utf8_string();
#else
    return std_paths().GetUserDataDir().utf8_string();
#endif
}

std::string user_config_dir()
{
    // Every platform: hand-edited config lives at ~/.config/<app>/config
    // (or wherever XDG_CONFIG_HOME points). This puts the file somewhere
    // reachable from a terminal rather than buried under AppData or
    // ~/Library/Application Support. The cascade:
    //   1. $XDG_CONFIG_HOME/<app>   (explicit opt-in, wins on all OSes)
    //   2. $HOME/.config/<app>
    //   3. $USERPROFILE/.config/<app>   (Windows-only fallback, and
    //      ahead of 2 when only this one already holds a config)
    wxString app = (wxTheApp && !wxTheApp->GetAppName().empty())
        ? wxTheApp->GetAppName()
        : wxString("elfeed2");
    wxString base = env_var("XDG_CONFIG_HOME");
    if (base.empty()) {
        wxString home = env_var("HOME");
        if (home.empty()) {
#ifdef __WXMSW__
            home = env_var("USERPROFILE");
            if (home.empty())
                home = wxGetHomeDir();
#else
            home = wxGetHomeDir();
#endif
        }
#ifdef __WXMSW__
        // Explorer launches have no HOME, but MSYS2 and Cygwin export
        // their own (C:\msys64\home\NAME) to native children. The DB
        // ignores HOME, so a single launch from such a shell would seed
        // a sample config there and show it over the user's database.
        // Prefer a config that already exists under USERPROFILE.
        else {
            wxString profile = env_var("USERPROFILE");
            auto has_config = [&](const wxString &h) {
                return wxFileName::FileExists(
                    h + "/.config/" + app + "/config");
            };
            if (!profile.empty() && !has_config(home) &&
                has_config(profile))
                home = profile;
        }
#endif
        base = home + "/.config";
    }
    return (base + "/" + app).utf8_string();
}

std::string user_home_dir()
{
    return wxGetHomeDir().utf8_string();
}

bool make_directory(const std::string &path)
{
    return wxFileName::Mkdir(wxString::FromUTF8(path),
                             wxS_DIR_DEFAULT,
                             wxPATH_MKDIR_FULL);
}

std::string format_date(double epoch)
{
    if (!epoch_in_range(epoch)) return {};
    wxDateTime dt((time_t)epoch);
    return dt.Format("%Y-%m-%d").utf8_string();
}

std::string format_datetime(double epoch)
{
    if (!epoch_in_range(epoch)) return {};
    wxDateTime dt((time_t)epoch);
    return dt.Format("%Y-%m-%d %H:%M:%S").utf8_string();
}

std::string format_date_compact(double epoch)
{
    if (!epoch_in_range(epoch)) return {};
    wxDateTime dt((time_t)epoch);
    return dt.Format("%Y%m%d").utf8_string();
}

std::string format_relative_time(double epoch)
{
    if (!(epoch > 0)) return "never";
    double now = (double)::time(nullptr);
    double diff = now - epoch;
    if (diff < 0) diff = 0;          // clock skew: treat as "just now"
    if (diff < 60)          return "just now";
    if (diff < 3600)        return std::to_string((int)(diff / 60))    + "m ago";
    if (diff < 86400)       return std::to_string((int)(diff / 3600))  + "h ago";
    if (diff < 86400 * 7)   return std::to_string((int)(diff / 86400)) + "d ago";
    if (diff < 86400 * 30)  return std::to_string((int)(diff / (86400 * 7))) + "w ago";
    // Older than a month: show the date itself. Relative units
    // stop being useful ("3mo ago" vs "last spring"); the date
    // is unambiguous and shorter in the status bar.
    return format_date(epoch);
}

// ---- Filename building --------------------------------------------

std::string sanitize_filename(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    bool pending_underscore = false;
    for (unsigned char c : s) {
        if (c >= 'A' && c <= 'Z') {
            if (pending_underscore) { out += '_'; pending_underscore = false; }
            out += (char)(c | 0x20);
        } else if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')) {
            if (pending_underscore) { out += '_'; pending_underscore = false; }
            out += (char)c;
        } else if (c >= 0x80) {
            if (pending_underscore) { out += '_'; pending_underscore = false; }
            out += (char)c;
        } else {
            pending_underscore = true;
        }
    }
    // Trim leading / trailing '_'. (Trailing was never emitted because
    // pending_underscore is dropped at end-of-input; leading may have
    // slipped through if the string started with non-alnum ASCII.)
    size_t b = 0, e = out.size();
    while (b < e && out[b] == '_') ++b;
    while (e > b && out[e - 1] == '_') --e;
    return out.substr(b, e - b);
}

static std::string lower_ascii(const std::string &s)
{
    std::string out = s;
    for (auto &c : out) if (c >= 'A' && c <= 'Z') c = (char)(c | 0x20);
    return out;
}

std::string mime_to_extension(const std::string &mime_type,
                              const std::string &url_fallback)
{
    // Strip parameters after ';' and whitespace, lowercase.
    std::string mime = mime_type;
    auto semi = mime.find(';');
    if (semi != std::string::npos) mime.resize(semi);
    while (!mime.empty() && (mime.back() == ' ' || mime.back() == '\t'))
        mime.pop_back();
    mime = lower_ascii(mime);

    struct Row { const char *type; const char *ext; };
    static const Row table[] = {
        // audio
        {"audio/mpeg",           "mp3"},
        {"audio/mp3",            "mp3"},
        {"audio/mp4",            "m4a"},
        {"audio/x-m4a",          "m4a"},
        {"audio/aac",            "aac"},
        {"audio/ogg",            "ogg"},
        {"audio/opus",           "opus"},
        {"audio/flac",           "flac"},
        {"audio/wav",            "wav"},
        {"audio/x-wav",          "wav"},
        {"audio/webm",           "webm"},
        // video
        {"video/mp4",            "mp4"},
        {"video/mpeg",           "mpeg"},
        {"video/webm",           "webm"},
        {"video/quicktime",      "mov"},
        {"video/x-matroska",     "mkv"},
        // application
        {"application/pdf",      "pdf"},
        {"application/zip",      "zip"},
        {"application/epub+zip", "epub"},
        {"application/x-tar",    "tar"},
        {"application/gzip",     "gz"},
        // images
        {"image/jpeg",           "jpg"},
        {"image/png",            "png"},
        {"image/gif",            "gif"},
        {"image/webp",           "webp"},
        {"image/svg+xml",        "svg"},
    };
    for (auto &r : table) if (mime == r.type) return r.ext;

    // Fallback: tail of URL path before any ? or #.
    if (!url_fallback.empty()) {
        size_t end = url_fallback.size();
        for (size_t i = 0; i < end; i++) {
            if (url_fallback[i] == '?' || url_fallback[i] == '#') {
                end = i;
                break;
            }
        }
        size_t dot = url_fallback.rfind('.', end);
        if (dot != std::string::npos && end - dot - 1 > 0 &&
            end - dot - 1 <= 5) {
            std::string ext = url_fallback.substr(dot + 1, end - dot - 1);
            bool ok = !ext.empty();
            for (char c : ext) {
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9'))) {
                    ok = false;
                    break;
                }
            }
            if (ok) return lower_ascii(ext);
        }
    }
    return "bin";
}

std::string disambiguate_path(const std::string &dir,
                              const std::string &base,
                              const std::string &ext)
{
    auto compose = [&](int n) -> std::string {
        std::string s = dir;
        if (!s.empty() && s.back() != '/') s += '/';
        s += base;
        if (n > 0) s += " (" + std::to_string(n) + ")";
        if (!ext.empty()) { s += '.'; s += ext; }
        return s;
    };
    std::string path = compose(0);
    if (!wxFileName::FileExists(wxString::FromUTF8(path))) return path;
    for (int n = 1; n < 1000; n++) {
        std::string candidate = compose(n);
        if (!wxFileName::FileExists(wxString::FromUTF8(candidate)))
            return candidate;
    }
    // Give up and overwrite — caller will just open whatever's there.
    return path;
}

std::string iri_to_uri(const std::string &iri)
{
    std::string out;
    out.reserve(iri.size());
    for (unsigned char c : iri) {
        if (c < 0x80) {
            // ASCII — pass through. Includes `%`, so an already-
            // percent-encoded URL survives a round-trip unchanged.
            out += (char)c;
        } else {
            // Non-ASCII byte (always part of a UTF-8 multibyte
            // sequence in our inputs). Encode each byte as %XX.
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

static bool is_hex_digit(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

bool web_uri(const std::string &link, std::string &out, bool allow_mailto)
{
    size_t b = 0, e = link.size();
    while (b < e && (unsigned char)link[b] <= 0x20) b++;
    while (e > b && (unsigned char)link[e - 1] <= 0x20) e--;
    std::string uri = iri_to_uri(link.substr(b, e - b));

    size_t colon = uri.find(':');
    if (colon == std::string::npos) return false;
    std::string scheme = uri.substr(0, colon);
    for (auto &c : scheme) c = (char)std::tolower((unsigned char)c);
    bool web = scheme == "http" || scheme == "https";
    if (!web && !(allow_mailto && scheme == "mailto")) return false;
    if (web && uri.compare(colon, 3, "://") != 0) return false;

    // CFURLCreateWithString (macOS) rejects the whole URL over one
    // illegal character, including a '%' not starting an escape and
    // a second '#'. On Windows the encoding also keeps a crafted '"'
    // from breaking out of wxExecute's argv quoting.
    out.clear();
    bool seen_hash = false;
    for (size_t i = 0; i < uri.size(); i++) {
        unsigned char c = (unsigned char)uri[i];
        bool encode = c <= 0x20 || c == 0x7f || c == '"' || c == '<' ||
                      c == '>' || c == '\\' || c == '^' || c == '`' ||
                      c == '{' || c == '|' || c == '}';
        if (c == '%')
            encode = !(i + 2 < uri.size() && is_hex_digit(uri[i + 1]) &&
                       is_hex_digit(uri[i + 2]));
        if (c == '#') {
            encode = seen_hash;
            seen_hash = true;
        }
        if (encode) {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        } else {
            out += (char)c;
        }
    }
    return true;
}

bool open_in_browser(const std::string &link)
{
    std::string uri;
    if (!web_uri(link, uri, true)) return false;
    wxLaunchDefaultBrowser(wxString::FromUTF8(uri));
    return true;
}

// Compute UTC epoch seconds from Gregorian (Y, M, D, h, m, s) without
// any platform's timegm(). Uses std::chrono's civil-calendar routines,
// which are guaranteed UTC and need no timezone data. Every field is
// range-checked here because feeds do send "24:00:00" and "31 Apr",
// and a bogus date is permanent (first sight wins), so it is better
// to fail and let the caller pick a fallback. Second 60 is a leap
// second and allowed.
static double utc_epoch(int y, int mo, int d, int h, int mi, int se)
{
    using namespace std::chrono;
    if (y < 1970 || y > 9999 || mo < 1 || mo > 12) return 0;
    if (d < 1 || d > 31) return 0;
    year_month_day ymd{year{y}, month{(unsigned)mo}, day{(unsigned)d}};
    if (!ymd.ok()) return 0;
    if (h < 0 || h > 23 || mi < 0 || mi > 59 || se < 0 || se > 60) return 0;
    sys_days days{ymd};
    return (double)(days.time_since_epoch().count() * 86400LL
                    + h * 3600 + mi * 60 + se);
}

// Apply a zone offset (minutes east of UTC) to a parsed local time,
// keeping the result inside the range utc_epoch accepts.
static double apply_offset(double t, int offset_min)
{
    if (t <= 0) return 0;
    t -= offset_min * 60.0;
    if (!epoch_in_range(t)) return 0;
    return t;
}

namespace {
// Cursor over a NUL-terminated date string. The parsers are by hand
// rather than sscanf: %d accepts signs and leading spaces, so "2024-03"
// matched the basic-format pattern with month -0, and there is no way
// to learn where the time ends to look for a zone.
struct DateScan {
    const char *p;

    static bool digit(char c) { return c >= '0' && c <= '9'; }
    static bool alpha(char c)
    {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }
    void skip_space()
    {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    }
    // Read between min and max digits; false (consuming nothing) if
    // fewer than min are present.
    bool num(int min, int max, int &out)
    {
        int n = 0, v = 0;
        while (n < max && digit(p[n])) v = v * 10 + (p[n++] - '0');
        if (n < min) return false;
        p += n;
        out = v;
        return true;
    }
    int ndigits() const
    {
        int n = 0;
        while (digit(p[n])) n++;
        return n;
    }
    // Numeric zone after the sign has been seen: hh, hhmm or hh:mm.
    // Returns false on malformed input.
    bool numeric_zone(int &offset_min)
    {
        bool neg = *p == '-';
        p++;
        int zh = 0, zm = 0;
        if (!num(2, 2, zh)) return false;
        if (*p == ':') {
            p++;
            if (!num(2, 2, zm)) return false;
        } else {
            num(2, 2, zm);
        }
        if (zh > 23 || zm > 59) return false;
        offset_min = (neg ? -1 : 1) * (zh * 60 + zm);
        return true;
    }
};
} // namespace

double parse_iso8601(const std::string &s)
{
    DateScan sc{s.c_str()};
    sc.skip_space();
    int y = 0, mo = 0, d = 1, h = 0, mi = 0, se = 0;

    // Exactly four year digits, so an RFC 822 date without a weekday
    // ("15 Jan 2024 ...") can't be mistaken for ISO 8601 here.
    if (sc.ndigits() < 4 || !sc.num(4, 4, y)) return 0;
    bool basic;
    if (*sc.p == '-') {
        basic = false;
        sc.p++;
        if (!sc.num(1, 2, mo)) return 0;
        if (*sc.p == '-') {
            sc.p++;
            if (!sc.num(1, 2, d)) return 0;
        }
    } else if (sc.ndigits() >= 4) {
        basic = true;
        sc.num(2, 2, mo);
        sc.num(2, 2, d);
    } else {
        return 0;
    }

    // Time: 'T', 't' or a space before the hour. A date with nothing
    // after it is midnight UTC with no offset to apply.
    char sep = *sc.p;
    if (!((sep == 'T' || sep == 't' || sep == ' ') && DateScan::digit(sc.p[1])))
        return utc_epoch(y, mo, d, 0, 0, 0);
    sc.p++;
    if (!sc.num(1, 2, h)) return 0;
    if (*sc.p == ':') {
        sc.p++;
        if (!sc.num(2, 2, mi)) return 0;
        if (*sc.p == ':') {
            sc.p++;
            if (!sc.num(2, 2, se)) return 0;
        }
    } else if (basic && sc.num(2, 2, mi)) {
        sc.num(2, 2, se);
    }
    if ((*sc.p == '.' || *sc.p == ',') && DateScan::digit(sc.p[1])) {
        sc.p++;
        while (DateScan::digit(*sc.p)) sc.p++;
    }

    // Zone: Z, +hh, +hhmm or +hh:mm, optionally after a space. No
    // zone, or anything unrecognized, means UTC.
    int offset = 0;
    sc.skip_space();
    if (*sc.p == '+' || *sc.p == '-') {
        if (!sc.numeric_zone(offset)) offset = 0;
    }
    return apply_offset(utc_epoch(y, mo, d, h, mi, se), offset);
}

double parse_rfc822(const std::string &s)
{
    // Hand-parsed rather than wxDateTime::ParseRfc822Date, which (a)
    // dated common variants as "now" by failing on a leading newline,
    // a full weekday or month name, "CET", or "+01:00"; (b) let
    // out-of-range fields wrap to year 292278994; (c) round-tripped
    // through local time with mktime, an hour off around the user's
    // DST changes; and (d) dominated RSS parse time.
    DateScan sc{s.c_str()};
    sc.skip_space();

    // Optional weekday, any length, optional comma.
    if (DateScan::alpha(*sc.p)) {
        while (DateScan::alpha(*sc.p)) sc.p++;
        if (*sc.p == ',') sc.p++;
        sc.skip_space();
    }

    int d = 0, y = 0, h = 0, mi = 0, se = 0;
    if (!sc.num(1, 2, d)) return 0;
    sc.skip_space();
    if (*sc.p == '-') sc.p++;

    // Month by its first three letters, so "January" and "Sept" work.
    static const char months[] = "janfebmaraprmayjunjulaugsepoctnovdec";
    char m3[3];
    for (int i = 0; i < 3; i++) {
        char c = sc.p[i];
        if (!DateScan::alpha(c)) return 0;
        m3[i] = (char)(c | 0x20);
    }
    int mo = 0;
    for (int i = 0; i < 12; i++) {
        if (!std::memcmp(months + 3 * i, m3, 3)) {
            mo = i + 1;
            break;
        }
    }
    if (!mo) return 0;
    while (DateScan::alpha(*sc.p)) sc.p++;
    if (*sc.p == '.') sc.p++;
    sc.skip_space();
    if (*sc.p == '-') sc.p++;

    // Two-digit years as wx read them: 00-29 are 20xx, 30-99 19xx.
    // Three digits are RFC 2822's obsolete year-minus-1900.
    int nyear = sc.ndigits();
    if (nyear < 2 || nyear > 4 || !sc.num(2, 4, y)) return 0;
    if (nyear == 2) y += y >= 30 ? 1900 : 2000;
    else if (nyear == 3) y += 1900;
    sc.skip_space();

    // Time is optional; a date alone is midnight in the given zone.
    if (DateScan::digit(*sc.p)) {
        if (!sc.num(1, 2, h)) return 0;
        if (*sc.p != ':') return 0;
        sc.p++;
        if (!sc.num(2, 2, mi)) return 0;
        if (*sc.p == ':') {
            sc.p++;
            if (!sc.num(2, 2, se)) return 0;
        }
        sc.skip_space();
    }

    // Zone, numeric or named. Missing or unknown names count as UTC:
    // being hours off beats dating the entry at fetch time.
    int offset = 0;
    if (*sc.p == '+' || *sc.p == '-') {
        if (!sc.numeric_zone(offset)) offset = 0;
    } else if (DateScan::alpha(*sc.p)) {
        char name[8] = {0};
        int n = 0;
        while (DateScan::alpha(sc.p[n])) {
            if (n < 7) name[n] = (char)(sc.p[n] & ~0x20);
            n++;
        }
        sc.p += n;
        if (n == 1) {
            // Military letters, with wx's table so dates parse as before.
            static const signed char military[26] = {
                -1, -2, -3, -4, -5, -6, -7, -8, -9,  0, -10, -11, -12,
                +1, +2, +3, +4, +5, +6, +7, +8, +9, +10, +11, +12, 0,
            };
            offset = military[name[0] - 'A'] * 60;
        } else if (n < 8) {
            static const struct { const char *name; int hours; } zones[] = {
                {"UT", 0},    {"UTC", 0},   {"GMT", 0},
                {"AST", -4},  {"ADT", -3},  {"EST", -5},  {"EDT", -4},
                {"CST", -6},  {"CDT", -5},  {"MST", -7},  {"MDT", -6},
                {"PST", -8},  {"PDT", -7},  {"AKST", -9}, {"AKDT", -8},
                {"HST", -10}, {"WET", 0},   {"WEST", 1},  {"BST", 1},
                {"CET", 1},   {"CEST", 2},  {"MET", 1},   {"MEST", 2},
                {"EET", 2},   {"EEST", 3},  {"MSK", 3},   {"JST", 9},
                {"KST", 9},   {"AEST", 10}, {"AEDT", 11}, {"NZST", 12},
                {"NZDT", 13},
            };
            for (auto &z : zones) {
                if (!std::strcmp(z.name, name)) {
                    offset = z.hours * 60;
                    break;
                }
            }
            // "GMT+0100" and the like.
            if ((*sc.p == '+' || *sc.p == '-') && offset == 0) {
                if (!sc.numeric_zone(offset)) offset = 0;
            }
        }
    }
    return apply_offset(utc_epoch(y, mo, d, h, mi, se), offset);
}

// ---- Text decoding and column rebuild ----------------------------

// wxString::FromUTF8 is strict and returns an empty string for any
// invalid sequence. Log lines carry unvalidated bytes (feed titles
// in undeclared encodings, raw body prefixes in parse errors, yt-dlp
// output, vsnprintf truncation mid-character), and one bad byte
// would blank the whole cell or Copy. Substitute U+FFFD per invalid
// byte instead.
wxString lossy_utf8(std::string_view s)
{
    wxString w = wxString::FromUTF8(s.data(), s.size());
    if (!w.empty() || s.empty()) return w;
    std::string out;
    out.reserve(s.size() + 16);
    size_t i = 0, n = s.size();
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2
                   : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        bool ok = len > 0 && i + len <= n;
        uint32_t cp = len == 1 ? c : len == 2 ? (c & 0x1F)
                    : len == 3 ? (c & 0x0F) : (c & 0x07);
        for (size_t k = 1; ok && k < len; k++) {
            unsigned char cc = (unsigned char)s[i + k];
            if ((cc & 0xC0) != 0x80) ok = false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        // Reject overlong forms, surrogates and out-of-range values,
        // which the strict converter would also refuse.
        if (ok) {
            static const uint32_t min_cp[] = {0, 0, 0x80, 0x800, 0x10000};
            if (cp < min_cp[len] || cp > 0x10FFFF ||
                (cp >= 0xD800 && cp <= 0xDFFF))
                ok = false;
        }
        if (ok) {
            out.append(s.data() + i, len);
            i += len;
        } else {
            out += "\xEF\xBF\xBD";
            i++;
        }
    }
    return wxString::FromUTF8(out);
}

void dataview_disable_type_ahead([[maybe_unused]] wxDataViewCtrl *ctrl)
{
#ifdef __WXGTK__
    // Looked up at run time: a distro wx (DEPS=LOCAL, wx-config)
    // provides neither GTK's headers nor -lgtk-3, though wx itself has
    // already loaded the library into the process.
    using SetEnableSearch = void (*)(void *, int);
    static auto set_enable_search =
        (SetEnableSearch)wxDynamicLibrary::RawGetSymbol(
            wxDynamicLibrary::GetProgramHandle(),
            "gtk_tree_view_set_enable_search");
    if (set_enable_search) set_enable_search(ctrl->GtkGetTreeView(), 0);
#endif
}

void dataview_clear_columns(wxDataViewCtrl *ctrl)
{
#ifdef __WXMAC__
    // Emptying the outline view's descriptors is the only path to the
    // data source's copy (UnsetAsSortKey only touches the column).
    // The resulting COLUMN_SORTED event carries a NULL column and
    // means nothing to the panels, whose sort is about to be rebuilt
    // or reset anyway, so keep it from reaching their on_sort.
    if (id scroll = (id)ctrl->GetHandle()) {
        auto send = (id (*)(id, SEL))objc_msgSend;
        id outline = send(scroll, sel_registerName("documentView"));
        id empty = send((id)objc_getClass("NSArray"),
                        sel_registerName("array"));
        if (outline && empty) {
            wxEventBlocker block(ctrl, wxEVT_DATAVIEW_COLUMN_SORTED);
            ((void (*)(id, SEL, id))objc_msgSend)(
                outline, sel_registerName("setSortDescriptors:"), empty);
        }
    }
#endif
    ctrl->ClearColumns();
}

// ---- wxDataViewCtrl column persistence ---------------------------

// Format: comma-separated entries, each "Title=Width:Hidden". Title is
// the column's wxString title (assumed not to contain ',', '=', or
// ':' — true for all our columns). Hidden is "0" or "1". Width 0
// means "the panel's default".
//
// On Windows a pseudo-entry "@dpi=0:N" records the DPI the widths
// were measured at. wxMSW widths are physical pixels, so a layout
// saved on a 100% monitor came back half as wide on a 200% one. The
// entry is shaped like a column so older builds, the column-order
// merge (which drops unknown titles) and EntryList's zoom rescaling
// (which leaves width 0 alone) all pass it through harmlessly.
static const char dpi_tag[] = "@dpi";

static int dataview_dpi([[maybe_unused]] wxDataViewCtrl *ctrl)
{
#ifdef __WXMSW__
    return ctrl->GetDPI().y;
#else
    return 0;  // GTK and macOS widths are already logical units
#endif
}

// Last known positive width per control and column title. wxGTK
// reports 0 for every column of a control that was never shown (a
// hidden AUI pane is never size-allocated), and saving that would
// wipe the user's widths for good, since 0 means "default" on load.
static std::unordered_map<const wxDataViewCtrl *,
                          std::unordered_map<std::string, int>>
    known_widths;

std::string dataview_serialize_columns(wxDataViewCtrl *ctrl)
{
    // Emit columns in display order (which can differ from model
    // order if the user drag-reordered). GetColumnPosition is the
    // portable way to ask "where does this column show on screen?".
    unsigned n = ctrl->GetColumnCount();
    std::vector<std::pair<int, wxDataViewColumn *>> by_pos;
    by_pos.reserve(n);
    for (unsigned i = 0; i < n; i++) {
        auto *col = ctrl->GetColumn(i);
        by_pos.push_back({ctrl->GetColumnPosition(col), col});
    }
    std::sort(by_pos.begin(), by_pos.end(),
              [](const auto &a, const auto &b) {
                  return a.first < b.first;
              });

    auto &known = known_widths[ctrl];
    std::vector<int> widths;
    widths.reserve(n);
    int total = 0;
    int last_visible = -1;
    for (auto &[pos, col] : by_pos) {
        (void)pos;
        std::string title = col->GetTitle().utf8_string();
        int width = col->GetWidth();
        if (width > 0) {
            known[title] = width;
        } else {
            auto it = known.find(title);
            if (it != known.end()) width = it->second;
        }
        if (!col->IsHidden()) {
            total += width;
            last_visible = (int)widths.size();
        }
        widths.push_back(width);
    }

    // Every port stretches the last visible column to fill the view
    // and reports the stretched width. Restoring that with SetWidth
    // pins it (Windows and GTK then refuse to shrink it when the
    // window narrows), and zooming scales it past the view. When the
    // columns don't overflow, the last width is the control's doing,
    // not the user's, so save "default" for it. An overflowing last
    // column was sized by hand and is kept. A never-shown control has
    // no client width to judge by, so its widths go out unchanged.
    int client = ctrl->GetClientSize().x;
    if (last_visible >= 0 && client > 0 && total <= client)
        widths[last_visible] = 0;

    std::string out;
    for (size_t i = 0; i < by_pos.size(); i++) {
        auto *col = by_pos[i].second;
        if (!out.empty()) out += ',';
        out += col->GetTitle().utf8_string();
        out += '=';
        out += std::to_string(widths[i]);
        out += ':';
        out += col->IsHidden() ? '1' : '0';
    }
    if (int dpi = dataview_dpi(ctrl); dpi > 0) {
        out += ',';
        out += dpi_tag;
        out += "=0:";
        out += std::to_string(dpi);
    }
    return out;
}

bool dataview_columns_allocated(wxWindow *w)
{
    if (!w) return true;
    if (auto *ctrl = dynamic_cast<wxDataViewCtrl *>(w)) {
        if (ctrl->GetClientSize().x <= 0) return false;
        for (unsigned i = 0; i < ctrl->GetColumnCount(); i++) {
            auto *col = ctrl->GetColumn(i);
            if (!col->IsHidden() && col->GetWidth() <= 0) return false;
        }
        return true;
    }
    for (wxWindow *child : w->GetChildren())
        if (!dataview_columns_allocated(child)) return false;
    return true;
}

std::vector<std::string>
dataview_parse_column_order(const std::string &saved)
{
    std::vector<std::string> titles;
    size_t pos = 0;
    while (pos < saved.size()) {
        size_t comma = saved.find(',', pos);
        if (comma == std::string::npos) comma = saved.size();
        std::string item = saved.substr(pos, comma - pos);
        pos = comma + 1;
        auto eq = item.find('=');
        if (eq == std::string::npos) continue;
        titles.push_back(item.substr(0, eq));
    }
    return titles;
}

std::vector<std::string>
dataview_merge_column_order(const std::vector<std::string> &saved,
                            const std::vector<std::string> &default_order)
{
    // Step 1: keep saved titles still recognized by the panel.
    std::unordered_set<std::string> known(default_order.begin(),
                                          default_order.end());
    std::vector<std::string> out;
    std::unordered_set<std::string> in_out;
    for (const auto &t : saved) {
        if (known.count(t) && !in_out.count(t)) {
            out.push_back(t);
            in_out.insert(t);
        }
    }
    // Step 2: insert any default titles missing from saved at the
    // position right after the nearest preceding default-order
    // title that's already in `out`. Walking default_order in
    // forward order means later columns insert relative to the
    // already-positioned earlier ones.
    for (size_t i = 0; i < default_order.size(); i++) {
        const std::string &t = default_order[i];
        if (in_out.count(t)) continue;
        size_t insert_pos = 0;
        for (size_t j = i; j > 0; j--) {
            const std::string &prev = default_order[j - 1];
            auto it = std::find(out.begin(), out.end(), prev);
            if (it != out.end()) {
                insert_pos = (size_t)(it - out.begin()) + 1;
                break;
            }
        }
        out.insert(out.begin() + insert_pos, t);
        in_out.insert(t);
    }
    return out;
}

void dataview_apply_columns(wxDataViewCtrl *ctrl, const std::string &saved)
{
    if (saved.empty()) return;

    std::unordered_map<std::string, std::pair<int, bool>> by_title;
    int saved_dpi = 0;
    size_t pos = 0;
    while (pos < saved.size()) {
        size_t comma = saved.find(',', pos);
        if (comma == std::string::npos) comma = saved.size();
        std::string item = saved.substr(pos, comma - pos);
        pos = comma + 1;

        auto eq = item.find('=');
        if (eq == std::string::npos) continue;
        std::string title = item.substr(0, eq);
        std::string rest = item.substr(eq + 1);
        auto colon = rest.find(':');
        if (colon == std::string::npos) continue;
        if (title == dpi_tag) {
            saved_dpi = std::atoi(rest.substr(colon + 1).c_str());
            continue;
        }
        int width = std::atoi(rest.substr(0, colon).c_str());
        bool hidden = (rest.substr(colon + 1) == "1");
        by_title[title] = {width, hidden};
    }

    // A string without the tag (older builds, other ports) is used
    // as-is, which is what every build did before the tag existed.
    int dpi = dataview_dpi(ctrl);
    if (saved_dpi > 0 && dpi > 0 && saved_dpi != dpi) {
        double ratio = (double)dpi / saved_dpi;
        for (auto &[title, wh] : by_title)
            if (wh.first > 0) wh.first = (int)(wh.first * ratio + 0.5);
    }

    auto &known = known_widths[ctrl];
    for (auto &[title, wh] : by_title)
        if (wh.first > 0) known[title] = wh.first;

    bool any_visible = false;
    for (unsigned i = 0; i < ctrl->GetColumnCount(); i++) {
        auto *col = ctrl->GetColumn(i);
        auto it = by_title.find(col->GetTitle().utf8_string());
        if (it != by_title.end()) {
            if (it->second.first > 0) col->SetWidth(it->second.first);
            col->SetHidden(it->second.second);
        }
        any_visible |= !col->IsHidden();
    }
    // With every column hidden there is no header to right-click on
    // Windows and GTK, so the column menu could never be reopened.
    if (!any_visible && ctrl->GetColumnCount() > 0)
        ctrl->GetColumn(0)->SetHidden(false);

#ifdef __WXOSX__
    // macOS refits the last column only from a size event, so a
    // rebuild of a visible control (EntryList::set_zoom) would leave
    // a default-width last column short of the edge until the next
    // resize. A control still being constructed gets its size event
    // when it is first laid out.
    if (ctrl->IsShownOnScreen()) ctrl->SendSizeEvent();
#endif
}

void dataview_show_column_menu(wxDataViewCtrl *ctrl,
                               const std::function<void()> &on_change)
{
    wxMenu menu;
    const int base_id = wxID_HIGHEST + 100;
    unsigned visible = 0;
    for (unsigned i = 0; i < ctrl->GetColumnCount(); i++)
        visible += !ctrl->GetColumn(i)->IsHidden();
    for (unsigned i = 0; i < ctrl->GetColumnCount(); i++) {
        auto *col = ctrl->GetColumn(i);
        auto *item = menu.AppendCheckItem(base_id + (int)i, col->GetTitle());
        item->Check(!col->IsHidden());
        // Hiding the last visible column removes the header this menu
        // is opened from (on Windows and GTK), with no way back.
        if (!col->IsHidden() && visible == 1) item->Enable(false);
    }
    menu.Bind(wxEVT_MENU,
              // base_id is a const int with a constant-expression
              // initializer, so it's odr-usable inside the lambda
              // without being captured — including it in the
              // capture list trips -Wunused-lambda-capture.
              [ctrl, on_change](wxCommandEvent &e) {
                  unsigned idx = (unsigned)(e.GetId() - base_id);
                  if (idx < ctrl->GetColumnCount()) {
                      auto *col = ctrl->GetColumn(idx);
                      col->SetHidden(!col->IsHidden());
                      if (on_change) on_change();
                  }
              });
    ctrl->PopupMenu(&menu);
}

// ---- wxDataViewCtrl sort persistence -----------------------------

DataViewSort dataview_current_sort(wxDataViewCtrl *ctrl)
{
    DataViewSort out;
    for (unsigned i = 0; i < ctrl->GetColumnCount(); i++) {
        auto *col = ctrl->GetColumn(i);
        if (col->IsSortKey()) {
            out.col = (int)col->GetModelColumn();
            out.ascending = col->IsSortOrderAscending();
            return out;
        }
    }
    return out;
}

std::string dataview_serialize_sort(wxDataViewCtrl *ctrl)
{
    DataViewSort s = dataview_current_sort(ctrl);
    if (s.col < 0) return {};
    return std::to_string(s.col) + (s.ascending ? ",asc" : ",desc");
}

void dataview_apply_sort(wxDataViewCtrl *ctrl, const std::string &saved)
{
    if (saved.empty()) return;
    size_t comma = saved.find(',');
    if (comma == std::string::npos) return;
    int model_col = atoi(saved.substr(0, comma).c_str());
    bool asc = saved.substr(comma + 1) != "desc";

    // Clear any existing sort key, then set the one we want. wx uses
    // SetSortOrder(false) to mean "descending but sorted"; a null sort
    // (no key at all) is expressed via UnsetAsSortKey(). Guard on
    // IsSortKey(): the generic wx implementation asserts if a column
    // that isn't currently a sort key is unset.
    for (unsigned i = 0; i < ctrl->GetColumnCount(); i++) {
        auto *col = ctrl->GetColumn(i);
        if (col->IsSortKey()) col->UnsetAsSortKey();
    }
    for (unsigned i = 0; i < ctrl->GetColumnCount(); i++) {
        auto *col = ctrl->GetColumn(i);
        if ((int)col->GetModelColumn() == model_col) {
            col->SetSortOrder(asc);
            break;
        }
    }
}
