// Classic Elfeed index importer.
//
// Classic Elfeed serializes its database as a single Emacs Lisp
// s-expression in `~/.elfeed/index`. Top-level shape:
//
//   (:version 4
//    :feeds   #s(hash-table test equal data ("url" #s(elfeed-feed ...)
//                                            "url" #s(elfeed-feed ...) ...))
//    :entries #s(hash-table test equal data (("ns" . "id") #s(elfeed-entry ...)
//                                            ("ns" . "id") #s(elfeed-entry ...) ...))
//    :index   [cl-struct-avl-tree- ...])
//
//   #s(elfeed-feed  ID URL TITLE AUTHOR META)
//   #s(elfeed-entry ID TITLE LINK DATE CONTENT CONTENT-TYPE ENCLOSURES TAGS FEED-ID META)
//
// Version 4 files put an empty dummy index (string :version) in front
// of the real one (integer :version), so every top-level form is
// examined and the one with an integer version wins.
//
// We only parse the subset of Emacs Lisp needed to handle this file:
// symbols (`nil`, `foo`, `:keyword`, with backslash escapes), strings
// ("..." with octal raw-byte escapes), integers/floats, lists
// `(a b c)`, dotted lists `(a . b)` / `(a b . c)`, hash tables /
// cl-structs `#s(...)`, vectors `[...]`, and reader label forms
// `#NUM=...` / `#NUM#` (labels are not resolved; print-circle is off
// when classic saves, so they don't occur in practice). Other `#`
// forms Emacs can read back (bool-vectors, char-tables, bytecode,
// `##`) are accepted and discarded so stray third-party meta can't
// abort the import.
//
// Memory: the file is read into one buffer, but the index itself is
// not materialized. The top-level plist is walked key by key; within
// :feeds and :entries the hash table's `data (...)` list is read one
// key/value pair at a time, written to the database, and dropped.
// :index and every other unused value are passed over by skip(),
// which only balances brackets and allocates nothing.

#include "elfeed_import.hpp"

#include "elfeed.hpp"
#include "util.hpp"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <sqlite3.h>
#include <wx/ffile.h>

namespace {

// ---- Parsed value tree -----------------------------------------------

struct Value;
using ValuePtr = std::unique_ptr<Value>;

struct Value {
    enum class Type {
        Nil, Int, Float, String, Symbol,
        List, Cons, Struct, Vector,
    };
    Type type = Type::Nil;

    int64_t i = 0;
    double f = 0;
    std::string s;                     // string / symbol / struct name
    std::vector<ValuePtr> children;    // list / vector / struct fields
    ValuePtr car, cdr;                 // for Cons

    bool is_nil() const {
        return type == Type::Nil ||
               (type == Type::Symbol && s == "nil");
    }
    bool is_symbol(const char *name) const {
        return type == Type::Symbol && s == name;
    }
    bool is_keyword(const char *name) const {
        return type == Type::Symbol && s.size() > 1 &&
               s[0] == ':' && s.compare(1, std::string::npos, name) == 0;
    }
    const Value *get(const char *name) const {
        // Walks this list as a plist, returning the value after :name.
        if (type != Type::List) return nullptr;
        for (size_t i = 0; i + 1 < children.size(); i += 2) {
            if (children[i] && children[i]->is_keyword(name))
                return children[i + 1].get();
        }
        return nullptr;
    }
};

// ---- Parser ----------------------------------------------------------

class Parser {
public:
    Parser(const char *src, size_t len) : src_(src), end_(src + len) {}

    // Whitespace and comments.
    void skip_ws()
    {
        while (src_ < end_) {
            char c = *src_;
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                c == '\f') {
                ++src_;
            } else if (c == ';') {
                // comment to end of line
                while (src_ < end_ && *src_ != '\n') ++src_;
            } else {
                break;
            }
        }
    }

    bool eof() { skip_ws(); return src_ >= end_; }

    // After skipping whitespace, does the input continue with s?
    bool looking_at(const char *s)
    {
        skip_ws();
        size_t n = std::strlen(s);
        return (size_t)(end_ - src_) >= n && std::memcmp(src_, s, n) == 0;
    }

    // Consume s if the input continues with it.
    bool consume(const char *s)
    {
        if (!looking_at(s)) return false;
        src_ += std::strlen(s);
        return true;
    }

    // Parse a single value.
    ValuePtr read()
    {
        // Every nested value passes through here, so this one counter
        // bounds the recursion of read_list / read_vector / quote
        // chains and, through the resulting tree's depth, Value's
        // recursive destructor. A real index nests well under 20
        // levels; the cap is small because Windows gives the UI thread
        // only a 1 MB stack.
        struct Guard {
            int &d;
            explicit Guard(int &d) : d(d) { ++d; }
            ~Guard() { --d; }
        } guard(depth_);
        if (depth_ > max_depth) {
            error_ = "nesting too deep";
            return nullptr;
        }

        skip_ws();
        if (src_ >= end_) {
            error_ = "unexpected EOF";
            return nullptr;
        }
        char c = *src_;
        if (c == '(') return read_list();
        if (c == '[') return read_vector();
        if (c == '"') return read_string();
        if (c == '#') return read_hash_form();
        if (c == '?') return read_char();
        if (c == '\'') { ++src_; return read(); }  // quote: ignore
        if (c == '`' || c == ',') { ++src_; return read(); }  // backquote: ignore
        return read_atom();
    }

