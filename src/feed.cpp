#include "elfeed.hpp"
#include "util.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <regex>
#include <string_view>

#include <pugixml.hpp>

// --- URL parsing helpers ---

// Extract protocol from URL (e.g. "https" from "https://example.com/feed")
static std::string url_protocol(const std::string &url)
{
    auto pos = url.find("://");
    if (pos != std::string::npos)
        return url.substr(0, pos);
    return {};
}

// Host of a URL, for the entry namespace. The authority ends at the
// first '/' only, as it always has: ending it at '?' too would be
// more correct, but would change the namespace, and so the identity
// of every entry, of a feed like "https://example.com?format=atom".
static std::string url_host(const std::string &url)
{
    auto start = url.find("://");
    if (start == std::string::npos) return url;
    start += 3;
    auto end = url.find('/', start);
    if (end == std::string::npos) end = url.size();
    // Userinfo ("user:token@host") is not the host. An '@' after a
    // '?' or '#' is data, not a userinfo delimiter.
    auto stop = std::min(end, url.find_first_of("?#", start));
    auto at = std::string_view(url).substr(start, stop - start).rfind('@');
    if (at != std::string_view::npos) start += at + 1;
    // An IPv6 literal is full of colons; keep it whole, brackets
    // included, or every such host shares the namespace "[".
    if (start < end && url[start] == '[') {
        auto close = url.find(']', start);
        if (close != std::string::npos && close < end)
            return url.substr(start, close - start + 1);
    }
    // Strip port
    auto colon = url.find(':', start);
    if (colon != std::string::npos && colon < end) end = colon;
    return url.substr(start, end - start);
}

// RFC 3986 §5.2.4 - Remove dot segments. Walks the input with a
// view: re-copying the remainder at every segment was quadratic, and
// a feed controls these paths. Where the RFC rewrites a prefix to
// "/" (rules B and C), advancing to the prefix's last '/' does the
// same without a copy.
static std::string remove_dot_segments(const std::string &input)
{
    std::string out;
    std::string_view s = input;
    auto pop_segment = [&out] {
        auto pos = out.rfind('/');
        if (pos != std::string::npos) out.erase(pos);
    };
    while (!s.empty()) {
        // A: ../  or ./
        if (s.starts_with("../")) { s.remove_prefix(3); continue; }
        if (s.starts_with("./"))  { s.remove_prefix(2); continue; }
        // B: /./  or /.
        if (s.starts_with("/./")) { s.remove_prefix(2); continue; }
        if (s == "/.")            { out += '/'; break; }
        // C: /../ or /..
        if (s.starts_with("/../")) {
            s.remove_prefix(3);
            pop_segment();
            continue;
        }
        if (s == "/..") {
            pop_segment();
            out += '/';
            break;
        }
        // D: . or ..
        if (s == "." || s == "..") break;
        // E: move first path segment to output
        size_t seg_end = s.find('/', s[0] == '/' ? 1 : 0);
        if (seg_end == std::string_view::npos) seg_end = s.size();
        out.append(s.substr(0, seg_end));
        s.remove_prefix(seg_end);
    }
    return out;
}

// Resolve a potentially relative URL against a base URL
// `scheme:`-prefixed? An absolute URI reference per RFC 3986 —
// starts with an alpha, then alpha/digit/+/-/., then ':'. Catches
// http:, https:, data:, mailto:, javascript:, file:, etc. without
// needing each listed explicitly.
static bool has_uri_scheme(const std::string &s)
{
    if (s.empty() || !std::isalpha((unsigned char)s[0])) return false;
    for (size_t i = 1; i < s.size(); i++) {
        char c = s[i];
        if (c == ':') return i > 0;
        if (!(std::isalnum((unsigned char)c) ||
              c == '+' || c == '-' || c == '.'))
            return false;
    }
    return false;
}

// Path, query and fragment of a URI reference. "x?" has an empty
// query, which RFC 3986 distinguishes from none.
struct UriTail {
    std::string_view path, query, fragment;
    bool has_query = false, has_fragment = false;
};

static UriTail split_uri_tail(std::string_view s)
{
    UriTail t;
    auto hash = s.find('#');
    if (hash != std::string_view::npos) {
        t.fragment = s.substr(hash + 1);
        t.has_fragment = true;
        s = s.substr(0, hash);
    }
    auto q = s.find('?');
    if (q != std::string_view::npos) {
        t.query = s.substr(q + 1);
        t.has_query = true;
        s = s.substr(0, q);
    }
    t.path = s;
    return t;
}

