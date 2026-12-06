#include "elfeed.hpp"
#include "http.hpp"
#include "util.hpp"

#include <wx/log.h>
#include <wx/regex.h>
#include <wx/convauto.h>
#include <wx/ffile.h>
#include <wx/filename.h>
#include <wx/utils.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <unordered_map>

// Config grammar, ssh_config-style:
//
//   # comment to end of line (also trailing: "...value # comment")
//   download-dir ~/Downloads
//   yt-dlp-arg   --no-warnings           # yt-dlp-arg accumulates
//
//   alias youtube https://www.youtube.com/feeds/videos.xml?channel_id={}
//
//   preset h @1-month +unread            # press 'h' in the list to
//   preset v @1-month +youtube           # jump the filter to this
//
//   handler video mpv --no-terminal {}   # 'b' on +video runs mpv
//
//   setenv PATH /opt/local/bin:$PATH     # exported to subprocesses;
//   setenv REQUESTS_CA_BUNDLE …          # $NAME / ${NAME} expand
//
//   tag-title \bsponsored\b junk         # before any stanza: all feeds
//
//   https://acoup.blog/feed/             # URL line opens a stanza
//     title A Collection of Unmitigated Pedantry
//     tag   blog history
//     tag-title ^Fireside fireside       # regex, then tag to add
//
//   youtube UCbtwi4wK1YXd9AyV_4UcE6g     # alias line opens a stanza
//     title Adrian's Digital Basement
//     tag   retrocomputing
//     tag-link  /shorts/ -unread         # "-tag" removes instead
//
// Lines following a URL/alias line apply to that "current" stanza
// until the next URL/alias line. Blank lines are cosmetic. A line
// whose first non-blank character is `#` is a comment. Later in a
// line, a comment is a `#` after whitespace and followed by whitespace
// or end of line; `#` embedded in a token (a URL fragment) or starting
// one (a `#f9f` color value) is kept.

namespace {

// ASCII-only character classes. wx sets LC_CTYPE to UTF-8 on macOS,
// where isspace(0xA0) is true and isalnum accepts half the high
// bytes, so the <cctype> functions would split UTF-8 sequences such
// as "à" (C3 A0) and corrupt titles, tags and patterns.
bool is_space(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == '\v' || c == '\f';
}

bool is_word(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z');
}

char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c | 0x20) : c;
}

std::string trim(const std::string &s)
{
    size_t start = s.find_first_not_of(" \t\r\n\v\f");
    if (start == std::string::npos) return {};
    size_t end = s.find_last_not_of(" \t\r\n\v\f");
    return s.substr(start, end - start + 1);
}

std::string strip_comment(const std::string &line)
{
    // A line that starts with `#` is a comment however it continues:
    // no directive begins with `#`, so `#https://...` or `#tag x` can
    // only be something commented out. Later in the line a `#` starts
    // a comment only after whitespace and before whitespace or end of
    // line. That catches `key value  # description` but leaves
    // `#`-prefixed values alone, notably hex colors like `#f9f` in the
    // `color` directive. Token-internal `#` (a URL fragment) is already
    // excluded by the preceding-whitespace requirement.
    size_t first = 0;
    while (first < line.size() && is_space(line[first])) first++;
    if (first < line.size() && line[first] == '#') return {};
    for (size_t i = first; i < line.size(); i++) {
        if (line[i] != '#') continue;
        if (i > 0 && !is_space(line[i - 1])) continue;
        if (i + 1 < line.size() &&
            !is_space(line[i + 1])) continue;
        return line.substr(0, i);
    }
    return line;
}

std::vector<std::string> tokenize(const std::string &line)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && is_space(line[i])) ++i;
        if (i >= line.size()) break;
        size_t start = i;
        while (i < line.size() && !is_space(line[i])) ++i;
        out.push_back(line.substr(start, i - start));
    }
    return out;
}

// Return the substring of `line` starting just past the Nth token's
// trailing whitespace. `line` is assumed trimmed. Preserves internal
// whitespace; strips trailing whitespace.
std::string value_after_tokens(const std::string &line, size_t n)
{
    size_t i = 0;
    for (size_t t = 0; t < n; t++) {
        while (i < line.size() && is_space(line[i])) ++i;
        while (i < line.size() && !is_space(line[i])) ++i;
    }
    while (i < line.size() && is_space(line[i])) ++i;
    std::string v = line.substr(i);
    while (!v.empty() && is_space(v.back())) v.pop_back();
    return v;
}