    // Pass over a single value without building it. Iterative, so
    // nesting depth costs nothing; it only has to balance brackets
    // correctly, which means honouring string and symbol escapes and
    // character literals like ?( that would otherwise look like
    // structure.
    bool skip()
    {
        long depth = 0;
        for (;;) {
            skip_ws();
            if (src_ >= end_) {
                error_ = "unexpected EOF";
                return false;
            }
            char c = *src_;
            if (c == '(' || c == '[') {
                ++src_;
                ++depth;
                continue;
            }
            if (c == ')' || c == ']') {
                if (depth == 0) {
                    error_ = std::string("unexpected char: ") + c;
                    return false;
                }
                ++src_;
                if (--depth == 0) return true;
                continue;
            }
            if (c == '\'' || c == '`' || c == ',') {
                ++src_;  // prefix; the value follows
                continue;
            }
            if (c == '"') {
                if (!skip_string()) return false;
            } else if (c == '?') {
                skip_char();
            } else if (c == '#') {
                ++src_;
                if (src_ >= end_) {
                    error_ = "unexpected #EOF";
                    return false;
                }
                char d = *src_;
                if (d == '(' || d == '[') continue;
                if (d == 's' || d == '\'') { ++src_; continue; }
                if (d == '^') {
                    // #^[ char-table, #^^[ sub-char-table
                    while (src_ < end_ && *src_ == '^') ++src_;
                    continue;
                }
                if (d == '&') {
                    // #&N"..." bool-vector: the string follows
                    ++src_;
                    while (src_ < end_ && *src_ >= '0' && *src_ <= '9')
                        ++src_;
                    continue;
                }
                if (d == '#') {
                    ++src_;  // ## empty symbol
                } else if (d >= '0' && d <= '9') {
                    while (src_ < end_ && *src_ >= '0' && *src_ <= '9')
                        ++src_;
                    if (src_ < end_ && *src_ == '=') { ++src_; continue; }
                    if (src_ < end_ && *src_ == '#') {
                        ++src_;
                    } else {
                        error_ = "bad # reader form";
                        return false;
                    }
                } else {
                    error_ = std::string("unknown # form: ") + d;
                    return false;
                }
            } else {
                while (src_ < end_ && !is_delim(*src_)) {
                    if (*src_ == '\\' && src_ + 1 < end_) ++src_;
                    ++src_;
                }
            }
            if (depth == 0) return true;
        }
    }

    // Pass over the remaining elements of a list whose '(' has been
    // consumed, including the closing ')'.
    bool skip_rest_of_list()
    {
        for (;;) {
            if (eof()) {
                error_ = "unterminated list";
                return false;
            }
            if (consume(")")) return true;
            if (!skip()) return false;
        }
    }

    const std::string &error() const { return error_; }
    void set_error(const char *msg) { error_ = msg; }

private:
    static constexpr int max_depth = 256;

    ValuePtr read_list()
    {
        ++src_;  // '('
        auto v = std::make_unique<Value>();
        v->type = Value::Type::List;

        while (src_ < end_) {
            skip_ws();
            if (src_ < end_ && *src_ == ')') { ++src_; return v; }
            if (src_ >= end_) break;
            // Dotted tail?
            if (*src_ == '.' && src_ + 1 < end_ && is_delim(src_[1])) {
                if (v->children.empty()) {
                    error_ = "dotted list without a car";
                    return nullptr;
                }
                ++src_;  // '.'
                auto tail = read();
                if (!tail) return nullptr;
                skip_ws();
                if (src_ >= end_ || *src_ != ')') {
                    error_ = "expected ')' after cons tail";
                    return nullptr;
                }
                ++src_;  // ')'
                if (v->children.size() == 1) {
                    // A plain pair. Entry keys ("ns" . "id") take this
                    // path and extract_entry depends on getting a Cons.
                    auto cons = std::make_unique<Value>();
                    cons->type = Value::Type::Cons;
                    cons->car = std::move(v->children[0]);
                    cons->cdr = std::move(tail);
                    return cons;
                }
                // (a b . c): Emacs prints (k . (a . b)) this way in
                // alists. Nothing we extract has this shape, so keep it
                // as a list with the tail appended rather than failing.
                if (!tail->is_nil()) v->children.push_back(std::move(tail));
                return v;
            }
            auto elem = read();
            if (!elem) return nullptr;
            v->children.push_back(std::move(elem));
        }
        error_ = "unterminated list";
        return nullptr;
    }

    ValuePtr read_vector()
    {
        ++src_;  // '['
        auto v = std::make_unique<Value>();
        v->type = Value::Type::Vector;
        while (src_ < end_) {
            skip_ws();
            if (src_ < end_ && *src_ == ']') { ++src_; return v; }
            if (src_ >= end_) break;
            auto elem = read();
            if (!elem) return nullptr;
            v->children.push_back(std::move(elem));
        }
        error_ = "unterminated vector";
        return nullptr;
    }

    static bool is_octal(char c) { return c >= '0' && c <= '7'; }

