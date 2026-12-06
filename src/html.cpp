#include "elfeed.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <iterator>

// Collapse whitespace and trim (equivalent to elfeed-cleanup)
std::string elfeed_cleanup(const std::string &s)
{
    std::string result;
    result.reserve(s.size());
    bool in_ws = true;
    for (char c : s) {
        if (c == '\f' || c == '\n' || c == '\r' ||
            c == '\t' || c == '\v' || c == ' ') {
            if (!in_ws) {
                result += ' ';
                in_ws = true;
            }
        } else {
            result += c;
            in_ws = false;
        }
    }
    // Trim trailing space
    if (!result.empty() && result.back() == ' ')
        result.pop_back();
    // Trim leading space
    if (!result.empty() && result.front() == ' ')
        result.erase(result.begin());
    return result;
}

// Windows-1252 assigns printable characters where Latin-1 has C1
// controls. Browsers decode both "iso-8859-1" and numeric references
// 128-159 through this table (HTML5), and publishers rely on it for
// curly quotes and dashes. Zero marks the five unassigned bytes,
// which map to themselves.
static const uint16_t cp1252_c1[32] = {
    0x20AC, 0,      0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0,      0x017D, 0,
    0,      0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0,      0x017E, 0x0178,
};

static uint32_t cp1252_to_unicode(uint32_t c)
{
    if (c >= 0x80 && c < 0xA0 && cp1252_c1[c - 0x80])
        return cp1252_c1[c - 0x80];
    return c;
}

static void put_utf8(std::string &out, uint32_t cp)
{
    if ((cp >= 0xD800 && cp < 0xE000) || cp >= 0x110000)
        cp = 0xFFFD;
    if (cp < 0x80) {
        out += (char)cp;
    } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

std::string windows1252_to_utf8(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + s.size() / 8);
    for (unsigned char c : s) put_utf8(out, cp1252_to_unicode(c));
    return out;
}

// Decode one UTF-8 sequence at s[i], strictly: no overlongs, no
// encoded surrogates, nothing past U+10FFFF. Returns the length, or 0
// if the bytes there are not a valid sequence.
static size_t utf8_decode(const std::string &s, size_t i, uint32_t &cp)
{
    unsigned char c = (unsigned char)s[i];
    size_t n;
    uint32_t min;
    if (c < 0x80) { cp = c; return 1; }
    else if ((c & 0xE0) == 0xC0) { n = 2; cp = c & 0x1F; min = 0x80; }
    else if ((c & 0xF0) == 0xE0) { n = 3; cp = c & 0x0F; min = 0x800; }
    else if ((c & 0xF8) == 0xF0) { n = 4; cp = c & 0x07; min = 0x10000; }
    else return 0;
    if (s.size() - i < n) return 0;
    for (size_t k = 1; k < n; k++) {
        unsigned char cc = (unsigned char)s[i + k];
        if ((cc & 0xC0) != 0x80) return 0;
        cp = cp << 6 | (cc & 0x3F);
    }
    if (cp < min || cp >= 0x110000 || (cp >= 0xD800 && cp < 0xE000))
        return 0;
    return n;
}

// Same as utf8_decode, but also accepts a three-byte encoded surrogate
// (as produced by naive UTF-16 conversion: "CESU-8").
static size_t cesu_surrogate(const std::string &s, size_t i, uint32_t &cp)
{
    if (s.size() - i < 3 || (unsigned char)s[i] != 0xED) return 0;
    unsigned char b1 = (unsigned char)s[i + 1];
    unsigned char b2 = (unsigned char)s[i + 2];
    if ((b1 & 0xE0) != 0xA0 || (b2 & 0xC0) != 0x80) return 0;
    cp = 0xD000 | (uint32_t)(b1 & 0x3F) << 6 | (b2 & 0x3F);
    return 3;
}

// Length of the longest valid UTF-8 prefix of s.
static size_t utf8_valid_prefix(const std::string &s)
{
    size_t i = 0;
    for (uint32_t cp; i < s.size(); ) {
        size_t n = utf8_decode(s, i, cp);
        if (!n) break;
        i += n;
    }
    return i;
}