// RFC 3986 §5.2.2. Query and fragment are split off both base and
// reference first: treating them as path let a '/' in the base's
// query pick the merge directory, and dot segments inside a query
// got collapsed.
static std::string resolve_url(const std::string &base, const std::string &ref)
{
    if (ref.empty()) return base;
    // Already absolute? Covers http(s)://host/path and also
    // schemeless-but-absolute forms like data:..., mailto:...,
    // javascript:..., which don't have the '//'.
    if (has_uri_scheme(ref)) return ref;
    // Nothing to resolve against; gluing the pieces together anyway
    // would produce ":///path".
    auto scheme_end = base.find("://");
    if (scheme_end == std::string::npos) return ref;
    std::string scheme = base.substr(0, scheme_end);
    // Protocol-relative?
    if (ref.size() >= 2 && ref[0] == '/' && ref[1] == '/') {
        return scheme + ":" + ref;
    }

    size_t auth_start = scheme_end + 3;
    size_t auth_end = base.find_first_of("/?#", auth_start);
    if (auth_end == std::string::npos) auth_end = base.size();
    std::string_view base_sv = base;
    UriTail b = split_uri_tail(base_sv.substr(auth_end));
    UriTail r = split_uri_tail(ref);

    std::string path;
    std::string_view query = r.query;
    bool has_query = r.has_query;
    if (r.path.empty()) {
        // "?page=2" or "#top": same document, so the base path stays,
        // and its query too unless the reference brings one.
        path = b.path;
        if (!has_query) {
            query = b.query;
            has_query = b.has_query;
        }
    } else if (r.path[0] == '/') {
        path = remove_dot_segments(std::string(r.path));
    } else {
        auto last_slash = b.path.rfind('/');
        std::string merged;
        if (last_slash != std::string_view::npos)
            merged = std::string(b.path.substr(0, last_slash + 1));
        else
            merged = "/";
        merged += r.path;
        path = remove_dot_segments(merged);
    }

    std::string out = scheme + "://";
    out += base_sv.substr(auth_start, auth_end - auth_start);
    out += path;
    if (has_query) {
        out += '?';
        out += query;
    }
    if (r.has_fragment) {
        out += '#';
        out += r.fragment;
    }
    return out;
}

static std::string trim_ws(std::string_view s)
{
    auto ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
    };
    while (!s.empty() && ws(s.front())) s.remove_prefix(1);
    while (!s.empty() && ws(s.back())) s.remove_suffix(1);
    return std::string(s);
}

// Upper bound on an xml:base, and on a base after resolution. Each
// relative URL in an entry gets the whole base spliced in, so a
// hostile 100 KB base turned a 200 KB feed into 1 GB of content.
// Real bases are short URLs.
static constexpr size_t max_base_len = 2048;

// Resolve an xml:base attribute value against the base in scope,
// ignoring it when absent or absurdly long.
static std::string resolve_base(const std::string &base,
                                const std::string &attr)
{
    std::string ref = trim_ws(attr);
    if (ref.empty() || ref.size() > max_base_len) return base;
    std::string resolved = resolve_url(base, ref);
    return resolved.size() > max_base_len ? base : resolved;
}

static bool is_html_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static bool ci_equal(std::string_view a, const char *b)
{
    if (a.size() != std::strlen(b)) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (std::tolower((unsigned char)a[i]) != b[i]) return false;
    return true;
}

// Copy the start tag at html[i] (just past its '<') to `out`, with
// its first src and href resolved against `base`. Attributes are
// walked as a browser tokenizes them, so a '>' inside a quoted value
// doesn't end the tag and "src = x" inside another value isn't taken
// for the attribute. Returns the index past the tag, or npos when
// the tag never ends, in which case `out` is left alone.
static size_t rewrite_start_tag(const std::string &html, size_t i,
                                const std::string &base, std::string &out)
{
    size_t start = i - 1;
    size_t p = i;
    while (p < html.size() && !is_html_space(html[p]) &&
           html[p] != '/' && html[p] != '>')
        p++;
    std::string tag(html, start, p - start);
    bool seen_src = false, seen_href = false;
    for (;;) {
        size_t ws = p;
        while (p < html.size() && (is_html_space(html[p]) || html[p] == '/'))
            p++;
        if (p >= html.size()) return std::string::npos;
        if (html[p] == '>') {
            tag.append(html, ws, p - ws + 1);
            out += tag;
            return p + 1;
        }
        size_t name_start = p;
        while (p < html.size() && !is_html_space(html[p]) &&
               html[p] != '/' && html[p] != '>' &&
               (html[p] != '=' || p == name_start))
            p++;
        std::string_view name(html.data() + name_start, p - name_start);
        size_t q = p;
        while (q < html.size() && is_html_space(html[q])) q++;
        if (q >= html.size() || html[q] != '=') {
            tag.append(html, ws, p - ws);
            continue;
        }
        q++;
        while (q < html.size() && is_html_space(html[q])) q++;
        if (q >= html.size()) return std::string::npos;
        size_t vs, ve, after;
        if (html[q] == '"' || html[q] == '\'') {
            vs = q + 1;
            ve = html.find(html[q], vs);
            if (ve == std::string::npos) return std::string::npos;
            after = ve + 1;
        } else {
            vs = q;
            ve = vs;
            while (ve < html.size() && !is_html_space(html[ve]) &&
                   html[ve] != '>')
                ve++;
            after = ve;
        }
        // Browsers use the first of a repeated attribute.
        bool *seen = nullptr;
        if (ci_equal(name, "src")) seen = &seen_src;
        else if (ci_equal(name, "href")) seen = &seen_href;
        tag.append(html, ws, vs - ws);
        std::string val(html, vs, ve - vs);
        // Browsers ignore padding in URL attributes. Left in, a leading
        // space hides the scheme and the absolute URL gets appended to
        // the base directory. A same-page "#fn1" stays as it is: made
        // absolute it names the feed document, not the article, and
        // the preview handles bare fragments itself.
        std::string ref = trim_ws(val);
        if (seen && !*seen && !ref.empty() && ref[0] != '#')
            tag += resolve_url(base, ref);
        else
            tag += val;
        if (seen) *seen = true;
        tag.append(html, ve, after - ve);
        p = after;
    }
}