    ValuePtr read_string()
    {
        ++src_;  // opening "
        auto v = std::make_unique<Value>();
        v->type = Value::Type::String;
        std::string &out = v->s;
        while (src_ < end_) {
            char c = *src_++;
            if (c == '"') return v;
            if (c == '\\' && src_ < end_) {
                char e = *src_++;
                if (is_octal(e)) {
                    // prin1 writes a raw byte (from a feed classic
                    // couldn't decode as UTF-8) as \NNN. Emit the byte
                    // itself: entry IDs must match what a refetch of
                    // the same malformed feed would produce. Display
                    // fields are repaired later by fix_utf8().
                    int n = e - '0';
                    for (int k = 0; k < 2 && src_ < end_ && is_octal(*src_); k++)
                        n = n * 8 + (*src_++ - '0');
                    out += (char)(unsigned char)n;
                    continue;
                }
                switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case '\\': out += '\\'; break;
                case '"': out += '"'; break;
                case '\'': out += '\''; break;
                case '\n': /* line continuation */ break;
                case ' ': /* line continuation variant */ break;
                default: out += e; break;
                }
            } else {
                out += c;
            }
        }
        error_ = "unterminated string";
        return nullptr;
    }

    bool skip_string()
    {
        ++src_;  // opening "
        while (src_ < end_) {
            char c = *src_++;
            if (c == '"') return true;
            if (c == '\\' && src_ < end_) ++src_;
        }
        error_ = "unterminated string";
        return false;
    }

    void skip_char()
    {
        ++src_;  // '?'
        if (src_ >= end_) return;
        if (*src_ == '\\') {
            // ?\( ?\C-a ?\x41 ?\N{...}: the escaped byte, then whatever
            // modifier syntax runs up to the next delimiter.
            src_ = end_ - src_ > 2 ? src_ + 2 : end_;
            while (src_ < end_ && !is_delim(*src_)) ++src_;
            return;
        }
        // One character, which may be any byte (?( ?") or multibyte.
        ++src_;
        while (src_ < end_ && ((unsigned char)*src_ & 0xc0) == 0x80) ++src_;
    }

    ValuePtr read_atom()
    {
        // A backslash takes the next byte literally. prin1 escapes
        // symbol names that would otherwise read as numbers (\2023) or
        // contain delimiters (c\# two\ words a\;b), and classic tags can
        // be any minibuffer text.
        std::string tok;
        bool escaped = false;
        while (src_ < end_ && !is_delim(*src_)) {
            if (*src_ == '\\') {
                escaped = true;
                if (++src_ >= end_) break;
            }
            tok += *src_++;
        }
        if (tok.empty() && !escaped) {
            error_ = src_ < end_ ? std::string("unexpected char: ") + *src_
                                 : std::string("unexpected EOF");
            return nullptr;
        }
        auto v = std::make_unique<Value>();

        // Number or symbol? An escaped token is always a symbol.
        if (!escaped && (tok[0] == '-' || tok[0] == '+' ||
                         (tok[0] >= '0' && tok[0] <= '9'))) {
            bool is_float = tok.find('.') != std::string::npos ||
                            tok.find('e') != std::string::npos ||
                            tok.find('E') != std::string::npos;
            char *end = nullptr;
            if (is_float) {
                double d = std::strtod(tok.c_str(), &end);
                if (end && *end == 0) {
                    v->type = Value::Type::Float;
                    v->f = d;
                    return v;
                }
            } else {
                long long n = std::strtoll(tok.c_str(), &end, 10);
                if (end && *end == 0) {
                    v->type = Value::Type::Int;
                    v->i = n;
                    return v;
                }
            }
            // fall through to symbol
        }

        v->type = Value::Type::Symbol;
        v->s = std::move(tok);
        return v;
    }

    ValuePtr read_char()
    {
        // Character literal like ?a or ?\n. Translate to Int value.
        ++src_;  // '?'
        if (src_ >= end_) { error_ = "bad char"; return nullptr; }
        auto v = std::make_unique<Value>();
        v->type = Value::Type::Int;
        char c = *src_++;
        if (c == '\\' && src_ < end_) {
            c = *src_++;
            switch (c) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            default: break;
            }
        }
        v->i = (unsigned char)c;
        return v;
    }

    ValuePtr read_hash_form()
    {
        ++src_;  // '#'
        if (src_ >= end_) { error_ = "unexpected #EOF"; return nullptr; }
        char c = *src_;
        if (c == '(') {
            // Propertized string: #("text" START END (props) ...).
            // Keep just the text — we don't care about text properties.
            auto inner = read_list();
            if (!inner) return nullptr;
            auto out = std::make_unique<Value>();
            if (inner->type == Value::Type::List &&
                !inner->children.empty() &&
                inner->children[0]->type == Value::Type::String) {
                out->type = Value::Type::String;
                out->s = std::move(inner->children[0]->s);
            } else {
                out->type = Value::Type::Nil;
            }
            return out;
        }
        if (c == 's') {
            // #s(Name field1 field2 ...) — tagged struct record.
            ++src_;
            skip_ws();
            if (src_ >= end_ || *src_ != '(') {
                error_ = "expected '(' after #s";
                return nullptr;
            }
            auto inner = read_list();
            if (!inner) return nullptr;
            auto out = std::make_unique<Value>();
            out->type = Value::Type::Struct;
            if (inner->type != Value::Type::List) {
                // #s(a . b) is not a record; nothing to extract.
                out->type = Value::Type::Nil;
            } else if (!inner->children.empty() &&
                       inner->children[0]->type == Value::Type::Symbol) {
                out->s = inner->children[0]->s;
                // Move remaining children into the struct.
                for (size_t i = 1; i < inner->children.size(); i++)
                    out->children.push_back(std::move(inner->children[i]));
            } else {
                out->children = std::move(inner->children);
            }
            return out;
        }
        if (c == '\'') {
            // function quote #'foo
            ++src_;
            return read();
        }
        if (c == '#') {
            // ## is the empty symbol, e.g. a tag interned from an empty
            // minibuffer answer.
            ++src_;
            auto v = std::make_unique<Value>();
            v->type = Value::Type::Symbol;
            return v;
        }
        if (c == '[') {
            // #[...] byte-code object: keep as a vector.
            return read_vector();
        }
        if (c == '^') {
            // #^[...] char-table, #^^[...] sub-char-table: discard.
            while (src_ < end_ && *src_ == '^') ++src_;
            if (src_ >= end_ || *src_ != '[') {
                error_ = "expected '[' after #^";
                return nullptr;
            }
            if (!read_vector()) return nullptr;
            return std::make_unique<Value>();
        }
        if (c == '&') {
            // #&N"bits" bool-vector: discard.
            ++src_;
            while (src_ < end_ && *src_ >= '0' && *src_ <= '9') ++src_;
            if (src_ >= end_ || *src_ != '"') {
                error_ = "expected string after #&";
                return nullptr;
            }
            if (!read_string()) return nullptr;
            return std::make_unique<Value>();
        }
        if (c >= '0' && c <= '9') {
            // #N= or #N# reader references. We don't see them in the
            // index but accept them defensively: #N= VALUE  → VALUE;
            // #N# → nil (can't resolve without a table).
            while (src_ < end_ && *src_ >= '0' && *src_ <= '9') ++src_;
            if (src_ < end_ && *src_ == '=') { ++src_; return read(); }
            if (src_ < end_ && *src_ == '#') {
                ++src_;
                auto v = std::make_unique<Value>();
                v->type = Value::Type::Nil;
                return v;
            }
            error_ = "bad # reader form";
            return nullptr;
        }
        error_ = std::string("unknown # form: ") + c;
        return nullptr;
    }

    static bool is_delim(char c)
    {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
               c == '\f' ||
               c == '(' || c == ')' || c == '[' || c == ']' ||
               c == '"' || c == ';' || c == '\'' || c == '`' || c == ',';
    }

    const char *src_;
    const char *end_;
    std::string error_;
    int depth_ = 0;
};

