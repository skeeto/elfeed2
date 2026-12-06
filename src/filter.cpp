#include "elfeed.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>

// Parse a time duration string into seconds.
// Supports: "6-months-ago", "1-year-old", "2-weeks-ago", "3-days".
// Units: s/sec, min, h/hour, d/day, w/week, M/month, y/year. A number
// with no unit, or one not listed, counts as seconds, and there are
// no absolute dates: "2024-01-01" is 2024+1+1 seconds.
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
        } else if (strncmp(p, "month", 5) == 0 || *p == 'M') {
            multiplier = 30.44 * 24 * 3600;
        } else if (strncmp(p, "week", 4) == 0 || *p == 'w') {
            multiplier = 7 * 24 * 3600;
        } else if (strncmp(p, "day", 3) == 0 || *p == 'd') {
            multiplier = 24 * 3600;
        } else if (strncmp(p, "hour", 4) == 0 || *p == 'h') {
            multiplier = 3600;
        } else if (strncmp(p, "min", 3) == 0) {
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
                f.after = parse_duration(age_str.substr(0, sep));
                f.before = parse_duration(age_str.substr(sep + 2));
                // Either order, as in classic Elfeed: nearer bound
                // first made the range contradictory and the list
                // empty. A zero bound means open-ended, so leave
                // "@--1-week" (older than a week) alone.
                if (f.after > 0 && f.before > f.after)
                    std::swap(f.after, f.before);
            } else {
                f.after = parse_duration(age_str);
            }
            break;
        }
        case '#':
            f.limit = atoi(tok.c_str() + 1);
            break;
        case '=':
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
    // Drop the "scheme://" prefix so the filter reads =example.com/...
    // rather than =https://example.com/... — shorter, friendlier, and
    // in the rare case a user has otherwise-identical http and https
    // feeds they can just retype the scheme manually.
    std::string tail = feed_url;
    size_t sep = tail.find("://");
    if (sep != std::string::npos) tail.erase(0, sep + 3);
    return tail;
}

std::string filter_replace_scope(const std::string &expr,
                                 const std::vector<std::string> &categories,
                                 const std::string &token)
{
    // Tokenize exactly as filter_parse does (no quoting) so what
    // counts as an `=` or `+` token here is what the parser saw.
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