// Rewrite every <tag attr="..."> inside the HTML body so that
// relative URLs on `src` and `href` attributes become absolute,
// resolved against `base`. Feeds commonly include HTML content
// whose author wrote `<img src="/images/foo.png">` assuming the
// reader would know the feed's origin — classic Elfeed does this
// too. Left alone: URLs that already have a scheme (http, https,
// data, mailto, javascript, …) so absolute refs pass through
// untouched.
static std::string rewrite_relative_urls_in_html(
    const std::string &html, const std::string &base)
{
    if (base.empty() || html.empty()) return html;
    std::string out;
    out.reserve(html.size());
    // Even with the base capped, many relative URLs each grow by the
    // base length. Past this budget the remaining URLs stay relative:
    // ordinary content grows by far less than its own size.
    size_t budget = 2 * html.size() + 32768;
    size_t i = 0;
    while (i < html.size()) {
        // Only a start tag can carry src or href; end tags, comments
        // and stray '<' are copied through as text.
        if (html[i] != '<' || i + 1 >= html.size() ||
            !std::isalpha((unsigned char)html[i + 1])) {
            out += html[i++];
            continue;
        }
        size_t next = out.size() > budget
            ? std::string::npos
            : rewrite_start_tag(html, i + 1, base, out);
        if (next == std::string::npos) {
            out.append(html, i, std::string::npos);
            break;
        }
        i = next;
    }
    return out;
}

// Prepend protocol to protocol-relative URL
static std::string fixup_protocol(const std::string &protocol,
                                  const std::string &url)
{
    if (!protocol.empty() && url.size() >= 3 &&
        url[0] == '/' && url[1] == '/' && url[2] != '/') {
        return protocol + ":" + url;
    }
    return url;
}

// An absolute or protocol-relative web URL. An RSS guid stands in for
// a missing <link> only if it is one: opaque guids (UUIDs, tag: URIs,
// bare numbers) otherwise became the link that Open in Browser, Copy
// Link and yt-dlp are handed.
static bool is_web_url(const std::string &s)
{
    std::string head = s.substr(0, 8);
    for (auto &c : head) c = (char)std::tolower((unsigned char)c);
    return head.starts_with("http://") || head.starts_with("https://") ||
           (s.size() >= 3 && s[0] == '/' && s[1] == '/' && s[2] != '/');
}

// Compute namespace from URL (hostname)
std::string url_to_namespace(const std::string &url)
{
    std::string host = url_host(url);
    return host.empty() ? url : host;
}

// --- XML helpers ---

// Strip namespace prefix from tag name: "ns:tag" -> "tag"
static std::string strip_ns(const char *name)
{
    const char *colon = strrchr(name, ':');
    return colon ? std::string(colon + 1) : std::string(name);
}

static bool is_xml_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// Text of one element: all its PCDATA and CDATA children joined, not
// just the first (pugixml's child_value), so "a<![CDATA[b]]>" is "ab".
// Whitespace-only PCDATA is skipped: the document keeps those nodes
// for XHTML content (see parse_feed), but everywhere else they are
// indentation around a CDATA section and must not change titles,
// ids or the content hashed into fallback ids.
static std::string node_text(pugi::xml_node node)
{
    std::string result;
    for (auto child : node.children()) {
        if (child.type() == pugi::node_cdata) {
            result += child.value();
        } else if (child.type() == pugi::node_pcdata) {
            const char *v = child.value();
            const char *p = v;
            while (*p && is_xml_space(*p)) p++;
            if (*p) result += v;
        }
    }
    return result;
}

// Namespace URI of an element: the nearest xmlns (or xmlns:prefix)
// declaration in scope. An undeclared prefix stands for itself, so
// it still differs from every declared namespace.
static std::string node_ns(pugi::xml_node node)
{
    const char *name = node.name();
    const char *colon = strrchr(name, ':');
    std::string decl = colon ? "xmlns:" + std::string(name, colon) : "xmlns";
    for (auto n = node; n.type() == pugi::node_element; n = n.parent()) {
        auto a = n.attribute(decl.c_str());
        if (a) return a.value();
    }
    return colon ? decl : std::string();
}

// Extension elements whose local names collide with core ones that
// matter: media:content, media:description and media:title shadow
// the real content, description and title, and atom:link in RSS
// shadows <link>. Elements from other foreign namespaces (dc:date,
// content:encoded, itunes:author) are still found by local name.
static bool is_shadowing_ns(const std::string &ns)
{
    return ns == "http://search.yahoo.com/mrss/" ||
           ns == "http://search.yahoo.com/mrss" ||
           ns == "http://www.w3.org/2005/Atom";
}

// Child elements named `tag` (namespace-stripped). Prefixes are the
// publisher's choice, so namespaces are compared by URI: children in
// the parent's own namespace win; failing those, any match outside
// the shadowing namespaces. RSS 1.0 needs the fallback, since its
// items live in a different namespace from the rdf:RDF root.
static std::vector<pugi::xml_node> find_children(pugi::xml_node node,
                                                  const char *tag)
{
    std::vector<pugi::xml_node> same, other;
    std::string parent_ns;
    bool have_parent_ns = false;
    for (auto child : node.children()) {
        if (child.type() != pugi::node_element ||
            strip_ns(child.name()) != tag)
            continue;
        if (!have_parent_ns) {
            parent_ns = node_ns(node);
            have_parent_ns = true;
        }
        std::string ns = node_ns(child);
        if (ns == parent_ns)
            same.push_back(child);
        else if (same.empty() && !is_shadowing_ns(ns))
            other.push_back(child);
    }
    return same.empty() ? other : same;
}