// Split a `handler` command line into argv. Whitespace separates,
// and double quotes group so a Windows path like
// "C:\Program Files\mpv\mpv.exe" stays one element. There are no
// escapes: backslash is a path separator there, and a literal `"`
// inside an argument isn't worth a quoting language. Returns false
// on an unterminated quote.
bool split_command(const std::string &s, std::vector<std::string> &argv)
{
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && is_space(s[i])) ++i;
        if (i >= s.size()) break;
        std::string arg;
        bool quoted = false;
        while (i < s.size() &&
               (quoted || !is_space(s[i]))) {
            if (s[i] == '"')
                quoted = !quoted;
            else
                arg += s[i];
            ++i;
        }
        if (quoted) return false;
        argv.push_back(std::move(arg));
    }
    return true;
}

std::string value_after_directive(const std::string &line)
{
    return value_after_tokens(line, 1);
}

std::string expand_tilde(const std::string &val)
{
    if (!val.empty() && val[0] == '~')
        return user_home_dir() + val.substr(1);
    return val;
}

// Expand `$NAME` and `${NAME}` against the current process
// environment. Identifier characters are alnum + underscore;
// anything else after `$` (or a `$` at end-of-string) is emitted
// as a literal `$`. Undefined names expand to the empty string,
// matching shell behavior. Used by `setenv VAL` so a user can
// write `setenv PATH /opt/local/bin:$PATH` and get prepend
// semantics without having to spell the inherited PATH out.
//
// Native env vars on Windows are UTF-16 and the narrow getenv would
// mangle non-ASCII values, so go through wxGetEnv there. Elsewhere
// use the bytes directly: wx converts with wxConvLibc, and wxGTK
// leaves LC_CTYPE at "C", where any non-ASCII value silently became
// the empty string in both directions.
std::string get_env(const std::string &name)
{
#ifdef _WIN32
    wxString v;
    return wxGetEnv(wxString::FromUTF8(name), &v) ? v.utf8_string()
                                                  : std::string();
#else
    const char *v = ::getenv(name.c_str());
    return v ? v : "";
#endif
}

bool set_env(const std::string &name, const std::string &value)
{
#ifdef _WIN32
    return wxSetEnv(wxString::FromUTF8(name), wxString::FromUTF8(value));
#else
    return ::setenv(name.c_str(), value.c_str(), 1) == 0;
#endif
}

// Value of each variable a setenv line has touched, as it was before
// the first such line ran (nullopt: it was unset). Taken after
// augment_macos_path, so the Homebrew prefix counts as original.
std::unordered_map<std::string, std::optional<std::string>> env_originals;

// Remember NAME's pre-config value the first time a setenv line
// touches it.
void env_remember(const std::string &name)
{
    if (env_originals.count(name)) return;
#ifdef _WIN32
    wxString v;
    if (wxGetEnv(wxString::FromUTF8(name), &v))
        env_originals[name] = v.utf8_string();
    else
        env_originals[name] = std::nullopt;
#else
    const char *v = ::getenv(name.c_str());
    env_originals[name] = v ? std::optional<std::string>(v) : std::nullopt;
#endif
}

// Put back every variable a previous load set, so a reload starts from
// the environment Elfeed2 was launched with. Otherwise
// `setenv PATH /x:$PATH` would prepend once more on every reload, and
// a deleted setenv line would leave its value behind.
void env_restore()
{
    for (auto &[name, orig] : env_originals) {
        if (orig) {
            set_env(name, *orig);
        } else {
#ifdef _WIN32
            wxUnsetEnv(wxString::FromUTF8(name));
#else
            ::unsetenv(name.c_str());
#endif
        }
    }
}

