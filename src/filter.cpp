#include "elfeed.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>

// Parse a time duration string into seconds.
// Supports: "6-months-ago", "1-year-old", "2-weeks-ago", "3-days".
// Units: s/sec, m/min, h/hour, d/day, w/week, M/mo/month, y/year. A
// number with no unit, or one not listed, counts as seconds. Absolute
// dates are parse_date's job, before the dashes here are lost.
static double parse_duration(const std::string &s)
{
    if (s.empty()) return 0;

    // Try to parse as a simple "N-unit-ago" pattern
    // First, normalize: replace "ago", "old", "-" with spaces
    std::string clean;
    clean.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (i + 3 <= s.size() && (s.substr(i, 3) == "ago" ||
                                   s.substr(i, 3) == "old")) {
            clean += ' ';
            i += 3;
        } else if (s[i] == '-') {
            clean += ' ';
            i++;
        } else {
            clean += s[i];
            i++;
        }
    }

    // Trim and extract number + unit
    double total = 0;
    const char *p = clean.c_str();
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;

        double num = strtod(p, const_cast<char **>(&p));
        if (num == 0) num = 1;

        while (*p == ' ') p++;

        // Parse unit
        double multiplier = 1;
        if (strncmp(p, "year", 4) == 0 || *p == 'y') {
            multiplier = 365.25 * 24 * 3600;
        } else if (strncmp(p, "mo", 2) == 0 || *p == 'M') {
            multiplier = 30.44 * 24 * 3600;
        } else if (strncmp(p, "week", 4) == 0 || *p == 'w') {
            multiplier = 7 * 24 * 3600;
        } else if (strncmp(p, "day", 3) == 0 || *p == 'd') {
            multiplier = 24 * 3600;
        } else if (strncmp(p, "hour", 4) == 0 || *p == 'h') {
            multiplier = 3600;
        } else if (*p == 'm') {
            // After "mo": a bare m is minutes, as in most duration
            // syntaxes, and only the capital M is a month.
            multiplier = 60;
        } else if (strncmp(p, "sec", 3) == 0 || *p == 's') {
            multiplier = 1;
        }

        // Advance past unit
        while (*p && *p != ' ' && !isdigit((unsigned char)*p)) p++;

        total += num * multiplier;
    }

    return total;
}

// An absolute date half of an @ term, YYYY-MM-DD as in classic
// Elfeed, to the Unix time of that local midnight.
static bool parse_date(const std::string &s, double *out)
{
    auto digits = [&](size_t at, size_t n) {
        int v = 0;
        for (size_t i = at; i < at + n; i++) {
            if (s[i] < '0' || s[i] > '9') return -1;
            v = v * 10 + (s[i] - '0');
        }
        return v;
    };
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
    int y = digits(0, 4), mon = digits(5, 2), d = digits(8, 2);
    if (y < 1970 || mon < 1 || mon > 12 || d < 1 || d > 31) return false;
    struct tm tm = {};
    tm.tm_year = y - 1900;
    tm.tm_mon = mon - 1;
    tm.tm_mday = d;
    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t <= 0) return false;
    *out = (double)t;
    return true;
}

// One half of an @ term into `bound`, absolute when it's a date.
static void parse_bound(const std::string &s, double &bound, bool &abs)
{
    abs = parse_date(s, &bound);
    if (!abs) bound = parse_duration(s);
}

double filter_cutoff(const Filter &f, bool before, double now)
{
    double v = before ? f.before : f.after;
    bool abs = before ? f.before_abs : f.after_abs;
    return abs ? v : now - v;
}

// Token separator for filter_parse and filter_replace_scope, which
// must agree. Tabs count: config.cpp splits its own directives on any
// whitespace, so a preset aligned with tabs otherwise reached the
// parser as one token. Not isspace, whose answer depends on locale.
static bool is_filter_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