// ---- Extractors ------------------------------------------------------

static std::string as_string(const Value *v)
{
    if (!v) return {};
    if (v->type == Value::Type::String) return v->s;
    return {};
}

static double as_double(const Value *v)
{
    if (!v) return 0;
    if (v->type == Value::Type::Float) return v->f;
    if (v->type == Value::Type::Int)   return (double)v->i;
    return 0;
}

// Out-of-range values read as 0, like a missing one: the reader
// saturates huge integers and turns 1e999 into infinity, and casting
// either (or NaN) to int is undefined.
static int as_int(const Value *v)
{
    if (!v) return 0;
    if (v->type == Value::Type::Int)
        return v->i >= INT_MIN && v->i <= INT_MAX ? (int)v->i : 0;
    if (v->type == Value::Type::Float)
        return v->f > INT_MIN - 1.0 && v->f < INT_MAX + 1.0 ? (int)v->f : 0;
    return 0;
}

// A date as Unix seconds, 0 (as if missing) when outside the range
// the formatters accept. An infinite or year-50000 date would also
// sort above every real entry forever.
static double as_epoch(const Value *v)
{
    double t = as_double(v);
    return epoch_in_range(t) ? t : 0;
}

// Strip the leading ':' from a keyword symbol; leave plain symbols
// untouched. Used when converting tag symbols like `unread` or
// `:unread` into plain strings "unread".
static std::string symbol_name(const Value *v)
{
    if (!v || v->type != Value::Type::Symbol) return {};
    if (!v->s.empty() && v->s[0] == ':') return v->s.substr(1);
    return v->s;
}

// Length of the valid UTF-8 sequence at p, or 0 if there isn't one.
static size_t utf8_seq_len(const unsigned char *p, size_t n)
{
    unsigned char c = p[0];
    if (c < 0x80) return 1;
    size_t len;
    unsigned char lo = 0x80, hi = 0xbf;  // bounds for the second byte
    if (c >= 0xc2 && c <= 0xdf) len = 2;
    else if (c == 0xe0) { len = 3; lo = 0xa0; }
    else if (c >= 0xe1 && c <= 0xec) len = 3;
    else if (c == 0xed) { len = 3; hi = 0x9f; }
    else if (c >= 0xee && c <= 0xef) len = 3;
    else if (c == 0xf0) { len = 4; lo = 0x90; }
    else if (c >= 0xf1 && c <= 0xf3) len = 4;
    else if (c == 0xf4) { len = 4; hi = 0x8f; }
    else return 0;
    if (n < len || p[1] < lo || p[1] > hi) return 0;
    for (size_t k = 2; k < len; k++)
        if ((p[k] & 0xc0) != 0x80) return 0;
    return len;
}

// Raw bytes from octal escapes make strings invalid UTF-8, which wx
// turns into an empty wxString. For text the user reads (titles,
// author names), reinterpret each stray byte as Latin-1, which is
// almost always what the publisher meant ("Caf\351" -> "Café").
static std::string fix_utf8(std::string s)
{
    const unsigned char *p = (const unsigned char *)s.data();
    size_t n = s.size(), i = 0;
    for (; i < n; ) {
        size_t len = utf8_seq_len(p + i, n - i);
        if (!len) break;
        i += len;
    }
    if (i == n) return s;
    std::string out(s, 0, i);
    while (i < n) {
        size_t len = utf8_seq_len(p + i, n - i);
        if (len) {
            out.append(s, i, len);
            i += len;
        } else {
            out += (char)(0xc0 | (p[i] >> 6));
            out += (char)(0x80 | (p[i] & 0x3f));
            i++;
        }
    }
    return out;
}

// Convert a classic `author` field (nil, a string, or a list of
// `(:name ... :uri ...)` plists) into a flat display string. When
// there are multiple, names are comma-joined.
static std::string flatten_author(const Value *v)
{
    if (!v || v->is_nil()) return {};
    if (v->type == Value::Type::String) return v->s;
    if (v->type == Value::Type::List) {
        std::string out;
        for (auto &child : v->children) {
            if (!child) continue;
            // Each child is a plist like (:name "N" :uri "U")
            std::string name;
            if (child->type == Value::Type::List) {
                const Value *n = child->get("name");
                if (n) name = as_string(n);
            } else if (child->type == Value::Type::String) {
                name = child->s;
            }
            if (name.empty()) continue;
            if (!out.empty()) out += ", ";
            out += name;
        }
        return out;
    }
    return {};
}