std::string expand_env(const std::string &val)
{
    std::string out;
    out.reserve(val.size());
    for (size_t i = 0; i < val.size(); ) {
        char c = val[i];
        if (c != '$') { out += c; i++; continue; }
        // $ at EOL — literal.
        if (i + 1 >= val.size()) { out += c; i++; continue; }
        size_t name_begin, name_end;
        size_t after;
        if (val[i + 1] == '{') {
            // ${NAME} — read to closing brace.
            name_begin = i + 2;
            name_end = val.find('}', name_begin);
            if (name_end == std::string::npos) {
                // No closing brace; emit literal `$` and move on.
                out += c;
                i++;
                continue;
            }
            after = name_end + 1;
        } else if (is_word(val[i + 1]) ||
                   val[i + 1] == '_') {
            // $NAME — read identifier.
            name_begin = i + 1;
            name_end = name_begin;
            while (name_end < val.size() &&
                   (is_word(val[name_end]) ||
                    val[name_end] == '_'))
                name_end++;
            after = name_end;
        } else {
            // `$` followed by something non-name — literal `$`.
            out += c;
            i++;
            continue;
        }
        std::string name = val.substr(name_begin, name_end - name_begin);
        out += get_env(name);
        i = after;
    }
    return out;
}

bool is_url(const std::string &s)
{
    return s.find("://") != std::string::npos;
}

// Parse "#RRGGBB" or "#RGB" into packed 0x00RRGGBB. Returns -1 on
// malformed input (caller emits a warning). The shorthand expands
// each digit by duplication: "#abc" -> 0xAABBCC, matching the CSS
// rule so users don't have to think about it.
int64_t parse_hex_color(const std::string &s)
{
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (s.empty() || s[0] != '#') return -1;
    if (s.size() == 7) {
        uint32_t r = 0;
        for (int i = 1; i < 7; i++) {
            int d = hex(s[i]);
            if (d < 0) return -1;
            r = (r << 4) | (uint32_t)d;
        }
        return (int64_t)r;
    }
    if (s.size() == 4) {
        uint32_t r = 0;
        for (int i = 1; i < 4; i++) {
            int d = hex(s[i]);
            if (d < 0) return -1;
            r = (r << 8) | (uint32_t)((d << 4) | d);
        }
        return (int64_t)r;
    }
    return -1;
}

// wxRegEx reports a bad pattern, and wxFFile a failed read, through
// wxLogError, which would pop up a dialog per broken config line.
// config_load installs one of these for its whole run so those
// messages land in the log like every other config warning. One
// target for the whole run, not one per regex: each swap back to the
// GUI target can flush pending messages as a modal dialog mid-load.
// DoLogRecord rather than DoLogTextAtLevel to get the bare message
// without the timestamp and "Error:" prefix.
class CaptureLog : public wxLog {
public:
    std::string text;
protected:
    void DoLogRecord(wxLogLevel, const wxString &msg,
                     const wxLogRecordInfo &) override
    {
        if (text.empty()) text = msg.utf8_string();
    }
};

class ScopedCaptureLog {
public:
    CaptureLog capture;
    ScopedCaptureLog() : prev_(wxLog::SetActiveTarget(&capture)) {}
    ~ScopedCaptureLog() { wxLog::SetActiveTarget(prev_); }
private:
    wxLog *prev_;
};

// Tag rules match case-insensitively, like the filter bar. wxRegEx is
// PCRE2 underneath (UTF mode, so case folding covers non-ASCII).
std::shared_ptr<const wxRegEx> compile_tag_regex(const std::string &pattern,
                                                 CaptureLog &capture,
                                                 std::string &error)
{
    // An empty pattern matches every entry, and FromUTF8 returns ""
    // for invalid UTF-8, so a mangled pattern must not get that far.
    wxString wpattern = wxString::FromUTF8(pattern);
    if (wpattern.empty()) {
        error = "invalid regex: " + pattern;
        return nullptr;
    }
    auto re = std::make_shared<wxRegEx>();
    capture.text.clear();
    bool ok = re->Compile(wpattern,
                          wxRE_EXTENDED | wxRE_ICASE | wxRE_NOSUB);
    if (!ok) {
        error = capture.text.empty() ? "invalid regex: " + pattern
                                     : capture.text;
        return nullptr;
    }
    return re;
}