// Find first child element with given tag, as find_children
static pugi::xml_node find_child(pugi::xml_node node, const char *tag)
{
    std::string parent_ns;
    bool have_parent_ns = false;
    pugi::xml_node fallback;
    for (auto child : node.children()) {
        if (child.type() != pugi::node_element ||
            strip_ns(child.name()) != tag)
            continue;
        if (!have_parent_ns) {
            parent_ns = node_ns(node);
            have_parent_ns = true;
        }
        std::string ns = node_ns(child);
        if (ns == parent_ns) return child;
        if (!fallback && !is_shadowing_ns(ns)) fallback = child;
    }
    return fallback;
}

// Get text content of first matching child element (namespace-stripped)
static std::string child_text(pugi::xml_node node, const char *tag)
{
    return node_text(find_child(node, tag));
}

// Get attribute value from node (namespace-stripped attribute search)
static std::string attr_val(pugi::xml_node node, const char *attr_name)
{
    // Try direct first
    auto a = node.attribute(attr_name);
    if (a) return a.value();
    // Try namespace-stripped
    for (auto a2 : node.attributes()) {
        if (strip_ns(a2.name()) == attr_name)
            return a2.value();
    }
    return {};
}

// pugixml has already decoded entities in text and attribute values,
// so re-escape them or "&lt;stdio.h&gt;" becomes a tag the renderer
// swallows. Quotes are escaped because attributes are written
// single-quoted, and '>' because the URL rewriter and image cache cut
// tags at the first '>'.
//
// In attributes, '&' is escaped only where it would otherwise read as
// a reference ("&lt;", "&#60;"). The image cache takes src values
// verbatim, without decoding entities, so "?w=1&amp;h=2" would be
// fetched as written; a bare '&' in a query string must stay bare.
static bool looks_like_reference(const char *s)
{
    const char *p = s + 1;
    while (std::isalnum((unsigned char)*p) || *p == '#') p++;
    return p > s + 1 && *p == ';';
}

static void append_escaped(std::string &out, const char *s, bool attr)
{
    for (; *s; s++) {
        switch (*s) {
        case '&':
            if (!attr || looks_like_reference(s)) out += "&amp;";
            else out += '&';
            break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '\'':
            if (attr) out += "&#39;";
            else out += '\'';
            break;
        default: out += *s;
        }
    }
}

// Text of a whole subtree, walked iteratively because it only runs on
// subtrees too deep to recurse into.
static void append_subtree_text(pugi::xml_node root, std::string &out)
{
    auto n = root.first_child();
    while (n) {
        if (n.type() == pugi::node_pcdata || n.type() == pugi::node_cdata)
            append_escaped(out, n.value(), false);
        if (n.first_child()) {
            n = n.first_child();
            continue;
        }
        while (n != root && !n.next_sibling()) n = n.parent();
        if (n == root) break;
        n = n.next_sibling();
    }
}

// Deeper markup than this is flattened to its text. pugixml builds
// arbitrarily deep trees without complaint, and both this function
// and wxHtml's parser recurse per level on the UI thread, so a
// hostile feed nesting tens of thousands of <b> would overflow the
// stack. Real content is a few dozen levels at most.
static constexpr int max_unparse_depth = 256;

// Serialize XML node back to string (for XHTML content)
static void xml_unparse(pugi::xml_node node, std::string &out, int depth = 0)
{
    if (node.type() == pugi::node_pcdata || node.type() == pugi::node_cdata) {
        append_escaped(out, node.value(), false);
        return;
    }
    if (node.type() != pugi::node_element) return;
    if (depth >= max_unparse_depth) {
        append_subtree_text(node, out);
        return;
    }

    // RFC 4287 allows prefixed XHTML (<xhtml:p>), but wxHtml and the
    // image cache only know bare tag names. Other namespaces keep
    // their prefix so svg:title doesn't turn into an HTML title.
    const char *name = node.name();
    const char *colon = strrchr(name, ':');
    if (colon && node_ns(node) == "http://www.w3.org/1999/xhtml")
        name = colon + 1;

    out += '<';
    out += name;
    for (auto a : node.attributes()) {
        // Namespace declarations mean nothing to the renderer.
        const char *an = a.name();
        if (!strcmp(an, "xmlns") || !strncmp(an, "xmlns:", 6)) continue;
        out += ' ';
        out += an;
        out += "='";
        append_escaped(out, a.value(), true);
        out += '\'';
    }
    if (!node.first_child()) {
        out += "/>";
        return;
    }
    out += '>';
    for (auto child : node.children())
        xml_unparse(child, out, depth + 1);
    out += "</";
    out += name;
    out += '>';
}

// --- Date parsing ---

// Parse any date string, return epoch seconds or 0
static double parse_date(const std::string &s)
{
    if (s.empty()) return 0;
    double d = parse_iso8601(s);
    if (d > 0) return d;
    d = parse_rfc822(s);
    if (d > 0) return d;
    return 0;
}

// SHA1 hash (simple implementation for ID generation)
// We only need this for fallback ID generation
#include <sstream>
#include <iomanip>

static uint32_t sha1_rotl(uint32_t x, int n)
{
    return (x << n) | (x >> (32 - n));
}