static void extract_authors(const Value *meta, std::vector<Author> &out)
{
    if (!meta || meta->type != Value::Type::List) return;
    const Value *authors = meta->get("authors");
    if (!authors || authors->type != Value::Type::List) return;
    for (auto &c : authors->children) {
        if (!c || c->type != Value::Type::List) continue;
        Author a;
        if (const Value *n = c->get("name")) a.name = fix_utf8(as_string(n));
        if (const Value *e = c->get("email")) a.email = as_string(e);
        if (const Value *u = c->get("uri")) a.uri = as_string(u);
        if (!a.name.empty() || !a.email.empty() || !a.uri.empty())
            out.push_back(std::move(a));
    }
}

static bool extract_feed(const Value *key, const Value *v, Feed &out)
{
    // #s(elfeed-feed ID URL TITLE AUTHOR META) — 5 fields.
    if (!v || v->type != Value::Type::Struct) return false;
    if (v->s != "elfeed-feed") return false;
    if (v->children.size() < 5) return false;

    // Entries name their feed by feed-id, which is the ID slot and the
    // hash key, so that is what the feed row must be keyed on for the
    // entry.feed_url foreign key to hold. Stock classic sets URL == ID;
    // the URL slot and the hash key are fallbacks for odd records.
    out.url = as_string(v->children[0].get());
    if (out.url.empty()) out.url = as_string(v->children[1].get());
    if (out.url.empty()) out.url = as_string(key);
    out.title = fix_utf8(as_string(v->children[2].get()));
    out.author = fix_utf8(flatten_author(v->children[3].get()));

    // :etag and :last-modified are deliberately not imported. They
    // describe the last response classic saw, whose entry content we
    // don't import, so sending them would make the first Elfeed2 fetch
    // a 304 and those entries would never get content.
    const Value *meta = v->children[4].get();
    if (meta && meta->type == Value::Type::List) {
        if (const Value *t = meta->get("title"))  // set-feed-title override
            out.user_title = fix_utf8(as_string(t));
        if (const Value *t = meta->get("canonical-url"))
            out.canonical_url = as_string(t);
        if (const Value *t = meta->get("failures"))
            out.failures = as_int(t);
        if (const Value *t = meta->get("last-update"))
            out.last_update = as_epoch(t);
    }
    return !out.url.empty();
}

static bool extract_entry(const Value *key, const Value *v, Entry &out)
{
    // Key is a cons ("namespace" . "id").
    if (!key || key->type != Value::Type::Cons) return false;
    out.namespace_ = as_string(key->car.get());
    out.id = as_string(key->cdr.get());
    if (out.namespace_.empty() || out.id.empty()) return false;

    // #s(elfeed-entry ID TITLE LINK DATE CONTENT CONTENT-TYPE
    //                 ENCLOSURES TAGS FEED-ID META) — 10 fields.
    if (!v || v->type != Value::Type::Struct) return false;
    if (v->s != "elfeed-entry") return false;
    if (v->children.size() < 10) return false;

    out.title        = as_string(v->children[1].get());
    out.link         = as_string(v->children[2].get());
    out.date         = as_epoch(v->children[3].get());
    // children[4] is content: an elfeed-ref struct pointing at an
    // external file. Per the user, we skip it. Classic stores nil
    // content-type for non-HTML content; leave that empty (NULL).
    const Value *ctype = v->children[5].get();
    if (ctype && !ctype->is_nil())
        out.content_type = symbol_name(ctype);

    // Enclosures: list of (url type length) lists. Classic copies the
    // length attribute out of the XML verbatim, so it is a string.
    const Value *encs = v->children[6].get();
    if (encs && encs->type == Value::Type::List) {
        for (auto &e : encs->children) {
            if (!e || e->type != Value::Type::List) continue;
            Enclosure enc;
            if (!e->children.empty())
                enc.url = as_string(e->children[0].get());
            if (e->children.size() > 1)
                enc.type = as_string(e->children[1].get());
            if (e->children.size() > 2) {
                const Value *len = e->children[2].get();
                if (len && len->type == Value::Type::Int) {
                    enc.length = len->i;
                } else if (len && len->type == Value::Type::Float) {
                    if (len->f > 0 && len->f < 9e18)
                        enc.length = (int64_t)len->f;
                } else if (len && len->type == Value::Type::String) {
                    const char *s = len->s.c_str();
                    while (*s == ' ' || *s == '\t') s++;
                    char *end = nullptr;
                    long long n = std::strtoll(s, &end, 10);
                    while (end && (*end == ' ' || *end == '\t')) end++;
                    if (end != s && end && *end == 0) enc.length = n;
                }
                if (enc.length < 0) enc.length = 0;
            }
            if (!enc.url.empty()) out.enclosures.push_back(std::move(enc));
        }
    }

    // Tags: list of symbols.
    const Value *tags = v->children[7].get();
    if (tags && tags->type == Value::Type::List) {
        for (auto &t : tags->children) {
            std::string s = symbol_name(t.get());
            if (!s.empty() && s != "nil") out.tags.push_back(std::move(s));
        }
    }

    out.feed_url = as_string(v->children[8].get());

    // Meta may carry :authors, :categories, and a :title override from
    // elfeed-search-set-entry-title. The override wins, as it does in
    // classic's search buffer; a refetch replaces it for entries the
    // feed still serves, so it mostly matters for old entries.
    const Value *meta = v->children[9].get();
    extract_authors(meta, out.authors);
    if (meta && meta->type == Value::Type::List) {
        std::string t = as_string(meta->get("title"));
        if (!t.empty()) out.title = std::move(t);
    }
    out.title = fix_utf8(std::move(out.title));

    return true;
}