// Read the config as UTF-8 lines. Not wxTextFile: its wxConvAuto
// decodes the whole file as ISO-8859-1 if any one byte is invalid
// UTF-8, mangling every non-ASCII title and tag over a single stray
// byte. Here only an invalid line falls back to ISO-8859-1, so a
// legacy single-byte config still reads as it did. A UTF-16 file
// (Notepad's "Unicode") has a BOM and still goes through wxConvAuto.
bool read_config_lines(const std::string &path,
                       std::vector<std::string> &lines)
{
    wxFFile f(wxString::FromUTF8(path), "rb");
    if (!f.IsOpened()) return false;
    std::string buf;
    char chunk[65536];
    size_t n;
    while ((n = f.Read(chunk, sizeof(chunk))) > 0) buf.append(chunk, n);
    if (f.Error()) return false;

    if (buf.size() >= 2 &&
        ((buf[0] == '\xff' && buf[1] == '\xfe') ||
         (buf[0] == '\xfe' && buf[1] == '\xff'))) {
        buf = wxString(buf.data(), wxConvAuto(), buf.size()).utf8_string();
    } else if (buf.compare(0, 3, "\xef\xbb\xbf") == 0) {
        buf.erase(0, 3);
    }

    size_t i = 0;
    while (i < buf.size()) {
        size_t end = buf.find_first_of("\r\n", i);
        if (end == std::string::npos) end = buf.size();
        std::string line = buf.substr(i, end - i);
        if (!line.empty() && wxString::FromUTF8(line).empty())
            line = wxString(line.data(), wxConvISO8859_1, line.size())
                       .utf8_string();
        lines.push_back(std::move(line));
        // CRLF, LF, or a lone CR each end one line.
        i = end;
        if (i < buf.size() && buf[i] == '\r') i++;
        if (i < buf.size() && buf[i] == '\n') i++;
    }
    return true;
}

// Why Windows would hand a feed link given to PROG to a command
// interpreter, or null if it wouldn't. CreateProcess runs a batch file
// as `cmd.exe /c LINE`, and cmd re-parses that line: a raw `&` or `|`
// in a feed's link (legal in a URL) would run a command of the feed's
// choosing, and `%VAR%` expands. No quoting survives cmd, so programs
// that get a link as an argument must not be batch files. The same
// goes for naming cmd itself (the only way to reach `start`) or
// PowerShell, whose -Command re-parses its arguments as a script. A
// name list can't catch every interpreter (wscript, wsl, a renamed
// copy), so the README caveat still applies; this catches the usual
// idioms. A batch file must be named with its extension (CreateProcess
// only supplies .exe), and Windows ignores case and trailing dots and
// spaces.
const char *shell_program([[maybe_unused]] const std::string &prog)
{
#ifdef _WIN32
    std::string p = prog;
    while (!p.empty() && (p.back() == '.' || p.back() == ' '))
        p.pop_back();
    size_t slash = p.find_last_of("/\\:");
    if (slash != std::string::npos) p.erase(0, slash + 1);
    for (auto &c : p) c = lower(c);
    std::string ext = p.size() >= 4 ? p.substr(p.size() - 4) : "";
    if (ext == ".bat" || ext == ".cmd")
        return "batch files run through cmd.exe";
    if (ext == ".exe") p.resize(p.size() - 4);
    if (p == "cmd")
        return "cmd re-parses its command line";
    if (p == "powershell" || p == "pwsh")
        return "PowerShell re-parses its command line";
#endif
    return nullptr;
}

} // namespace