bool utf8_valid(const std::string &s)
{
    return utf8_valid_prefix(s) == s.size();
}

std::string utf8_sanitize(const std::string &s)
{
    // Fast path: almost every string is already valid.
    size_t i = utf8_valid_prefix(s);
    if (i == s.size()) return s;

    std::string out(s, 0, i);
    out.reserve(s.size());
    while (i < s.size()) {
        uint32_t cp, lo;
        size_t n = utf8_decode(s, i, cp);
        if (n) {
            out.append(s, i, n);
            i += n;
        } else if ((n = cesu_surrogate(s, i, cp))) {
            size_t m;
            if (cp < 0xDC00 && (m = cesu_surrogate(s, i + n, lo)) &&
                lo >= 0xDC00) {
                put_utf8(out, 0x10000 + ((cp - 0xD800) << 10) +
                                  (lo - 0xDC00));
                i += n + m;
            } else {
                put_utf8(out, 0xFFFD);
                i += n;
            }
        } else {
            put_utf8(out, 0xFFFD);
            i++;
        }
    }
    return out;
}

// HTML 4 named entities (the full Latin-1, symbol and special sets),
// sorted by strcmp for binary search.
struct NamedEntity { const char *name; uint32_t cp; };
static const NamedEntity named_entities[] = {
    {"AElig", 0xC6}, {"Aacute", 0xC1}, {"Acirc", 0xC2},
    {"Agrave", 0xC0}, {"Alpha", 0x391}, {"Aring", 0xC5},
    {"Atilde", 0xC3}, {"Auml", 0xC4}, {"Beta", 0x392}, {"Ccedil", 0xC7},
    {"Chi", 0x3A7}, {"Dagger", 0x2021}, {"Delta", 0x394}, {"ETH", 0xD0},
    {"Eacute", 0xC9}, {"Ecirc", 0xCA}, {"Egrave", 0xC8},
    {"Epsilon", 0x395}, {"Eta", 0x397}, {"Euml", 0xCB},
    {"Gamma", 0x393}, {"Iacute", 0xCD}, {"Icirc", 0xCE},
    {"Igrave", 0xCC}, {"Iota", 0x399}, {"Iuml", 0xCF}, {"Kappa", 0x39A},
    {"Lambda", 0x39B}, {"Mu", 0x39C}, {"Ntilde", 0xD1}, {"Nu", 0x39D},
    {"OElig", 0x152}, {"Oacute", 0xD3}, {"Ocirc", 0xD4},
    {"Ograve", 0xD2}, {"Omega", 0x3A9}, {"Omicron", 0x39F},
    {"Oslash", 0xD8}, {"Otilde", 0xD5}, {"Ouml", 0xD6}, {"Phi", 0x3A6},
    {"Pi", 0x3A0}, {"Prime", 0x2033}, {"Psi", 0x3A8}, {"Rho", 0x3A1},
    {"Scaron", 0x160}, {"Sigma", 0x3A3}, {"THORN", 0xDE},
    {"Tau", 0x3A4}, {"Theta", 0x398}, {"Uacute", 0xDA}, {"Ucirc", 0xDB},
    {"Ugrave", 0xD9}, {"Upsilon", 0x3A5}, {"Uuml", 0xDC}, {"Xi", 0x39E},
    {"Yacute", 0xDD}, {"Yuml", 0x178}, {"Zeta", 0x396},
    {"aacute", 0xE1}, {"acirc", 0xE2}, {"acute", 0xB4}, {"aelig", 0xE6},
    {"agrave", 0xE0}, {"alefsym", 0x2135}, {"alpha", 0x3B1},
    {"amp", 0x26}, {"and", 0x2227}, {"ang", 0x2220}, {"apos", 0x27},
    {"aring", 0xE5}, {"asymp", 0x2248}, {"atilde", 0xE3},
    {"auml", 0xE4}, {"bdquo", 0x201E}, {"beta", 0x3B2},
    {"brvbar", 0xA6}, {"bull", 0x2022}, {"cap", 0x2229},
    {"ccedil", 0xE7}, {"cedil", 0xB8}, {"cent", 0xA2}, {"chi", 0x3C7},
    {"circ", 0x2C6}, {"clubs", 0x2663}, {"cong", 0x2245},
    {"copy", 0xA9}, {"crarr", 0x21B5}, {"cup", 0x222A},
    {"curren", 0xA4}, {"dArr", 0x21D3}, {"dagger", 0x2020},
    {"darr", 0x2193}, {"deg", 0xB0}, {"delta", 0x3B4},
    {"diams", 0x2666}, {"divide", 0xF7}, {"eacute", 0xE9},
    {"ecirc", 0xEA}, {"egrave", 0xE8}, {"empty", 0x2205},
    {"emsp", 0x2003}, {"ensp", 0x2002}, {"epsilon", 0x3B5},
    {"equiv", 0x2261}, {"eta", 0x3B7}, {"eth", 0xF0}, {"euml", 0xEB},
    {"euro", 0x20AC}, {"exist", 0x2203}, {"fnof", 0x192},
    {"forall", 0x2200}, {"frac12", 0xBD}, {"frac14", 0xBC},
    {"frac34", 0xBE}, {"frasl", 0x2044}, {"gamma", 0x3B3},
    {"ge", 0x2265}, {"gt", 0x3E}, {"hArr", 0x21D4}, {"harr", 0x2194},
    {"hearts", 0x2665}, {"hellip", 0x2026}, {"iacute", 0xED},
    {"icirc", 0xEE}, {"iexcl", 0xA1}, {"igrave", 0xEC},
    {"image", 0x2111}, {"infin", 0x221E}, {"int", 0x222B},
    {"iota", 0x3B9}, {"iquest", 0xBF}, {"isin", 0x2208}, {"iuml", 0xEF},
    {"kappa", 0x3BA}, {"lArr", 0x21D0}, {"lambda", 0x3BB},
    {"lang", 0x2329}, {"laquo", 0xAB}, {"larr", 0x2190},
    {"lceil", 0x2308}, {"ldquo", 0x201C}, {"le", 0x2264},
    {"lfloor", 0x230A}, {"lowast", 0x2217}, {"loz", 0x25CA},
    {"lrm", 0x200E}, {"lsaquo", 0x2039}, {"lsquo", 0x2018},
    {"lt", 0x3C}, {"macr", 0xAF}, {"mdash", 0x2014}, {"micro", 0xB5},
    {"middot", 0xB7}, {"minus", 0x2212}, {"mu", 0x3BC},
    {"nabla", 0x2207}, {"nbsp", 0xA0}, {"ndash", 0x2013},
    {"ne", 0x2260}, {"ni", 0x220B}, {"not", 0xAC}, {"notin", 0x2209},
    {"nsub", 0x2284}, {"ntilde", 0xF1}, {"nu", 0x3BD}, {"oacute", 0xF3},
    {"ocirc", 0xF4}, {"oelig", 0x153}, {"ograve", 0xF2},
    {"oline", 0x203E}, {"omega", 0x3C9}, {"omicron", 0x3BF},
    {"oplus", 0x2295}, {"or", 0x2228}, {"ordf", 0xAA}, {"ordm", 0xBA},
    {"oslash", 0xF8}, {"otilde", 0xF5}, {"otimes", 0x2297},
    {"ouml", 0xF6}, {"para", 0xB6}, {"part", 0x2202},
    {"permil", 0x2030}, {"perp", 0x22A5}, {"phi", 0x3C6}, {"pi", 0x3C0},
    {"piv", 0x3D6}, {"plusmn", 0xB1}, {"pound", 0xA3},
    {"prime", 0x2032}, {"prod", 0x220F}, {"prop", 0x221D},
    {"psi", 0x3C8}, {"quot", 0x22}, {"rArr", 0x21D2}, {"radic", 0x221A},
    {"rang", 0x232A}, {"raquo", 0xBB}, {"rarr", 0x2192},
    {"rceil", 0x2309}, {"rdquo", 0x201D}, {"real", 0x211C},
    {"reg", 0xAE}, {"rfloor", 0x230B}, {"rho", 0x3C1}, {"rlm", 0x200F},
    {"rsaquo", 0x203A}, {"rsquo", 0x2019}, {"sbquo", 0x201A},
    {"scaron", 0x161}, {"sdot", 0x22C5}, {"sect", 0xA7}, {"shy", 0xAD},
    {"sigma", 0x3C3}, {"sigmaf", 0x3C2}, {"sim", 0x223C},
    {"spades", 0x2660}, {"sub", 0x2282}, {"sube", 0x2286},
    {"sum", 0x2211}, {"sup", 0x2283}, {"sup1", 0xB9}, {"sup2", 0xB2},
    {"sup3", 0xB3}, {"supe", 0x2287}, {"szlig", 0xDF}, {"tau", 0x3C4},
    {"there4", 0x2234}, {"theta", 0x3B8}, {"thetasym", 0x3D1},
    {"thinsp", 0x2009}, {"thorn", 0xFE}, {"tilde", 0x2DC},
    {"times", 0xD7}, {"trade", 0x2122}, {"uArr", 0x21D1},
    {"uacute", 0xFA}, {"uarr", 0x2191}, {"ucirc", 0xFB},
    {"ugrave", 0xF9}, {"uml", 0xA8}, {"upsih", 0x3D2},
    {"upsilon", 0x3C5}, {"uuml", 0xFC}, {"weierp", 0x2118},
    {"xi", 0x3BE}, {"yacute", 0xFD}, {"yen", 0xA5}, {"yuml", 0xFF},
    {"zeta", 0x3B6}, {"zwj", 0x200D}, {"zwnj", 0x200C},
};