static std::string sha1_hex(const std::string &input)
{
    uint32_t h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE;
    uint32_t h3 = 0x10325476, h4 = 0xC3D2E1F0;

    // Pre-processing: pad message
    std::string msg = input;
    uint64_t orig_bits = msg.size() * 8;
    msg += (char)0x80;
    while (msg.size() % 64 != 56)
        msg += (char)0x00;
    for (int i = 7; i >= 0; i--)
        msg += (char)((orig_bits >> (i * 8)) & 0xFF);

    // Process each 512-bit chunk
    for (size_t chunk = 0; chunk < msg.size(); chunk += 64) {
        uint32_t w[80];
        for (size_t i = 0; i < 16; i++) {
            w[i] = ((uint32_t)(uint8_t)msg[chunk + i*4] << 24) |
                    ((uint32_t)(uint8_t)msg[chunk + i*4+1] << 16) |
                    ((uint32_t)(uint8_t)msg[chunk + i*4+2] << 8) |
                    ((uint32_t)(uint8_t)msg[chunk + i*4+3]);
        }
        for (size_t i = 16; i < 80; i++)
            w[i] = sha1_rotl(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);

        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (size_t i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;          k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else              { f = b ^ c ^ d;          k = 0xCA62C1D6; }
            uint32_t temp = sha1_rotl(a, 5) + f + e + k + w[i];
            e = d; d = c; c = sha1_rotl(b, 30); b = a; a = temp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }

    char hex[41];
    snprintf(hex, sizeof(hex), "%08x%08x%08x%08x%08x", h0, h1, h2, h3, h4);
    return hex;
}

// Fallback id for an entry with no id or link. Content-less items
// (a status feed's "Deployed build 511", valid RSS) used to hash the
// clock, which gave them a new id every fetch and one shared id
// within a fetch. Hash the title and raw date string instead: stable,
// unlike e.date, which falls back to the current time.
static std::string generate_id(const std::string &content,
                               const std::string &title,
                               const std::string &date)
{
    if (content.empty()) {
        return "urn:sha1:" + sha1_hex(title + '\n' + date);
    }
    return "urn:sha1:" + sha1_hex(content);
}

// Entries kept from one parse. A 150 KB gzip response can inflate to
// millions of empty <item/>, each becoming an Entry and a DB upsert
// on the UI thread. Real feeds carry tens, archives a few thousand.
static constexpr size_t max_entries = 10000;

// --- Atom parsing ---

static std::string atom_node_content(pugi::xml_node content_node)
{
    std::string type = attr_val(content_node, "type");
    if (type == "xhtml") {
        // Unparse child elements back to markup
        std::string result;
        for (auto child : content_node.children())
            xml_unparse(child, result);
        return result;
    }

    // Text content is stored as the text itself, with no content_type,
    // and the preview escapes it at render time. That also covers rows
    // stored before the preview knew the difference.
    return node_text(content_node);
}

// Body of an entry, and through `used` the element it came from.
// Like classic Elfeed, fall back to the summary when <content> yields
// nothing, as with out-of-line <content src="..."/>, for which RFC
// 4287 says a summary should be present.
static std::string atom_content(pugi::xml_node entry, pugi::xml_node &used)
{
    for (const char *tag : {"content", "summary"}) {
        auto node = find_child(entry, tag);
        if (!node) continue;
        std::string text = atom_node_content(node);
        if (!text.empty()) {
            used = node;
            return text;
        }
    }
    used = {};
    return {};
}

static std::string atom_text_construct(pugi::xml_node node,
                                       const char *tag)
{
    auto text_node = find_child(node, tag);
    if (!text_node) return {};

    std::string type = attr_val(text_node, "type");
    if (type.empty() || type == "text")
        return node_text(text_node);

    if (type == "html")
        return html_strip(node_text(text_node));

    if (type == "xhtml") {
        std::string result;
        for (auto child : text_node.children())
            xml_unparse(child, result);
        return html_strip(result);
    }

    // Unknown Atom text construct types are non-conforming; defaulting
    // to text preserves data instead of guessing it is markup.
    return node_text(text_node);
}

static std::vector<Author> atom_authors(pugi::xml_node node)
{
    std::vector<Author> result;
    for (auto child : find_children(node, "author")) {
        Author a;
        a.name = elfeed_cleanup(child_text(child, "name"));
        a.email = elfeed_cleanup(child_text(child, "email"));
        a.uri = elfeed_cleanup(child_text(child, "uri"));
        if (!a.name.empty() || !a.email.empty())
            result.push_back(std::move(a));
    }
    // Dublin Core creator fallback
    for (auto child : node.children()) {
        if (strip_ns(child.name()) == "creator") {
            Author a;
            a.name = elfeed_cleanup(node_text(child));
            if (!a.name.empty()) result.push_back(std::move(a));
        }
    }
    return result;
}

// `url` is the configured feed URL, which keys entry identity
// (feed_url, namespace, and every id fallback). `base` is where the
// body really came from, the final URL after redirects, and relative
// links and content URLs resolve against it.
static void parse_atom(const std::string &url, const std::string &base,
                       pugi::xml_node root, FeedParseResult &result)
{
    auto feed_node = root;
    if (strip_ns(root.name()) != "feed") {
        feed_node = find_child(root, "feed");
        if (!feed_node) feed_node = root;
    }

    result.feed_title = elfeed_cleanup(atom_text_construct(feed_node, "title"));

    auto feed_authors = atom_authors(feed_node);
    if (!feed_authors.empty())
        result.feed_author = feed_authors[0].name;

    std::string protocol = url_protocol(base);
    std::string ns = url_to_namespace(url);
    // A relative feed-level xml:base is relative to the document URL.
    std::string feed_base_attr = attr_val(feed_node, "base");
    std::string xml_base = resolve_base(base, feed_base_attr);

    for (auto entry_node : find_children(feed_node, "entry")) {
        if (result.entries.size() >= max_entries) {
            result.truncated = true;
            break;
        }
        Entry e;
        e.feed_url = url;
        e.namespace_ = ns;

        e.title = elfeed_cleanup(atom_text_construct(entry_node, "title"));

        // xml:base for this entry
        std::string entry_base =
            resolve_base(xml_base, attr_val(entry_node, "base"));

        // Link: prefer rel="alternate", fall back to any link href
        std::string link, any_link;
        for (auto link_node : find_children(entry_node, "link")) {
            std::string rel = attr_val(link_node, "rel");
            std::string href = trim_ws(attr_val(link_node, "href"));
            if (href.empty()) continue;
            if (any_link.empty()) any_link = href;
            if (rel.empty() || rel == "alternate") {
                link = href;
                break;
            }
        }
        if (link.empty()) link = any_link;
        std::string link_ref = link;
        // With no link at all, resolving "" would yield the base, i.e.
        // the feed URL, which then became the id of every such entry.
        if (!link.empty())
            link = fixup_protocol(protocol, resolve_url(entry_base, link));
        e.link = elfeed_cleanup(link);

        // Date: published > updated > date > modified > issued
        std::string date_str = child_text(entry_node, "published");
        if (date_str.empty()) date_str = child_text(entry_node, "updated");
        if (date_str.empty()) date_str = child_text(entry_node, "date");
        if (date_str.empty()) date_str = child_text(entry_node, "modified");
        if (date_str.empty()) date_str = child_text(entry_node, "issued");
        e.date = parse_date(date_str);
        if (e.date <= 0) e.date = (double)time(nullptr);

        // RFC 4287 §4.2.1: an entry without authors has the feed's.
        e.authors = atom_authors(entry_node);
        if (e.authors.empty()) e.authors = feed_authors;

        pugi::xml_node content_node;
        std::string content = atom_content(entry_node, content_node);
        // RFC 4287 lets the content element carry its own xml:base.
        std::string content_base = entry_base;
        if (content_node)
            content_base = resolve_base(entry_base,
                                        attr_val(content_node, "base"));
        // "html", "xhtml" and MIME types like "text/html" are markup.
        // Anything else is text (RFC 4287's default when type is
        // absent), where "src=" is just characters and not a URL.
        bool is_html = content_node &&
            attr_val(content_node, "type").find("html") != std::string::npos;
        if (is_html) e.content_type = "html";
        e.content = is_html
            ? rewrite_relative_urls_in_html(content, content_base)
            : content;

        // ID: id > link > sha1(content). The fallbacks were always
        // computed against the configured URL; after a redirect,
        // compute them that way still, or every id-less entry of the
        // feed would come back as a new, unread duplicate.
        std::string id_str = child_text(entry_node, "id");
        if (id_str.empty() && base != url) {
            std::string old_base = resolve_base(
                resolve_base(url, feed_base_attr),
                attr_val(entry_node, "base"));
            if (!link.empty()) {
                id_str = elfeed_cleanup(fixup_protocol(
                    url_protocol(url), resolve_url(old_base, link_ref)));
            } else {
                if (content_node)
                    old_base = resolve_base(old_base,
                                            attr_val(content_node, "base"));
                id_str = generate_id(
                    is_html ? rewrite_relative_urls_in_html(content, old_base)
                            : content,
                    e.title, date_str);
            }
        }
        if (id_str.empty()) id_str = e.link;
        if (id_str.empty()) id_str = generate_id(e.content, e.title, date_str);
        e.id = elfeed_cleanup(id_str);

        // Tags: start with "unread"
        e.tags.push_back("unread");

        // Enclosures: <link rel="enclosure">
        for (auto link_node : find_children(entry_node, "link")) {
            if (attr_val(link_node, "rel") == "enclosure") {
                Enclosure enc;
                // Downloads need an absolute URL; resolve as for links.
                enc.url = trim_ws(attr_val(link_node, "href"));
                if (!enc.url.empty())
                    enc.url = resolve_url(entry_base, enc.url);
                enc.type = attr_val(link_node, "type");
                std::string len = attr_val(link_node, "length");
                if (!len.empty()) enc.length = std::strtoll(len.c_str(), nullptr, 10);
                if (!enc.url.empty())
                    e.enclosures.push_back(std::move(enc));
            }
        }

        result.entries.push_back(std::move(e));
    }
}

// --- RSS 2.0 parsing ---

static std::vector<Author> rss_author(const std::string &author_str)
{
    std::vector<Author> result;
    std::string clean = elfeed_cleanup(author_str);
    if (clean.empty()) return result;

    // RSS format: "email (Name)" or just "email"
    Author a;
    auto paren = clean.find('(');
    if (paren != std::string::npos) {
        a.email = elfeed_cleanup(clean.substr(0, paren));
        auto end = clean.find(')', paren);
        if (end != std::string::npos)
            a.name = elfeed_cleanup(clean.substr(paren + 1, end - paren - 1));
    } else {
        a.email = clean;
    }
    result.push_back(std::move(a));
    return result;
}

static void add_dc_creators(pugi::xml_node item, std::vector<Author> &out)
{
    for (auto child : item.children()) {
        if (strip_ns(child.name()) == "creator") {
            Author a;
            a.name = elfeed_cleanup(node_text(child));
            if (!a.name.empty()) out.push_back(std::move(a));
        }
    }
}

// `url` and `base` as for parse_atom.
static void parse_rss2(const std::string &url, const std::string &base,
                       pugi::xml_node root, FeedParseResult &result)
{
    auto rss = root;
    if (strip_ns(root.name()) != "rss")
        rss = find_child(root, "rss");
    auto channel = find_child(rss ? rss : root, "channel");
    if (!channel) {
        result.error = "not a feed: <rss> has no <channel>";
        return;
    }

    // RSS titles have no explicit type attribute; some publishers
    // embed HTML, some don't. html_strip leaves plain text alone
    // except where it looks like markup: "I <3 Rust" survives, but
    // "Vec<T>" loses its "<T>", the price of the ambiguity.
    result.feed_title = elfeed_cleanup(html_strip(child_text(channel, "title")));

    std::string protocol = url_protocol(url);
    std::string ns = url_to_namespace(url);

    for (auto item : find_children(channel, "item")) {
        if (result.entries.size() >= max_entries) {
            result.truncated = true;
            break;
        }
        Entry e;
        e.feed_url = url;
        e.namespace_ = ns;
        e.content_type = "html";

        e.title = elfeed_cleanup(html_strip(child_text(item, "title")));

        std::string guid = child_text(item, "guid");
        // Trim before anything looks for a scheme or a leading "//".
        std::string raw_link = trim_ws(child_text(item, "link"));
        std::string link = raw_link;
        if (link.empty() && is_web_url(trim_ws(guid))) link = trim_ws(guid);
        if (!link.empty()) link = resolve_url(base, link);
        e.link = elfeed_cleanup(link);

        // Date
        std::string date_str = child_text(item, "pubDate");
        if (date_str.empty()) date_str = child_text(item, "date");
        e.date = parse_date(date_str);
        if (e.date <= 0) e.date = (double)time(nullptr);

        // Authors
        std::string author_str = child_text(item, "author");
        e.authors = rss_author(author_str);
        add_dc_creators(item, e.authors);

        // Content: prefer content:encoded over description. RSS
        // has no xml:base convention — resolve relative URLs in
        // the content against the URL the feed was served from,
        // which matches what a browser would do if the user loaded
        // the feed directly.
        std::string content = child_text(item, "encoded");
        if (content.empty()) content = child_text(item, "description");
        e.content = rewrite_relative_urls_in_html(content, base);

        // ID. The fallback is the link as written, before it was
        // resolved against the feed URL, which existing guid-less
        // entries are keyed by.
        // The content hash, too, is of the content as resolved
        // against the configured URL, as it always was.
        std::string id_str = guid;
        if (id_str.empty()) id_str = fixup_protocol(protocol, raw_link);
        if (id_str.empty())
            id_str = generate_id(
                base == url ? e.content
                            : rewrite_relative_urls_in_html(content, url),
                e.title, date_str);
        e.id = elfeed_cleanup(id_str);

        e.tags.push_back("unread");

        // Enclosures: <enclosure url="..." type="..." length="..."/>
        for (auto enc_node : find_children(item, "enclosure")) {
            Enclosure enc;
            enc.url = trim_ws(attr_val(enc_node, "url"));
            if (!enc.url.empty()) enc.url = resolve_url(base, enc.url);
            enc.type = attr_val(enc_node, "type");
            std::string len = attr_val(enc_node, "length");
            if (!len.empty()) enc.length = std::strtoll(len.c_str(), nullptr, 10);
            if (!enc.url.empty())
                e.enclosures.push_back(std::move(enc));
        }

        result.entries.push_back(std::move(e));
    }
}

// --- RSS 1.0 (RDF) parsing ---

// `url` and `base` as for parse_atom.
static void parse_rss1(const std::string &url, const std::string &base,
                       pugi::xml_node root, FeedParseResult &result)
{
    auto rdf = root;
    auto channel = find_child(rdf, "channel");
    // Titles are ambiguous as in parse_rss2.
    if (channel)
        result.feed_title =
            elfeed_cleanup(html_strip(child_text(channel, "title")));

    std::string ns = url_to_namespace(url);

    // RSS 1.0 items are siblings of the channel, so a document missing
    // only the channel still has entries worth keeping.
    if (!channel && !find_child(rdf, "item"))
        result.error = "not a feed: <RDF> has no <channel> or <item>";

    for (auto item : find_children(rdf, "item")) {
        if (result.entries.size() >= max_entries) {
            result.truncated = true;
            break;
        }
        Entry e;
        e.feed_url = url;
        e.namespace_ = ns;
        e.content_type = "html";

        e.title = elfeed_cleanup(html_strip(child_text(item, "title")));
        // The id stays the link as written, so entries stored before
        // links were resolved keep their identity.
        std::string raw_link = elfeed_cleanup(child_text(item, "link"));
        if (!raw_link.empty())
            e.link = elfeed_cleanup(resolve_url(base, raw_link));

        std::string date_str = child_text(item, "pubDate");
        if (date_str.empty()) date_str = child_text(item, "date");
        e.date = parse_date(date_str);
        if (e.date <= 0) e.date = (double)time(nullptr);

        add_dc_creators(item, e.authors);

        // Prefer content:encoded, as parse_rss2 does. The fallback id
        // still hashes the description, which it always has, resolved
        // against the configured URL as it always was.
        std::string raw_desc = child_text(item, "description");
        std::string desc = rewrite_relative_urls_in_html(raw_desc, base);
        std::string encoded = child_text(item, "encoded");
        e.content = encoded.empty()
            ? desc : rewrite_relative_urls_in_html(encoded, base);

        std::string id_str = raw_link;
        if (id_str.empty())
            id_str = generate_id(
                base == url ? desc
                            : rewrite_relative_urls_in_html(raw_desc, url),
                e.title, date_str);
        e.id = elfeed_cleanup(id_str);

        e.tags.push_back("unread");
        result.entries.push_back(std::move(e));
    }
}

// --- Public API ---

// Detect feed type from root element name
enum class FeedType { UNKNOWN, ATOM, RSS2, RSS1 };

static FeedType detect_feed_type(pugi::xml_node root)
{
    std::string name = strip_ns(root.name());
    if (name == "feed") return FeedType::ATOM;
    if (name == "rss")  return FeedType::RSS2;
    if (name == "RDF")  return FeedType::RSS1;
    return FeedType::UNKNOWN;
}

// True if the body should be transcoded from Windows-1252. pugixml
// decodes Latin-1 itself but knows nothing of Windows-1252, and
// treats everything it doesn't recognise as UTF-8, so every é in such
// a feed became an invalid byte that blanked its whole title. Latin-1
// is included because browsers decode it as Windows-1252 (HTML5), and
// feeds labelled that way use 0x80-0x9F for curly quotes and dashes.
// A Windows-1252 label on a body that is valid UTF-8 is left to
// pugixml as before: sites that moved to UTF-8 often kept the old
// declaration, and real Windows-1252 text with any byte past ASCII
// is almost never valid UTF-8.
static bool wants_windows1252(const std::string &body)
{
    if (!body.starts_with("<?xml")) return false;
    size_t end = body.find("?>");
    if (end == std::string::npos || end > 256) return false;
    std::string decl = body.substr(0, end);
    for (auto &c : decl) c = (char)std::tolower((unsigned char)c);
    size_t p = decl.find("encoding");
    if (p == std::string::npos) return false;
    p = decl.find_first_of("\"'", p);
    if (p == std::string::npos) return false;
    size_t q = decl.find(decl[p], p + 1);
    if (q == std::string::npos) return false;
    std::string enc = decl.substr(p + 1, q - p - 1);
    if (enc == "iso-8859-1" || enc == "latin1") return true;
    return (enc == "windows-1252" || enc == "cp1252" || enc == "x-cp1252") &&
           !utf8_valid(body);
}

// Display strings must be valid UTF-8: every wx display site uses
// strict FromUTF8, which turns a single bad byte (a mislabelled
// legacy encoding, a description truncated mid-character, a pair of
// surrogate references) into an empty string. Ids and links are left
// byte-for-byte alone so existing entries keep matching.
static void sanitize_result(FeedParseResult &result)
{
    result.feed_title = utf8_sanitize(result.feed_title);
    result.feed_author = utf8_sanitize(result.feed_author);
    for (auto &e : result.entries) {
        e.title = utf8_sanitize(e.title);
        e.content = utf8_sanitize(e.content);
        for (auto &a : e.authors) {
            a.name = utf8_sanitize(a.name);
            a.email = utf8_sanitize(a.email);
        }
    }
}

FeedParseResult parse_feed(const std::string &url, const std::string &base_url,
                           const std::string &xml_body)
{
    const std::string &base = base_url.empty() ? url : base_url;
    FeedParseResult result;

    std::string transcoded;
    const std::string *body = &xml_body;
    pugi::xml_encoding encoding = pugi::encoding_auto;
    if (wants_windows1252(xml_body)) {
        transcoded = windows1252_to_utf8(xml_body);
        body = &transcoded;
        encoding = pugi::encoding_utf8;
    }

    pugi::xml_document doc;
    // parse_ws_pcdata keeps the whitespace between inline elements in
    // XHTML content ("<b>a</b> <i>b</i>"); node_text skips those
    // nodes everywhere else.
    auto parse_result = doc.load_buffer(body->data(), body->size(),
                                        pugi::parse_default |
                                        pugi::parse_cdata |
                                        pugi::parse_ws_pcdata,
                                        encoding);
    if (!parse_result) {
        // Report the pugixml failure so the fetch log shows it instead
        // of a silent 0 entries. Common causes: gzip-compressed body
        // (Accept-Encoding surprise), HTML error page despite a 200
        // OK, or malformed XML. Include a short prefix of the body for
        // quick diagnosis.
        std::string prefix = xml_body.substr(
            0, std::min<size_t>(32, xml_body.size()));
        // Replace unprintable bytes with '.', including everything
        // past ASCII: a binary body or a character cut at byte 32
        // would make the string invalid UTF-8, which displays as blank.
        for (auto &c : prefix)
            if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7E) c = '.';
        result.error = std::string("parse_error: ") +
                       parse_result.description() +
                       " [body: " + prefix + "]";
        return result;
    }

    auto root = doc.document_element();
    if (!root) {
        result.error = "not a feed: no root element";
        return result;
    }

    switch (detect_feed_type(root)) {
    case FeedType::ATOM: parse_atom(url, base, root, result); break;
    case FeedType::RSS2: parse_rss2(url, base, root, result); break;
    case FeedType::RSS1: parse_rss1(url, base, root, result); break;
    case FeedType::UNKNOWN: {
        // Root name only, mapped to printable ASCII like the body
        // prefix above, so the message is always valid UTF-8.
        std::string name = std::string(root.name()).substr(0, 32);
        for (auto &c : name)
            if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7E) c = '.';
        result.error = "not a feed: root element <" + name + ">";
        break;
    }
    }

    sanitize_result(result);
    return result;
}