// ---- Database writes -------------------------------------------------

// The import has its own write path rather than db_update_feed and
// db_add_entries, whose rules are made for refetches: they overwrite
// feed metadata and entry content wholesale and drop tags of entries
// that already exist. Here the classic record is history, and whatever
// Elfeed2 already fetched is fresher. Everything runs in one
// transaction, so a parse error late in the file leaves the database
// untouched and a distro SQLite with synchronous=FULL syncs once.
class Importer {
public:
    Importer(Elfeed *app, ImportStats &stats) : app_(app), stats_(stats)
    {
        for (auto &f : app->feeds) subscribed_.insert(f.url);
    }

    ~Importer()
    {
        for (sqlite3_stmt *s : stmts_) sqlite3_finalize(s);
        if (in_txn_)
            sqlite3_exec(app_->db, "ROLLBACK", nullptr, nullptr, nullptr);
    }

    bool begin(std::string &err)
    {
        sqlite3 *db = app_->db;
        if (!db) { err = "database is not open"; return false; }
        if (sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) {
            err = std::string("database: ") + sqlite3_errmsg(db);
            return false;
        }
        in_txn_ = true;

        // New feed rows get everything classic knows. On an existing
        // row only empty title/author are filled in: the rest (and any
        // validators) belong to Elfeed2's own fetches.
        const char *feed_sql =
            "INSERT INTO feed (url,title,author,canonical_url,failures,"
            "last_update) VALUES (?,?,?,?,?,?)"
            " ON CONFLICT(url) DO UPDATE SET"
            " title=COALESCE(NULLIF(feed.title,''),excluded.title),"
            " author=COALESCE(NULLIF(feed.author,''),excluded.author)";
        const char *title_user_sql =
            "UPDATE feed SET title_user=? WHERE url=?"
            " AND (title_user IS NULL OR title_user='')";
        const char *stub_sql = "INSERT OR IGNORE INTO feed (url) VALUES (?)";
        const char *exists_sql =
            "SELECT 1 FROM entry WHERE namespace=? AND id=?";
        const char *entry_sql =
            "INSERT INTO entry (namespace,id,feed_url,title,link,date,"
            "content,content_type) VALUES (?,?,?,?,?,?,NULL,?)";
        const char *tag_sql =
            "INSERT OR IGNORE INTO entry_tag (namespace,entry_id,tag)"
            " VALUES (?,?,?)";
        const char *untag_sql =
            "DELETE FROM entry_tag WHERE namespace=? AND entry_id=?"
            " AND tag='unread'";
        const char *author_sql =
            "INSERT INTO entry_author (namespace,entry_id,seq,name,email,uri)"
            " VALUES (?,?,?,?,?,?)";
        const char *enc_sql =
            "INSERT INTO entry_enclosure"
            " (namespace,entry_id,seq,url,type,length) VALUES (?,?,?,?,?,?)";

        if (!prep(feed_sql, &feed_) || !prep(title_user_sql, &title_user_) ||
            !prep(stub_sql, &stub_) || !prep(exists_sql, &exists_) ||
            !prep(entry_sql, &entry_) || !prep(tag_sql, &tag_) ||
            !prep(untag_sql, &untag_) || !prep(author_sql, &author_) ||
            !prep(enc_sql, &enc_)) {
            err = std::string("database: ") + sqlite3_errmsg(db);
            return false;
        }

        // No INSERT trigger mirrors entry rows into entry_fts any more
        // (see the schema), so new entries are indexed here or never:
        // db_open's backfill runs only until the first success. Without
        // FTS5 the table doesn't exist and there is nothing to index.
        sqlite3_stmt *q = nullptr;
        if (sqlite3_prepare_v2(db,
                "SELECT 1 FROM sqlite_master WHERE name='entry_fts'",
                -1, &q, nullptr) == SQLITE_OK)
            have_fts_ = sqlite3_step(q) == SQLITE_ROW;
        sqlite3_finalize(q);
        if (have_fts_ &&
            (!prep("SELECT title,link,content FROM entry WHERE rowid=?",
                   &fts_sel_) ||
             !prep("INSERT OR REPLACE INTO entry_fts(rowid,title,link,content)"
                   " VALUES (?,?,?,?)", &fts_ins_))) {
            err = std::string("database: ") + sqlite3_errmsg(db);
            return false;
        }
        return true;
    }

    bool commit(std::string &err)
    {
        // Index after all row writes, as db_add_entries does: each
        // statement with a statement journal flushes FTS5's pending
        // data, so indexing per entry would cut a segment per entry.
        for (sqlite3_int64 r : fts_rowids_) {
            sqlite3_bind_int64(fts_sel_, 1, r);
            bool ok = sqlite3_step(fts_sel_) == SQLITE_ROW;
            if (ok) {
                sqlite3_bind_int64(fts_ins_, 1, r);
                for (int i = 0; i < 3; i++)
                    sqlite3_bind_value(fts_ins_, i + 2,
                                       sqlite3_column_value(fts_sel_, i));
                ok = sqlite3_step(fts_ins_) == SQLITE_DONE;
                sqlite3_reset(fts_ins_);
            }
            sqlite3_reset(fts_sel_);
            if (!ok) {
                err = std::string("database: full-text index: ") +
                      sqlite3_errmsg(app_->db);
                return false;  // the destructor rolls back
            }
        }

        in_txn_ = false;
        if (sqlite3_exec(app_->db, "COMMIT", nullptr, nullptr, nullptr)
                != SQLITE_OK) {
            err = std::string("database: ") + sqlite3_errmsg(app_->db);
            sqlite3_exec(app_->db, "ROLLBACK", nullptr, nullptr, nullptr);
            return false;
        }
        return true;
    }