void config_load(Elfeed *app)
{
    // Honor a pre-set config_path (--config CLI option set it).
    // Otherwise use the platform default and ensure the dir
    // exists so the user can edit-and-save without a missing
    // parent stopping them.
    if (app->config_path.empty()) {
        std::string dir = user_config_dir();
        make_directory(dir);
        app->config_path = dir + "/config";
    }

    ScopedCaptureLog log_capture;
    std::vector<std::string> lines;
    if (!read_config_lines(app->config_path, lines)) {
        elfeed_log(app, LOG_ERROR, "config: cannot read %s",
                   app->config_path.c_str());
        return;
    }
    env_restore();

    // Aliases defined so far. Value is the raw template string (may
    // include "{}" for arg substitution). Lookups at invocation time
    // do a single pass — no chained alias-of-alias.
    std::unordered_map<std::string, std::string> aliases;

    // Current feed stanza, tracked by index since app->feeds may
    // reallocate as we push new stanzas.
    int current = -1;

    // Set after a rejected stanza head, until the next good one, so
    // that stanza's body is dropped rather than applied to whichever
    // feed came before it (or, for tag rules, to every feed).
    bool skipping = false;
    // Line of the rejected head when it may have been a typo for a body
    // directive ("titel Foo"), whose dropped follow-up lines then need
    // a word of their own: autotags apply only on first sight, so a
    // silently lost tag line loses tags for good. Cleared once warned.
    // A feed commented out as "#https://..." (or "#alias arg") is
    // plainly meant to go along with its body, which goes quietly.
    size_t skip_warn_line = SIZE_MAX;

    // Handed to the HTTP layer only once the whole file is read, so
    // a reload without the line returns to the system bundle.
    [[maybe_unused]] std::string ca_file;

    auto warn = [&](const std::string &msg, size_t line_no) {
        elfeed_log(app, LOG_INFO, "config:%zu: %s",
                   line_no + 1, msg.c_str());
    };

    for (size_t ln = 0; ln < lines.size(); ln++) {
        std::string raw = trim(lines[ln]);
        if (!raw.empty() && raw[0] == '#') {
            // A feed's URL line commented out without its body
            // ("#https://..." or "#youtube ID", '#' touching the head)
            // must not move the body's tags and title onto the feed
            // above. Prose comments ("# see https://...") have a space
            // after the '#' and leave the stanza alone.
            std::vector<std::string> ctoks = tokenize(raw.substr(1));
            if (raw.size() > 1 && !is_space(raw[1]) && !ctoks.empty() &&
                (is_url(ctoks[0]) || aliases.count(ctoks[0]))) {
                skipping = true;
                skip_warn_line = SIZE_MAX;
            }
            continue;
        }
        std::string line = trim(strip_comment(lines[ln]));
        if (line.empty()) continue;

        std::vector<std::string> tokens = tokenize(line);
        if (tokens.empty()) continue;
        const std::string &dir0 = tokens[0];

        // --- alias definition --------------------------------------
        if (dir0 == "alias") {
            if (tokens.size() < 3) {
                warn("alias needs a name and a template", ln);
                continue;
            }
            if (tokens.size() > 3)
                warn("alias template must be one token; extra text ignored",
                     ln);
            aliases[tokens[1]] = tokens[2];
            continue;
        }

        // --- per-tag entry-list color ------------------------------
        if (dir0 == "color") {
            if (tokens.size() < 3) {
                warn("color needs a tag and a #RRGGBB or #RGB hex", ln);
                continue;
            }
            int64_t rgb = parse_hex_color(tokens[2]);
            if (rgb < 0) {
                warn("color must be #RRGGBB or #RGB: " + tokens[2], ln);
                continue;
            }
            // Append rather than upsert: first-match-wins is the
            // documented rule, and duplicate entries for the same
            // tag are harmless (later ones never get reached).
            app->tag_colors.push_back({tokens[1], (uint32_t)rgb});
            continue;
        }

        // --- filter preset bound to a single key -------------------
        if (dir0 == "preset") {
            if (tokens.size() < 3) {
                warn("preset needs a letter and a filter string", ln);
                continue;
            }
            // Keys dispatch on the ASCII character typed (keys.hpp),
            // so a non-ASCII key such as `é` could never fire, even
            // on a layout with a key for it.
            if ((unsigned char)tokens[1][0] >= 0x80) {
                warn("preset key must be an ASCII character", ln);
                continue;
            }
            if (tokens[1].size() != 1) {
                warn("preset key must be a single character", ln);
                continue;
            }
            if (tokens[1][0] < 0x21 || tokens[1][0] == 0x7F) {
                warn("preset key must be a printable character", ln);
                continue;
            }
            app->presets[tokens[1][0]] = value_after_tokens(line, 2);
            continue;
        }

        // --- external program for 'b' on tagged entries -------------
        if (dir0 == "handler") {
            if (tokens.size() < 3) {
                warn("handler needs a tag and a program", ln);
                continue;
            }
            Elfeed::Handler h;
            h.tag = tokens[1];
            if (!split_command(value_after_tokens(line, 2), h.argv) ||
                h.argv.empty() || h.argv[0].empty()) {
                warn("handler: unterminated quote or empty program", ln);
                continue;
            }
            if (const char *why = shell_program(h.argv[0])) {
                warn(std::string("handler: ") + why + ", and the link "
                     "could inject commands into it; refusing", ln);
                continue;
            }
            app->handlers.push_back(std::move(h));
            continue;
        }

        // --- global settings ---------------------------------------
        if (dir0 == "download-dir") {
            app->download_dir = expand_tilde(value_after_directive(line));
            continue;
        }
        if (dir0 == "yt-dlp-program") {
            // The entry link is its last argument, as for a handler.
            std::string prog = value_after_directive(line);
            if (const char *why = shell_program(prog)) {
                warn(std::string("yt-dlp-program: ") + why + ", and the "
                     "link could inject commands into it; keeping " +
                     app->ytdlp_program, ln);
                continue;
            }
            app->ytdlp_program = prog;
            continue;
        }
        if (dir0 == "ca-file") {
#ifdef _WIN32
            warn("ca-file is ignored on Windows: WinHTTP uses the "
                 "Windows certificate store", ln);
#else
            std::string path = expand_tilde(value_after_directive(line));
            if (path.empty()) {
                warn("ca-file needs a path", ln);
                continue;
            }
            // Accepted anyway: the HTTP layer falls back to the system
            // bundle for a missing file and logs it again on fetch,
            // and the file may yet appear (a mounted volume); every
            // reload re-reads it.
            if (!wxFileName::FileExists(wxString::FromUTF8(path)))
                warn("ca-file: no such file: " + path, ln);
            ca_file = path;
#endif
            continue;
        }
        if (dir0 == "yt-dlp-arg") {
            app->ytdlp_args.push_back(value_after_directive(line));
            continue;
        }
        if (dir0 == "default-filter") {
            app->default_filter = value_after_directive(line);
            continue;
        }
        if (dir0 == "max-connections") {
            app->max_connections = atoi(value_after_directive(line).c_str());
            continue;
        }
        if (dir0 == "fetch-timeout") {
            // 0 means "time out immediately" to httplib but "never" to
            // WinHTTP, and atoi gives 0 for any typo, so refuse it
            // rather than pick one. The cap keeps seconds*1000 inside
            // the int and DWORD millisecond fields downstream.
            int n = atoi(value_after_directive(line).c_str());
            if (n < 1) {
                warn("fetch-timeout must be a positive number of seconds", ln);
                continue;
            }
            app->fetch_timeout = n > 86400 ? 86400 : n;
            continue;
        }
        if (dir0 == "max-download-failures") {
            int n = atoi(value_after_directive(line).c_str());
            if (n < 1) n = 1;
            app->max_download_failures = n;
            continue;
        }
        if (dir0 == "log-retention-days") {
            int n = atoi(value_after_directive(line).c_str());
            if (n < 1) n = 1;
            app->log_retention_days = n;
            continue;
        }
        if (dir0 == "inline-images") {
            // Liberal parse of the yes/no family so the directive
            // is forgiving about wording — yes/no, true/false,
            // on/off, 1/0 all accepted; unknown values warn and
            // leave the current setting alone.
            std::string v = value_after_directive(line);
            for (auto &c : v) c = lower(c);
            if (v == "yes" || v == "true"  || v == "on"  || v == "1")
                app->inline_images = true;
            else if (v == "no" || v == "false" || v == "off" || v == "0")
                app->inline_images = false;
            else
                warn("inline-images: expected yes/no", ln);
            continue;
        }
        if (dir0 == "setenv") {
            // `setenv NAME VALUE` — set a process-wide environment
            // variable, applied at config-load time so subprocesses
            // (yt-dlp, curl) inherit it. $-expansion in VALUE makes
            // `setenv PATH /opt/local/bin:$PATH` natural — that
            // line prepends /opt/local/bin to whatever PATH already
            // is, including the macOS Homebrew default we set in
            // OnInit. Multiple lines compose left-to-right (later
            // lines see earlier ones' effects in the env).
            //
            // Each load starts from the launch environment (see
            // env_restore), so reloading neither stacks a
            // self-referential value nor keeps a removed line's.
            //
            // set_env uses SetEnvironmentVariableW on Windows (via
            // wxSetEnv) and setenv(3) with the raw bytes elsewhere;
            // see get_env for why not wxSetEnv everywhere.
            if (tokens.size() < 3) {
                warn("setenv needs a name and a value", ln);
                continue;
            }
            std::string name  = tokens[1];
            std::string value = expand_env(value_after_tokens(line, 2));
            env_remember(name);
            if (!set_env(name, value))
                warn("setenv: could not set " + name, ln);
            continue;
        }

        // --- stanza body (applies to current feed) -----------------
        if (skipping && (dir0 == "title" || dir0 == "tag" ||
                         dir0 == "tag-title" || dir0 == "tag-link")) {
            if (skip_warn_line != SIZE_MAX) {
                warn("ignoring " + dir0 + " and the rest of this stanza "
                     "after the rejected line " +
                     std::to_string(skip_warn_line + 1), ln);
                skip_warn_line = SIZE_MAX;
            }
            continue;
        }
        if (dir0 == "title") {
            if (current < 0) {
                warn("title line with no preceding feed URL", ln);
                continue;
            }
            app->feeds[(size_t)current].user_title = value_after_directive(line);
            continue;
        }
        if (dir0 == "tag") {
            if (current < 0) {
                warn("tag line with no preceding feed URL", ln);
                continue;
            }
            for (size_t i = 1; i < tokens.size(); i++)
                app->feeds[(size_t)current].autotags.push_back(tokens[i]);
            continue;
        }
        if (dir0 == "tag-title" || dir0 == "tag-link") {
            if (tokens.size() < 3) {
                warn(dir0 + " needs a regex and a tag", ln);
                continue;
            }
            TagRule rule;
            rule.field = dir0 == "tag-title" ? TagRule::TITLE : TagRule::LINK;
            rule.tag = tokens.back();
            if (rule.tag[0] == '-' || rule.tag[0] == '+') {
                rule.remove = rule.tag[0] == '-';
                rule.tag.erase(0, 1);
            }
            if (rule.tag.empty()) {
                warn(dir0 + " needs a tag after the regex", ln);
                continue;
            }
            // The tag is the final token, and everything between the
            // directive and the tag is the pattern, spaces included.
            // Split with the same predicate tokenize() used, so the
            // three-token check above guarantees a separator exists.
            std::string pattern = value_after_directive(line);
            size_t sep = pattern.size();
            while (sep > 0 && !is_space(pattern[sep - 1])) --sep;
            while (sep > 0 && is_space(pattern[sep - 1])) --sep;
            pattern.resize(sep);
            std::string error;
            rule.pattern = compile_tag_regex(pattern, log_capture.capture,
                                             error);
            if (!rule.pattern) {
                warn(dir0 + ": " + error, ln);
                continue;
            }
            // Before the first stanza a rule covers every feed.
            if (current < 0)
                app->tag_rules.push_back(std::move(rule));
            else
                app->feeds[(size_t)current].tag_rules.push_back(std::move(rule));
            continue;
        }

        // --- stanza head: URL, or alias invocation ------------------
        std::string url;
        if (is_url(dir0)) {
            // Direct URL. The line shouldn't have trailing tokens but
            // we forgive that (they'd only appear if the user mixes
            // old-style syntax); we just use the URL.
            url = dir0;
        } else {
            auto it = aliases.find(dir0);
            if (it == aliases.end()) {
                warn("unknown directive or alias: " + dir0, ln);
                skipping = true;
                skip_warn_line = ln;
                continue;
            }
            std::string arg = (tokens.size() >= 2)
                                  ? value_after_directive(line)
                                  : std::string();
            url = it->second;
            if (url.find("{}") == std::string::npos) {
                if (!arg.empty())
                    warn("alias " + dir0 + " has no {}; argument ignored",
                         ln);
            } else {
                for (size_t slot = 0;
                     (slot = url.find("{}", slot)) != std::string::npos;
                     slot += arg.size())
                    url.replace(slot, 2, arg);
            }
            if (!is_url(url)) {
                warn("alias " + dir0 + " does not expand to a URL: " + url,
                     ln);
                skipping = true;
                skip_warn_line = ln;
                continue;
            }
            for (char c : url) {
                if (is_space(c)) {
                    warn("alias " + dir0 + " expands to a URL with "
                         "whitespace: " + url, ln);
                    break;
                }
            }
        }
        skipping = false;
        skip_warn_line = SIZE_MAX;

        // A repeated URL continues the earlier stanza. Two Feed objects
        // for one URL would be fetched twice and split their state,
        // since every by-URL lookup stops at the first.
        bool dup = false;
        for (size_t i = 0; i < app->feeds.size(); i++) {
            if (app->feeds[i].url == url) {
                warn("feed listed twice; merging with line above: " + url,
                     ln);
                current = (int)i;
                dup = true;
                break;
            }
        }
        if (dup) continue;

        Feed feed;
        feed.url = std::move(url);
        app->feeds.push_back(std::move(feed));
        current = (int)app->feeds.size() - 1;
    }

#ifndef _WIN32
    http_set_ca_file(ca_file);
#endif
}