Filter filter_parse(const std::string &expr)
{
    Filter f;

    std::vector<std::string> tokens;
    size_t pos = 0;
    while (pos < expr.size()) {
        while (pos < expr.size() && is_filter_space(expr[pos])) pos++;
        if (pos >= expr.size()) break;
        size_t start = pos;
        while (pos < expr.size() && !is_filter_space(expr[pos])) pos++;
        tokens.push_back(expr.substr(start, pos - start));
    }

    for (auto &tok : tokens) {
        if (tok.empty()) continue;
        // A bare prefix is what the live filter sees right after the
        // user types it. Taken as an empty pattern, "!" or "~" matches
        // everything and so hides every row, and "+" demands tag "".
        if (tok.size() == 1 && std::strchr("+-=~!", tok[0])) continue;
        if (tok == "==") continue;

        switch (tok[0]) {
        case '+':
            f.must_have.push_back(tok.substr(1));
            break;
        case '-':
            f.must_not_have.push_back(tok.substr(1));
            break;
        case '@': {
            // Age filter: @age or @age1--age2
            std::string age_str = tok.substr(1);
            auto sep = age_str.find("--");
            if (sep != std::string::npos) {
                parse_bound(age_str.substr(0, sep), f.after, f.after_abs);
                parse_bound(age_str.substr(sep + 2), f.before,
                            f.before_abs);
                // Either order, as in classic Elfeed: nearer bound
                // first made the range contradictory and the list
                // empty. A zero bound means open-ended, so leave
                // "@--1-week" (older than a week) alone.
                double now = (double)time(nullptr);
                if (f.after > 0 && f.before > 0 &&
                    filter_cutoff(f, false, now) >
                        filter_cutoff(f, true, now)) {
                    std::swap(f.after, f.before);
                    std::swap(f.after_abs, f.before_abs);
                }
            } else {
                parse_bound(age_str, f.after, f.after_abs);
            }
            break;
        }
        case '#':
            f.limit = atoi(tok.c_str() + 1);
            break;
        case '=':
            // No URL starts with "=", so a doubled prefix can't be a
            // substring term someone meant.
            if (tok[1] == '=')
                f.exact_feeds.push_back(tok.substr(2));
            else
                f.feeds.push_back(tok.substr(1));
            break;
        case '~':
            f.not_feeds.push_back(tok.substr(1));
            break;
        case '!':
            f.not_matches.push_back(tok.substr(1));
            break;
        default:
            f.matches.push_back(tok);
            break;
        }
    }

    return f;
}

std::string filter_feed_term(const std::string &feed_url)
{
    // Drop the "scheme://" prefix so the filter reads ==example.com/...
    // rather than ==https://example.com/... — shorter, friendlier, and
    // in the rare case a user has otherwise-identical http and https
    // feeds they can retype the scheme to tell them apart.
    std::string tail = feed_url;
    size_t sep = tail.find("://");
    if (sep != std::string::npos) tail.erase(0, sep + 3);
    return tail;
}

bool filter_feed_term_matches(const std::string &feed_url,
                              const std::string &term)
{
    if (feed_url == term) return true;
    size_t sep = feed_url.find("://");
    return sep != std::string::npos &&
           feed_url.compare(sep + 3, std::string::npos, term) == 0;
}

std::string filter_replace_scope(const std::string &expr,
                                 const std::vector<std::string> &categories,
                                 const std::string &token)
{
    // Tokenize exactly as filter_parse does (no quoting) so what
    // counts as an `=` or `+` token here is what the parser saw. Both
    // feed forms go: a typed `=` substring alongside the new pick
    // would OR in other feeds.
    std::string out;
    size_t pos = 0;
    while (pos < expr.size()) {
        while (pos < expr.size() && is_filter_space(expr[pos])) pos++;
        if (pos >= expr.size()) break;
        size_t start = pos;
        while (pos < expr.size() && !is_filter_space(expr[pos])) pos++;
        if (expr[start] == '=') continue;
        // Category tags AND together, and each feed carries only one
        // as its category, so a leftover one would intersect the new
        // scope down to nothing (or to tag-rule strays).
        if (expr[start] == '+' &&
            std::find(categories.begin(), categories.end(),
                      expr.substr(start + 1, pos - start - 1)) !=
                categories.end())
            continue;
        if (!out.empty()) out += ' ';
        out.append(expr, start, pos - start);
    }
    if (!token.empty()) {
        if (!out.empty()) out += ' ';
        out += token;
    }
    return out;
}