// Parse a numeric reference body ("#123;" or "#x7B;") starting at
// s[0] == '#'. Returns the length through the ';', or 0 if malformed.
static size_t parse_numeric_ref(const char *s, size_t len, uint32_t &cp)
{
    size_t i = 1;
    int base = 10;
    if (i < len && (s[i] == 'x' || s[i] == 'X')) { base = 16; i++; }
    size_t digits = 0;
    uint64_t v = 0;
    for (; i < len; i++, digits++) {
        int d;
        char c = s[i];
        if (c >= '0' && c <= '9') d = c - '0';
        else if (base == 16 && c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (base == 16 && c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        // Saturate rather than overflow; anything this big is invalid.
        v = v * base + d;
        if (v > 0x10FFFF) v = 0x110000;
    }
    if (!digits || i >= len || s[i] != ';') return 0;
    cp = (uint32_t)v;
    return i + 1;
}

// Decode a single HTML entity, return decoded char count or 0. The
// name is bounded and must end in ';' right away, so a bare '&' in
// sloppy text never swallows everything up to some distant ';', and
// each '&' costs a bounded scan instead of one to the end of input.
static size_t decode_entity(const char *s, size_t len, std::string &out)
{
    if (len < 3 || s[0] != '&') return 0;

    if (s[1] == '#') {
        uint32_t cp;
        size_t n = parse_numeric_ref(s + 1, len - 1, cp);
        if (!n) return 0;
        size_t ent_len = n + 1;
        // UTF-16 tools write astral characters as a pair of surrogate
        // references; join them so the result is one real character
        // rather than two encoded surrogates, which wx (and macOS
        // CFString) reject, blanking the whole string.
        if (cp >= 0xD800 && cp < 0xDC00 && ent_len + 3 < len &&
            s[ent_len] == '&' && s[ent_len + 1] == '#') {
            uint32_t lo;
            size_t m = parse_numeric_ref(s + ent_len + 1,
                                         len - ent_len - 1, lo);
            if (m && lo >= 0xDC00 && lo < 0xE000) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                ent_len += m + 1;
            }
        }
        if (cp == 0) cp = 0xFFFD;
        put_utf8(out, cp1252_to_unicode(cp));
        return ent_len;
    }

    size_t n = 1;
    while (n < len && n <= 32 && std::isalnum((unsigned char)s[n])) n++;
    if (n == 1 || n >= len || s[n] != ';') return 0;
    size_t ent_len = n + 1;

    std::string name(s + 1, n - 1);
    auto end = std::end(named_entities);
    auto it = std::lower_bound(std::begin(named_entities), end, name,
        [](const NamedEntity &e, const std::string &k) {
            return std::strcmp(e.name, k.c_str()) < 0;
        });
    if (it == end || name != it->name) {
        // Unknown entity: pass through
        out.append(s, ent_len);
        return ent_len;
    }
    // Titles are run through elfeed_cleanup, which collapses only
    // ASCII whitespace; a real U+00A0 would survive as a hard gap.
    if (it->cp == 0xA0) out += ' ';
    else put_utf8(out, it->cp);
    return ent_len;
}

// Elements that break a line or start a block when rendered. A tag
// must leave a space behind only for these: "a<br>b" reads as two
// words, but "H<sub>2</sub>O" and "<b>W</b>ord" must not split.
static bool is_breaking_tag(const std::string &name)
{
    static const char *const names[] = {
        "address", "article", "aside", "blockquote", "br", "caption",
        "dd", "div", "dl", "dt", "figcaption", "figure", "footer",
        "h1", "h2", "h3", "h4", "h5", "h6", "header", "hr", "li",
        "main", "nav", "ol", "p", "pre", "section", "table", "td",
        "th", "tr", "ul",
    };
    for (const char *n : names)
        if (name == n) return true;
    return false;
}

// Case-insensitive search for an ASCII `needle` (lowercase) in s at
// or after `from`.
static size_t ifind(const std::string &s, const char *needle, size_t from)
{
    size_t n = std::strlen(needle);
    for (size_t i = from; i + n <= s.size(); i++) {
        size_t k = 0;
        while (k < n && std::tolower((unsigned char)s[i + k]) == needle[k])
            k++;
        if (k == n) return i;
    }
    return std::string::npos;
}

// Shared by html_strip and html_index_text. `index` also drops what a
// browser never shows as text: comments, which may hold '>', and the
// bodies of <script> and <style>, whose code would otherwise become
// search words. Titles go through html_strip, where neither occurs in
// practice and a literal "<script>" in a title is worth keeping.
static std::string strip(const std::string &html, bool index)
{
    std::string result;
    result.reserve(html.size());

    // Position of the next '>', cached so a run of '<' with no '>'
    // after it doesn't rescan the tail once per '<'.
    size_t next_gt = 0;
    bool gt_valid = false;
    size_t i = 0;
    while (i < html.size()) {
        char c = html[i];
        // Callers pass decoded text, so "I &lt;3 Rust" arrives with a
        // bare '<'. Only what could open a tag in a browser starts
        // one; anything else, or a '<' never closed, is literal text.
        unsigned char n = i + 1 < html.size() ? html[i + 1] : 0;
        if (c == '<' && (std::isalpha(n) || n == '/' || n == '!' ||
                         n == '?')) {
            if (index && html.compare(i, 4, "<!--") == 0) {
                size_t end = html.find("-->", i + 4);
                i = end == std::string::npos ? html.size() : end + 3;
                continue;
            }
            if (!gt_valid || (next_gt != std::string::npos && next_gt <= i)) {
                next_gt = html.find('>', i);
                gt_valid = true;
            }
            if (next_gt == std::string::npos) {
                result += c;
                i++;
                continue;
            }
            size_t p = i + 1;
            bool closing = html[p] == '/';
            if (closing) p++;
            std::string name;
            while (p < next_gt && std::isalnum((unsigned char)html[p]))
                name += (char)std::tolower((unsigned char)html[p++]);
            if (is_breaking_tag(name)) result += ' ';
            bool self_closing = html[next_gt - 1] == '/';
            i = next_gt + 1;
            if (index && !closing && !self_closing &&
                (name == "script" || name == "style")) {
                // An unterminated element hides the rest, as it would
                // in a browser.
                size_t end = ifind(html, name == "script" ? "</script"
                                                          : "</style", i);
                i = end == std::string::npos ? html.size() : end;
            }
        } else if (c == '&') {
            size_t consumed = decode_entity(html.data() + i,
                                            html.size() - i, result);
            if (consumed > 0)
                i += consumed;
            else {
                result += c;
                i++;
            }
        } else {
            result += c;
            i++;
        }
    }

    return result;
}

// Strip HTML tags and decode entities
std::string html_strip(const std::string &html)
{
    return strip(html, false);
}

std::string html_index_text(const std::string &html)
{
    return strip(html, true);
}