    // One key/value pair from the :feeds or :entries hash table.
    void add(bool is_feed, const Value *key, const Value *val)
    {
        if (is_feed) {
            Feed f;
            if (extract_feed(key, val, f)) {
                write_feed(f);
                stats_.feeds_imported++;
            }
        } else {
            Entry e;
            if (!extract_entry(key, val, e) || e.feed_url.empty()) {
                stats_.entries_skipped++;
                return;
            }
            write_entry(e);
        }
    }

private:
    bool prep(const char *sql, sqlite3_stmt **out)
    {
        if (sqlite3_prepare_v2(app_->db, sql, -1, out, nullptr) != SQLITE_OK)
            return false;
        stmts_.push_back(*out);
        return true;
    }

    static void text(sqlite3_stmt *s, int i, const std::string &v)
    {
        sqlite3_bind_text(s, i, v.c_str(), (int)v.size(), SQLITE_TRANSIENT);
    }

    bool step(sqlite3_stmt *s, const char *what, const std::string &id)
    {
        int rc = sqlite3_step(s);
        sqlite3_reset(s);
        if (rc == SQLITE_DONE || rc == SQLITE_ROW) return true;
        elfeed_log(app_, LOG_ERROR, "import %s [%s]: %s", what, id.c_str(),
                   sqlite3_errmsg(app_->db));
        return false;
    }

    void write_feed(const Feed &f)
    {
        known_feeds_.insert(f.url);
        sqlite3_clear_bindings(feed_);
        text(feed_, 1, f.url);
        text(feed_, 2, f.title);
        text(feed_, 3, f.author);
        text(feed_, 4, f.canonical_url);
        sqlite3_bind_int(feed_, 5, f.failures);
        sqlite3_bind_double(feed_, 6, f.last_update);
        if (!step(feed_, "feed", f.url)) return;

        // Subscribed feeds take their title override from the config
        // only: startup and Reload Config reset title_user for them, so
        // an imported one would show until the next restart and vanish.
        if (!f.user_title.empty() && !subscribed_.count(f.url)) {
            text(title_user_, 1, f.user_title);
            text(title_user_, 2, f.url);
            step(title_user_, "feed title", f.url);
        }
    }

    // Entries whose feed-id names no feed record would fail the
    // entry.feed_url foreign key; give them a bare row instead of
    // dropping them, the same row db_set_user_title creates.
    void ensure_feed(const std::string &url)
    {
        if (!known_feeds_.insert(url).second) return;
        text(stub_, 1, url);
        step(stub_, "feed", url);
    }

    void write_entry(const Entry &e)
    {
        ensure_feed(e.feed_url);

        text(exists_, 1, e.namespace_);
        text(exists_, 2, e.id);
        bool existed = sqlite3_step(exists_) == SQLITE_ROW;
        sqlite3_reset(exists_);

        if (existed) {
            // Already fetched by Elfeed2: its content, authors and
            // enclosures are newer than anything classic has, so only
            // tags merge. Classic's tags are added, but `unread`
            // survives only if both sides have it, so an entry read in
            // either reader stays read.
            bool unread = std::find(e.tags.begin(), e.tags.end(),
                                    "unread") != e.tags.end();
            if (!unread) {
                text(untag_, 1, e.namespace_);
                text(untag_, 2, e.id);
                step(untag_, "tag", e.id);
            }
            for (auto &t : e.tags) {
                if (t == "unread") continue;
                add_tag(e, t);
            }
            stats_.entries_existing++;
            stats_.entries_imported++;
            return;
        }

        text(entry_, 1, e.namespace_);
        text(entry_, 2, e.id);
        text(entry_, 3, e.feed_url);
        text(entry_, 4, e.title);
        text(entry_, 5, e.link);
        sqlite3_bind_double(entry_, 6, e.date);
        if (e.content_type.empty())
            sqlite3_bind_null(entry_, 7);
        else
            text(entry_, 7, e.content_type);
        if (!step(entry_, "entry", e.id)) return;
        if (have_fts_)
            fts_rowids_.push_back(sqlite3_last_insert_rowid(app_->db));

        for (auto &t : e.tags) add_tag(e, t);
        for (size_t i = 0; i < e.authors.size(); i++) {
            const Author &a = e.authors[i];
            text(author_, 1, e.namespace_);
            text(author_, 2, e.id);
            sqlite3_bind_int(author_, 3, (int)i);
            text(author_, 4, a.name);
            text(author_, 5, a.email);
            text(author_, 6, a.uri);
            step(author_, "author", e.id);
        }
        for (size_t i = 0; i < e.enclosures.size(); i++) {
            const Enclosure &enc = e.enclosures[i];
            text(enc_, 1, e.namespace_);
            text(enc_, 2, e.id);
            sqlite3_bind_int(enc_, 3, (int)i);
            text(enc_, 4, enc.url);
            text(enc_, 5, enc.type);
            sqlite3_bind_int64(enc_, 6, (sqlite3_int64)enc.length);
            step(enc_, "enclosure", e.id);
        }
        stats_.entries_imported++;
    }

    void add_tag(const Entry &e, const std::string &tag)
    {
        text(tag_, 1, e.namespace_);
        text(tag_, 2, e.id);
        text(tag_, 3, tag);
        step(tag_, "tag", e.id);
    }

    Elfeed *app_;
    ImportStats &stats_;
    bool in_txn_ = false;
    std::unordered_set<std::string> subscribed_;
    std::unordered_set<std::string> known_feeds_;
    std::vector<sqlite3_stmt *> stmts_;
    sqlite3_stmt *feed_ = nullptr, *title_user_ = nullptr, *stub_ = nullptr;
    sqlite3_stmt *exists_ = nullptr, *entry_ = nullptr, *tag_ = nullptr;
    sqlite3_stmt *untag_ = nullptr, *author_ = nullptr, *enc_ = nullptr;
    sqlite3_stmt *fts_sel_ = nullptr, *fts_ins_ = nullptr;
    bool have_fts_ = false;
    std::vector<sqlite3_int64> fts_rowids_;
};

// ---- Index walk ------------------------------------------------------

// A :feeds / :entries value that was parsed whole (only when it comes
// before :version, which classic never writes).
static void walk_table_value(const Value *table, Importer &imp, bool is_feed)
{
    if (!table || table->type != Value::Type::Struct ||
        table->s != "hash-table")
        return;
    // Struct children for a hash-table are the property list that
    // follows the name; the pairs are the list after `data`.
    const Value *data = nullptr;
    for (size_t i = 0; i + 1 < table->children.size(); i++) {
        if (table->children[i] && table->children[i]->is_symbol("data")) {
            data = table->children[i + 1].get();
            break;
        }
    }
    if (!data || data->type != Value::Type::List) return;
    for (size_t i = 0; i + 1 < data->children.size(); i += 2)
        imp.add(is_feed, data->children[i].get(),
                data->children[i + 1].get());
}

// Stream a :feeds / :entries value straight from the text, one pair at
// a time. The header fields before `data` vary by Emacs version (size,
// rehash-size, ... or just test), so they're skipped by name.
static bool stream_table(Parser &p, Importer &imp, bool is_feed)
{
    if (!p.consume("#s(")) {
        // Not the usual shape; parse it whole and let the type checks
        // in walk_table_value decide.
        ValuePtr v = p.read();
        if (!v) return false;
        walk_table_value(v.get(), imp, is_feed);
        return true;
    }
    ValuePtr name = p.read();
    if (!name) return false;
    if (!name->is_symbol("hash-table")) return p.skip_rest_of_list();
    for (;;) {
        if (p.eof()) { p.set_error("unterminated list"); return false; }
        if (p.consume(")")) return true;
        ValuePtr k = p.read();
        if (!k) return false;
        if (!k->is_symbol("data") || !p.consume("(")) {
            if (!p.skip()) return false;
            continue;
        }
        for (;;) {
            if (p.eof()) { p.set_error("unterminated list"); return false; }
            if (p.consume(")")) break;
            ValuePtr hk = p.read();
            if (!hk) return false;
            if (p.consume(")")) break;  // odd element count
            ValuePtr hv = p.read();
            if (!hv) return false;
            imp.add(is_feed, hk.get(), hv.get());
        }
    }
}

// Walk one top-level list as a plist. Returns 1 if it was the real
// index (integer :version) and was imported, 0 if it was something
// else (the dummy index), -1 on a parse error.
static int walk_index(Parser &p, Importer &imp)
{
    p.consume("(");
    enum { UNKNOWN, REAL, OTHER } version = UNKNOWN;
    std::vector<std::pair<bool, ValuePtr>> pending;
    for (;;) {
        if (p.eof()) { p.set_error("unterminated list"); return -1; }
        if (p.consume(")")) break;
        ValuePtr key = p.read();
        if (!key) return -1;
        if (version == OTHER) {
            if (!p.skip()) return -1;
            continue;
        }
        if (key->is_keyword("version")) {
            ValuePtr v = p.read();
            if (!v) return -1;
            version = v->type == Value::Type::Int ? REAL : OTHER;
            continue;
        }
        bool feeds = key->is_keyword("feeds");
        if (!feeds && !key->is_keyword("entries")) {
            if (!p.skip()) return -1;  // :index and anything else
            continue;
        }
        if (version == REAL) {
            if (!stream_table(p, imp, feeds)) return -1;
        } else {
            ValuePtr v = p.read();
            if (!v) return -1;
            pending.emplace_back(feeds, std::move(v));
        }
    }
    if (version != REAL) return 0;
    // Feeds first, so entries find their feed rows.
    for (auto &[is_feed, v] : pending)
        if (is_feed) walk_table_value(v.get(), imp, true);
    for (auto &[is_feed, v] : pending)
        if (!is_feed) walk_table_value(v.get(), imp, false);
    return 1;
}

} // anonymous namespace

// ---- Top-level --------------------------------------------------------

ImportStats import_classic_elfeed(Elfeed *app, const std::string &path)
{
    ImportStats stats;

    wxFFile f;
    if (!f.Open(wxString::FromUTF8(path), "rb")) {
        stats.error = "cannot open: " + path;
        return stats;
    }
    wxFileOffset len = f.Length();
    if (len <= 0) {
        stats.error = "empty file";
        return stats;
    }
    std::string buf((size_t)len, '\0');
    if (f.Read(buf.data(), (size_t)len) != (size_t)len) {
        stats.error = "short read";
        return stats;
    }

    auto fail = [&stats](std::string msg) {
        // Everything was rolled back, so nothing was imported.
        stats = ImportStats{};
        stats.error = std::move(msg);
        return stats;
    };

    std::string err;
    Importer imp(app, stats);
    if (!imp.begin(err)) return fail(err);

    Parser p(buf.data(), buf.size());
    bool found = false;
    while (!found && !p.eof()) {
        if (!p.looking_at("(")) {
            if (!p.skip()) return fail("parse error: " + p.error());
            continue;
        }
        int r = walk_index(p, imp);
        if (r < 0) return fail("parse error: " + p.error());
        found = r > 0;
    }
    if (!found) return fail("no real index found in file");
    if (!imp.commit(err)) return fail(err);
    return stats;
}
