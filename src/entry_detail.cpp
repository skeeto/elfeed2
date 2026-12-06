#include "entry_detail.hpp"
#include "image_cache.hpp"
#include "main_frame.hpp"
#include "util.hpp"

#include <wx/colour.h>
#include <wx/cursor.h>
#include <wx/dcclient.h>
#include <wx/font.h>
#include <wx/html/htmlwin.h>
#include <wx/log.h>
#include <wx/settings.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/utils.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// wxHtmlWindow opens every <img src> and background= in the page
// through wxFileSystem, and the feed picks those URLs. Its local file
// handler takes any file: URL, which on Windows includes UNC paths:
// merely displaying an entry would make the app connect to a host of
// the feed's choosing over SMB. The only images the pane is meant to
// show are the data: URIs image_cache_inline produces (or feeds embed),
// so allow those and nothing else. Allowlisted rather than denying
// file:, because the URL seen here is wxURI-normalized while the file
// system opens the original string.
class PreviewHtmlWindow : public wxHtmlWindow {
public:
    using wxHtmlWindow::wxHtmlWindow;

    wxHtmlOpeningStatus OnOpeningURL(wxHtmlURLType, const wxString &url,
                                     wxString *) const override
    {
        return url.Left(5).Lower() == "data:" ? wxHTML_OPEN : wxHTML_BLOCK;
    }
};

// ---- Markup limits ------------------------------------------------
//
// wxHtml parses and lays out on the UI thread with nothing bounding
// what the markup can make it do, and the newest entry is rendered
// before the window is even usable, so one hostile entry could lock
// the user out at every launch:
//
// - Parsing recurses once per enclosing element, so a few thousand
//   nested tags overflow the stack (a 1 MiB stack on MSVC builds).
// - wxHtmlListCell lays each row out twice per layout of its parent,
//   at width 1 and then for real, so a list nested N deep costs 2^N:
//   24 levels of "<ul><li>x" is a 5 second layout.
// - A table allocates its full rows x columns grid, 32 bytes a slot,
//   and lays out in time quadratic in its column count, so a 61-byte
//   cell with large rowspan and colspan takes 2 GB.
//
// bound_html rewrites the page so none of these can get far, dropping
// the tags past each limit (their content stays). The limits sit far
// above what real feed content uses, so for everything but hostile or
// broken markup the page comes back unchanged, apart from script and
// style elements, which wxHtml never shows anyway, and the content's
// own <body> tags, whose colours fight the theme. This is a filter in
// front of the display, not at ingest, so it also covers entries
// already in the database and -DDEPS=LOCAL builds against system wx.

constexpr int kMaxNesting = 256;      // elements wx recurses into
constexpr int kMaxListNesting = 8;    // <ul>/<ol> levels
constexpr int kMaxTableSpan = 256;    // colspan/rowspan
constexpr int kMaxTableCols = 256;    // grid columns per table
constexpr long long kMaxTableSlots = 1 << 18;  // grid slots per page

bool html_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == '\f' || c == '\v';
}

// Tags whose wx handlers call ParseInner unconditionally (or nearly).
// For these, even an unclosed tag recurses, through the rest of its
// parent's content. Others recurse only when wx pairs them with a
// closing tag. Including a tag that doesn't costs a level for the rest
// of its parent, which nothing pops, so A is left to the caller: only
// an A with HREF recurses, and XHTML posts are full of <a id=x />.
bool parses_inner(const std::string &name)
{
    static const char *const names[] = {
        "ADDRESS", "B", "BIG", "BLOCKQUOTE", "CITE", "CODE", "DEL",
        "DIV", "DL", "EM", "FONT", "H1", "H2", "H3", "H4", "H5", "H6",
        "I", "KBD", "MAP", "OL", "PRE", "SAMP", "SMALL", "SPAN",
        "STRIKE", "STRONG", "SUB", "SUP", "TABLE", "TD", "TH", "TT", "U",
        "UL",
    };
    for (const char *n : names)
        if (name == n) return true;
    return false;
}

// If a comment starts at s[i] ('<'), return the index wxHtmlParser::
// SkipCommentTag leaves it at: the closing '>', or just past "<!-" if
// the comment never closes. npos if it's no comment.
size_t skip_comment(const std::string &s, size_t i)
{
    if (s.compare(i, 4, "<!--") != 0) return std::string::npos;
    int dashes = 0;
    for (size_t p = i + 4; p < s.size(); p++) {
        char c = s[p];
        if (dashes >= 2 && (c == ' ' || c == '\n' || c == '\r' || c == '\t'))
            continue;
        if (c == '>' && dashes >= 2) return p;
        dashes = c == '-' ? dashes + 1 : 0;
    }
    return i + 3;
}

// Locate the first `name` (uppercase) attribute value in s[beg, end),
// a whole tag, walking the attributes as wxHtmlTag's constructor does.
// [*vb, *ve) is the value without quotes, empty for an attribute
// without one, which wx keeps too.
bool tag_attr(const std::string &s, size_t beg, size_t end,
              const char *name, size_t *vb, size_t *ve)
{
    size_t i = beg + 1;
    while (i < end && !html_space(s[i]) && s[i] != '>') i++;  // tag name
    size_t n = std::strlen(name);
    while (i < end) {
        while (i < end && html_space(s[i])) i++;
        size_t nb = i;
        while (i < end && !html_space(s[i]) && s[i] != '=' && s[i] != '>')
            i++;
        size_t ne = i;
        while (i < end && html_space(s[i])) i++;
        bool valued = i < end && s[i] == '=';
        bool match = ne - nb == n;
        for (size_t k = 0; match && k < n; k++)
            match = std::toupper((unsigned char)s[nb + k]) == name[k];
        if (!valued) {
            if (match) {
                *vb = *ve = ne;
                return true;
            }
            if (i >= end || s[i] == '>') return false;
            continue;
        }
        i++;
        while (i < end && html_space(s[i])) i++;
        if (i >= end || s[i] == '>') return false;
        size_t b, e;
        char q = s[i];
        if (q == '"' || q == '\'') {
            b = i + 1;
            e = s.find(q, b);
            if (e == std::string::npos || e >= end) return false;
            i = e + 1;
        } else {
            b = i;
            while (i < end && !html_space(s[i]) && s[i] != '>') i++;
            e = i;
        }
        if (match) {
            *vb = b;
            *ve = e;
            return true;
        }
    }
    return false;
}

struct HtmlTok {
    size_t beg, end;        // source range, '<' through '>'
    std::string name;       // uppercase, without a closer's '/'
    bool closer = false;
    long pair = -1;         // token wx pairs this with
    bool drop = false;
    std::string repl;       // replacement text, if rewritten
    bool rewritten = false;
};

std::string bound_html(const std::string &s)
{
    // Pass 1: tokenize and pair tags the way wxHtmlTagsCache does. A
    // closer pairs with the nearest earlier same-name opener not yet
    // paired, ignoring nesting.
    std::vector<HtmlTok> toks;
    std::unordered_map<std::string, std::vector<size_t>> unpaired;
    // Where a search for </script or </style came up empty: no later
    // one can succeed, and searching again for every unclosed opener
    // would be quadratic.
    size_t no_close[2] = {std::string::npos, std::string::npos};
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '<') continue;
        size_t c = skip_comment(s, i);
        if (c != std::string::npos) {
            i = c;
            continue;
        }
        HtmlTok t;
        t.beg = i;
        size_t j = i + 1;
        while (j < s.size() && s[j] != '>' && !html_space(s[j]) &&
               j - i < 255)
            t.name += (char)std::toupper((unsigned char)s[j++]);
        size_t gt = s.find('>', j);
        if (gt == std::string::npos) break;  // no tag can follow either
        t.end = gt + 1;
        if (!t.name.empty() && t.name[0] == '/') {
            t.closer = true;
            t.name.erase(0, 1);
            auto it = unpaired.find(t.name);
            if (it != unpaired.end() && !it->second.empty()) {
                t.pair = (long)it->second.back();
                toks[it->second.back()].pair = (long)toks.size();
                it->second.pop_back();
            }
        } else if (t.name == "SCRIPT" || t.name == "STYLE") {
            // wx shows neither, so drop the whole element. That also
            // keeps markup-like text inside it away from the parser,
            // which would otherwise build tags from it.
            std::string close = "</" + t.name;
            size_t &none = no_close[t.name == "STYLE"];
            size_t k = gt + 1 < none ? gt + 1 : s.size();
            for (; k < s.size(); k++) {
                size_t m = 0;
                while (m < close.size() && k + m < s.size() &&
                       std::toupper((unsigned char)s[k + m]) == close[m])
                    m++;
                if (m == close.size()) break;
            }
            size_t ce = k < s.size() ? s.find('>', k) : std::string::npos;
            if (ce != std::string::npos) t.end = ce + 1;
            else none = std::min(none, gt + 1);
            t.drop = true;
            i = t.end - 1;
            toks.push_back(std::move(t));
            continue;
        } else {
            unpaired[t.name].push_back(toks.size());
        }
        toks.push_back(std::move(t));
        i = gt;
    }

    // Pass 2: walk the elements wx will recurse into, tracking depth,
    // list depth and each table's grid, and drop tags past the limits.
    struct Table {
        int rows = 0, cols = 0, row = -1, col = -1;
        std::vector<int> busy;  // per column: rows covered by spans
    };
    struct Open {
        size_t tok;
        bool list;
        bool table;
    };
    std::vector<Open> stack;
    std::vector<Table> tables;  // parallel to the Open entries with table
    std::vector<char> open(toks.size());
    int lists = 0;
    long long slots = 0;

    auto pop = [&]() {
        Open o = stack.back();
        stack.pop_back();
        open[o.tok] = 0;
        lists -= o.list;
        if (o.table) tables.pop_back();  // its slots stay allocated
    };

    // wx reads a span with wxString::ToLong and treats anything that
    // fails to parse, or is below 1, as 1. Values over the limit are
    // rewritten in place so wx and the slot count agree.
    auto span = [&](HtmlTok &t, const char *attr) {
        std::string tag = t.rewritten ? t.repl
                                      : s.substr(t.beg, t.end - t.beg);
        size_t vb, ve;
        if (!tag_attr(tag, 0, tag.size(), attr, &vb, &ve)) return 1;
        std::string v = tag.substr(vb, ve - vb);
        int n = 1;
        std::string repl;
        char *e;
        errno = 0;
        long long x = std::strtoll(v.c_str(), &e, 10);
        if (e != v.c_str() && *e == 0) {
            if (x > kMaxTableSpan || errno == ERANGE) {
                n = kMaxTableSpan;
                repl = std::to_string(n);
            } else if (x > 1) {
                n = (int)x;
            }
        } else if (v.find('&') != std::string::npos) {
            // wx decodes entities in values before parsing; rather
            // than decode them here too, pin it to the default.
            repl = "1";
        }
        if (!repl.empty()) {
            tag.replace(vb, ve - vb, repl);
            t.repl = std::move(tag);
            t.rewritten = true;
        }
        return n;
    };

    for (size_t k = 0; k < toks.size(); k++) {
        HtmlTok &t = toks[k];
        if (t.drop) continue;
        if (t.closer) {
            if (t.pair < 0) {
                // wx skips a closer it can't pair, but only after
                // searching every earlier tag for a partner.
                t.drop = true;
            } else if (toks[t.pair].drop) {
                t.drop = true;
            } else if (open[t.pair]) {
                // Elements opened inside and still open end here too:
                // wx clamps a child's extent to its parent's.
                while (stack.back().tok != (size_t)t.pair) pop();
                pop();
            }
            continue;
        }

        std::string base = t.name.substr(0, t.name.find('/'));
        // The page's colours are the themed wrapper's (render). wx
        // gives a nested <body> BGCOLOR to the whole window but keeps
        // the wrapper's text colour unless it sets TEXT too, so a
        // newsletter's white page came out white on white in dark mode.
        if (base == "BODY") t.drop = true;
        size_t hb, he;
        bool recurses = t.pair >= 0 || parses_inner(base) ||
                        (base == "A" &&
                         tag_attr(s, t.beg, t.end, "HREF", &hb, &he));
        bool list = base == "UL" || base == "OL";
        if (recurses && (int)stack.size() >= kMaxNesting) t.drop = true;
        if (list && lists >= kMaxListNesting) t.drop = true;

        if (!t.drop && !tables.empty() && (base == "TD" || base == "TH")) {
            // Replays wxHtmlTableCell::AddCell: a cell after <tr> starts
            // a new row, and each cell takes the next column not covered
            // by a span from above.
            Table &tb = tables.back();
            int cs = span(t, "COLSPAN");
            int rs = span(t, "ROWSPAN");
            int row = tb.col < 0 ? tb.row + 1 : tb.row;
            int c = tb.col < 0 ? -1 : tb.col;
            do c++;
            while (c < tb.cols && tb.busy[c] > row);
            int rows = std::max(tb.rows, row + rs);
            int cols = std::max(tb.cols, c + cs);
            long long grown = slots - (long long)tb.rows * tb.cols +
                              (long long)rows * cols;
            if (cols > kMaxTableCols || grown > kMaxTableSlots) {
                t.drop = true;
            } else {
                tb.busy.resize(cols, 0);
                for (int j = c; j < c + cs; j++)
                    tb.busy[j] = std::max(tb.busy[j], row + rs);
                tb.row = row;
                tb.col = c;
                tb.rows = rows;
                tb.cols = cols;
                slots = grown;
            }
        } else if (!t.drop && !tables.empty() && base == "TR") {
            tables.back().col = -1;
        }

        if (t.drop) {
            if (t.pair >= 0) toks[t.pair].drop = true;
            continue;
        }
        if (!recurses) continue;
        bool table = base == "TABLE";
        stack.push_back({k, list, table});
        open[k] = 1;
        lists += list;
        if (table) tables.emplace_back();
    }

    bool changed = false;
    for (auto &t : toks) changed |= t.drop || t.rewritten;
    if (!changed) return s;

    std::string out;
    out.reserve(s.size());
    size_t at = 0;
    for (auto &t : toks) {
        if (!t.drop && !t.rewritten) continue;
        out.append(s, at, t.beg - at);
        if (!t.drop) out.append(t.repl);
        at = t.end;
    }
    out.append(s, at, std::string::npos);
    return out;
}

// For plain strings spliced into the page, in text or in a
// double-quoted attribute.
std::string html_escape(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;";  break;
        case '<': out += "&lt;";   break;
        case '>': out += "&gt;";   break;
        case '"': out += "&quot;"; break;
        default:  out += c;
        }
    }
    return out;
}

// Plain-text content (Atom type="text", or no type at all) as HTML:
// escaped so "vec<int>()" survives, with its line breaks kept and the
// indentation of code or quoted mail held by &nbsp;, since wxHtml
// collapses whitespace runs. <pre> would keep all of it too, but wx
// never wraps inside <pre>, and long paragraphs would run off the
// pane. The XML formatting around the text is dropped: the blank
// lines at either end, and the indentation every line shares, which
// in "<summary>\n    text\n  </summary>" is the document's, not the
// text's.
static std::string text_to_html(const std::string &s)
{
    auto blank = [](char c) { return c == ' ' || c == '\t'; };
    auto ws = [&](char c) { return blank(c) || c == '\n' || c == '\r'; };
    size_t beg = 0, end = s.size();
    while (beg < end && ws(s[beg])) beg++;
    while (end > beg && ws(s[end - 1])) end--;
    while (beg > 0 && blank(s[beg - 1])) beg--;

    size_t dedent = std::string::npos;
    for (size_t i = beg; i < end;) {
        size_t n = 0;
        while (i + n < end && blank(s[i + n])) n++;
        if (i + n < end && s[i + n] != '\n' && s[i + n] != '\r')
            dedent = std::min(dedent, n);
        while (i < end && s[i] != '\n') i++;
        i++;
    }

    std::string out;
    out.reserve(end - beg + (end - beg) / 8);
    bool line_start = true;
    size_t skip = dedent;
    for (size_t i = beg; i < end; i++) {
        char c = s[i];
        if (line_start && skip && blank(c)) {
            skip--;
            continue;
        }
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;";  break;
        case '>': out += "&gt;";  break;
        case '\r':
            if (i + 1 < end && s[i + 1] == '\n') continue;
            [[fallthrough]];
        case '\n':
            out += "<br>";
            line_start = true;
            skip = dedent;
            continue;
        case '\t':
            out += "&nbsp;&nbsp;&nbsp;&nbsp;";
            break;
        case ' ':
            // Only the first space of a run may stay breakable;
            // the rest would collapse into it.
            if (line_start || (i > beg && blank(s[i - 1])))
                out += "&nbsp;";
            else
                out += ' ';
            continue;
        default:
            out += c;
        }
        line_start = false;
    }
    return out;
}

// The <body> tag every page is wrapped in, with colors that track the
// system theme so the preview reads correctly in dark mode. wxHtml has
// very limited CSS but honors the legacy bgcolor/text/link/vlink
// attributes. It's also the only way to color the window: SetPage
// resets the background to white, and only a BODY BGCOLOR changes it
// afterwards, so even the empty page needs the wrapper.
std::string themed_body()
{
    wxColour bg   = wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOW);
    wxColour fg   = wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOWTEXT);
    wxColour link = wxSystemSettings::GetColour(wxSYS_COLOUR_HOTLIGHT);
    char wrapper[256];
    snprintf(wrapper, sizeof(wrapper),
             "<body bgcolor='#%02x%02x%02x' text='#%02x%02x%02x' "
             "link='#%02x%02x%02x' vlink='#%02x%02x%02x'>",
             bg.Red(), bg.Green(), bg.Blue(),
             fg.Red(), fg.Green(), fg.Blue(),
             link.Red(), link.Green(), link.Blue(),
             link.Red(), link.Green(), link.Blue());
    return wrapper;
}

void show_blank(wxHtmlWindow *w)
{
    w->SetPage(wxString::FromUTF8(themed_body() + "</body>"));
}

} // namespace

EntryDetail::EntryDetail(wxWindow *parent, Elfeed *app)
    : wxPanel(parent, wxID_ANY)
    , app_(app)
{
    // wxST_ELLIPSIZE_* only affects drawing — wxStaticText's best-size
    // still reflects the full label width, so the sizer still pins the
    // pane's min width unless we also force a small MinSize. Picking a
    // tiny floor lets the sizer shrink the widget freely; the ellipsize
    // style kicks in to truncate the displayed text.
    const wxSize kShrinkable(FromDIP(20), -1);

    title_ = new wxStaticText(this, wxID_ANY, "(no entry selected)",
                              wxDefaultPosition, wxDefaultSize,
                              wxST_ELLIPSIZE_END);
    wxFont title_font = title_->GetFont();
    title_font.SetWeight(wxFONTWEIGHT_BOLD);
    title_font.SetPointSize(title_font.GetPointSize() + 2);
    title_->SetFont(title_font);
    title_->SetMinSize(kShrinkable);
    title_size_ = title_font.GetFractionalPointSize();

    subtitle_ = new wxStaticText(this, wxID_ANY, "",
                                 wxDefaultPosition, wxDefaultSize,
                                 wxST_ELLIPSIZE_END);
    subtitle_->SetMinSize(kShrinkable);
    text_size_ = subtitle_->GetFont().GetFractionalPointSize();
    // wxHtmlWinParser's default, which set_zoom(1.0) reproduces.
    html_font_size_ = std::max(wxNORMAL_FONT->GetPointSize(), 10);

    // Clickable URL label. We use wxStaticText instead of
    // wxHyperlinkCtrl because the latter has no ellipsize support and
    // a long URL would pin the pane's min width. We apply the
    // hyperlink look (blue + underline) manually and launch the
    // browser on left-click.
    link_ = new wxStaticText(this, wxID_ANY, "",
                             wxDefaultPosition, wxDefaultSize,
                             wxST_ELLIPSIZE_MIDDLE);
    link_->SetForegroundColour(
        wxSystemSettings::GetColour(wxSYS_COLOUR_HOTLIGHT));
    {
        wxFont f = link_->GetFont();
        f.SetUnderlined(true);
        link_->SetFont(f);
    }
    link_->SetCursor(wxCursor(wxCURSOR_HAND));
    link_->Bind(wxEVT_LEFT_UP, &EntryDetail::on_link_click, this);
    link_->SetMinSize(kShrinkable);
    link_->Hide();

    body_ = new PreviewHtmlWindow(this, wxID_ANY, wxDefaultPosition,
                                  wxDefaultSize, wxHW_SCROLLBAR_AUTO);
    // wxHtmlWindow's default link behavior is to navigate (load the
    // URL as a new HTML page in this same control), which fails for
    // http(s) since we don't register an internet FS handler — and
    // even if we did, in-pane navigation isn't what users want.
    // Route every link click to the system default browser.
    body_->Bind(wxEVT_HTML_LINK_CLICKED, [this](wxHtmlLinkEvent &e) {
        // wxHtmlWindow reports right-button releases (and macOS
        // Ctrl-clicks) as link clicks too; only a left click opens.
        const wxMouseEvent *m = e.GetLinkInfo().GetEvent();
        if (m && !m->LeftUp()) return;
        launch_link(e.GetLinkInfo().GetHref().utf8_string());
    });
    // Re-render on system theme switch (light ↔ dark) so the
    // preview's <body> wrapper picks up the new system colors.
    // wxEVT_SYS_COLOUR_CHANGED bubbles up to top-level windows;
    // bind on the panel and forward to relayout (which preserves
    // scroll position).
    Bind(wxEVT_SYS_COLOUR_CHANGED, [this](wxSysColourChangedEvent &e) {
        if (current_) relayout();
        else          show_blank(body_);
        e.Skip();
    });
    // Forward keypresses to MainFrame's on_detail_key, which
    // dispatches the reader-mode bindings (q/Escape to return to
    // the list, n/p to step entries, b/y/d/u to act on selection)
    // and falls through to the preset dispatcher and wxHtmlWindow's
    // native scrolling for anything else. wxEVT_CHAR_HOOK fires
    // before the html window's own key handling, which is what lets
    // us intercept plain letters at all.
    body_->Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &e) {
        if (auto *frame = MainFrame::of(this)) {
            frame->on_detail_key(e);
        } else {
            e.Skip();
        }
    });
    // Percent widths follow the pane by themselves; what doesn't is
    // the choice of which images get one. Most resizes leave every
    // image on the same side of the pane width, so re-render only
    // when one crosses, and only once a drag pauses.
    body_->Bind(wxEVT_SIZE, [this](wxSizeEvent &e) {
        e.Skip();  // wxHtmlWindow lays out the current page on resize
        int w = fit_width();
        auto shrunk = [](int img, int pane) {
            return pane > 0 && img > pane;
        };
        bool crossed = fit_.pinned && w != fit_width_;
        for (int img : fit_.widths) {
            crossed |= shrunk(img, fit_width_) != shrunk(img, w);
#ifdef __WXMSW__
            // wxMSW's image cell replaces its bitmap with the copy it
            // scaled for the last paint, so a percent width rescales
            // that copy from then on: narrow the pane and widen it
            // again, and the image stays blurry. Only a re-render
            // decodes the original again.
            crossed |= w != fit_width_ && shrunk(img, fit_width_);
#endif
        }
        if (crossed || fit_timer_.IsRunning())
            fit_timer_.StartOnce(150);
    });
    fit_timer_.SetOwner(this);
    Bind(wxEVT_TIMER,
         [this](wxTimerEvent &) {
             if (!current_) return;
             // Resizing images above the reading spot moves it, so
             // keep it at the same fraction of the document, as
             // set_zoom does, rather than at the same offset.
             int vx = 0, vy = 0;
             body_->GetViewStart(&vx, &vy);
             int old_h = body_->GetVirtualSize().GetHeight();
             render();
             int new_h = body_->GetVirtualSize().GetHeight();
             if (old_h > 0) vy = (int)((long long)vy * new_h / old_h);
             body_->Scroll(vx, vy);
         },
         fit_timer_.GetId());

    auto *sz = new wxBoxSizer(wxVERTICAL);
    int pad = FromDIP(6);
    sz->Add(title_,    0, wxEXPAND | wxALL, pad);
    sz->Add(subtitle_, 0, wxEXPAND | wxLEFT | wxRIGHT, pad);
    sz->Add(link_,     0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, pad);
    sz->Add(body_,     1, wxEXPAND);
    SetSizer(sz);

    // Not show_entry(nullptr): with nothing shown yet it returns early,
    // and the page wxHtmlWindow::Create set is unthemed.
    show_blank(body_);
}

void EntryDetail::on_link_click(wxMouseEvent &)
{
    if (!link_url_.empty()) launch_link(link_url_);
}

void EntryDetail::launch_link(const std::string &href)
{
    // Same-page anchors have no meaning outside the pane.
    if (href.empty() || href[0] == '#') return;
    if (open_in_browser(href)) return;
    auto *frame = MainFrame::of(this);
    if (frame)
        frame->flash_status(wxString::FromUTF8("Not a web link: " + href));
}

void EntryDetail::focus_body()
{
    if (body_) body_->SetFocus();
}

void EntryDetail::scroll_lines(int lines)
{
    // Drive the scroll the same way wxScrolled's native arrow-key
    // handler does: read the current view start and Scroll() to a
    // new row. wxHtmlWindow's ScrollLines() can no-op depending on
    // how its internal scroll rate ends up configured — Scroll()
    // moves a scroll unit reliably, which is also what WXK_DOWN /
    // WXK_UP produce for a single press.
    if (!body_ || lines == 0) return;
    int vx = 0, vy = 0;
    body_->GetViewStart(&vx, &vy);
    int new_vy = vy + lines;
    if (new_vy < 0) new_vy = 0;
    body_->Scroll(vx, new_vy);
}

void EntryDetail::set_zoom(double zoom)
{
    auto resize = [zoom](wxWindow *w, double base) {
        wxFont f = w->GetFont();  // keeps bold / underline
        f.SetFractionalPointSize(base * zoom);
        w->SetFont(f);
    };
    resize(title_, title_size_);
    resize(subtitle_, text_size_);
    resize(link_, text_size_);

    // Rebuild the size table wxHtmlWinParser derives by default
    // (wxGetDefaultHTMLFontSize / wxBuildFontSizes, both static in
    // winpars.cpp), so 100% reproduces the unzoomed parser state.
    // Not SetStandardFonts: with an empty face it substitutes the
    // system UI face for the default SWISS face (Helvetica, Arial),
    // so the first zoom would change the typeface, not just the size.
    int s = (int)std::lround(std::max(wxNORMAL_FONT->GetPointSize(), 10)
                             * zoom);
    html_font_size_ = s;
    int sizes[7] = {
        int(s * 0.75), int(s * 0.83), s, int(s * 1.2),
        int(s * 1.44), int(s * 1.73), int(s * 2),
    };

    // SetFonts re-lays out the page. Line positions all move, so
    // restore the scroll as a fraction of the document height.
    int vx = 0, vy = 0;
    body_->GetViewStart(&vx, &vy);
    int old_h = body_->GetVirtualSize().GetHeight();
    body_->SetFonts(wxEmptyString, wxEmptyString, sizes);
    int new_h = body_->GetVirtualSize().GetHeight();
    if (old_h > 0) vy = (int)((long long)vy * new_h / old_h);
    body_->Scroll(vx, vy);
    Layout();
}

void EntryDetail::show_entry(Entry *e)
{
    // Same entry as last time → nothing to do. Re-rendering is
    // expensive (DB detail load + HTML build + image cache pass)
    // and the visible content wouldn't change. Callers that want
    // to refresh the *same* entry's display (after a theme switch,
    // after image-cache draining) call relayout() instead, which
    // bypasses this guard. Important on platforms where
    // wxDataViewCtrl's selection-changed event fires on
    // programmatic Select() (macOS): without the guard, j/k would
    // render twice — once from the event handler and once from
    // move_selection's explicit sync_preview() call.
    //
    // Identity is namespace_/id, not the pointer: requery() refills
    // app->entries in place, so the same entry can come back at a new
    // address (rows inserted above it by a fetch) and a different
    // entry can land at the old one. The pointer alone would either
    // throw away the reading position or show stale content.
    bool same = e ? e->namespace_ == shown_ns_ && e->id == shown_id_
                  : !shown_;
    if (e == current_ && same) {
        // A requery rebuilds the Entry at the same address, but without
        // the content, authors and enclosures the listing query skips,
        // so the next relayout() would drop the Enclosure strip and
        // show "(no content)".
        if (e) {
            db_entry_load_details(app_, *e);
            db_entry_load_content(app_, *e);
        }
        return;
    }
    current_ = e;

    if (!e) {
        shown_ = false;
        shown_ns_.clear();
        shown_id_.clear();
        title_->SetLabel("(no entry selected)");
        subtitle_->SetLabel("");
        link_->Hide();
        show_blank(body_);
        body_->Scroll(0, 0);
        Layout();
        return;
    }
    same = same && shown_;
    shown_ = true;
    shown_ns_ = e->namespace_;
    shown_id_ = e->id;

    // Deferred load: the listing query skips content and the
    // author/enclosure sub-queries for speed. Fill them in now
    // (cheap: one-entry read) so the body, subtitle and enclosure
    // strip render properly.
    db_entry_load_details(app_, *e);
    db_entry_load_content(app_, *e);

    title_->SetLabelText(wxString::FromUTF8(e->title));

    std::string feed_title;
    auto fit = app_->feed_titles.find(e->feed_url);
    if (fit != app_->feed_titles.end()) feed_title = fit->second;
    else                                feed_title = e->feed_url;

    std::string authors;
    for (auto &a : e->authors) {
        if (!authors.empty()) authors += ", ";
        authors += a.name.empty() ? a.email : a.name;
    }

    subtitle_head_ = feed_title + "  ·  " + format_date(e->date);
    if (!authors.empty()) subtitle_head_ += "  ·  " + authors;
    set_subtitle(*e);

    if (!e->link.empty()) {
        link_url_ = e->link;
        link_->SetLabelText(wxString::FromUTF8(e->link));
        link_->Show();
    } else {
        link_url_.clear();
        link_->Hide();
    }

    // wxHtmlWindow::SetPage keeps the old scroll offset, so without
    // the reset a new entry opens partway down, wherever the previous
    // one was left. The same entry re-shown after a requery keeps its
    // position, restored explicitly as relayout() does.
    int vx = 0, vy = 0;
    if (same) body_->GetViewStart(&vx, &vy);
    render();
    body_->Scroll(vx, vy);
    Layout();
}

void EntryDetail::set_subtitle(const Entry &e)
{
    std::string tags;
    for (auto &t : e.tags) {
        if (!tags.empty()) tags += ", ";
        tags += t;
    }
    std::string sub = subtitle_head_;
    if (!tags.empty()) sub += "  (" + tags + ")";
    subtitle_->SetLabelText(wxString::FromUTF8(sub));
}

void EntryDetail::refresh_tags(const Entry &e)
{
    if (shown_ && e.namespace_ == shown_ns_ && e.id == shown_id_) {
        set_subtitle(e);
        Layout();  // a longer tag list may need the label to rewrap
    }
}

void EntryDetail::relayout()
{
    // Called when the image cache drained new bytes — the HTML body
    // needs to be re-rendered so wxHtmlWindow picks up the freshly
    // cached images as data URIs. Preserve the user's scroll position
    // so their reading spot doesn't jump.
    if (!current_) return;
    int vx = 0, vy = 0;
    body_->GetViewStart(&vx, &vy);
    render();
    body_->Scroll(vx, vy);
}

bool EntryDetail::waits_on(const std::string &url) const
{
    return shown_ && fit_.waiting.count(url);
}

void EntryDetail::render()
{
    if (!current_) return;
    const Entry *e = current_;

    // Enclosures rendered above the body. wxHtmlWindow handles
    // <a href> clicks by opening the default browser.
    std::string body;
    if (!e->enclosures.empty()) {
        body += "<p>";
        for (size_t i = 0; i < e->enclosures.size(); i++) {
            const Enclosure &enc = e->enclosures[i];
            if (i > 0) body += "<br>";
            body += "<b>Enclosure:</b> ";
            // pugixml already decoded these; wxHtml decodes entities
            // again, even without the semicolon (&lang, &copy).
            std::string url = html_escape(enc.url);
            body += "<a href=\"" + url + "\">" + url + "</a>";
            if (!enc.type.empty() || enc.length > 0) {
                body += " <i>(";
                if (!enc.type.empty()) body += html_escape(enc.type);
                if (enc.length > 0) {
                    if (!enc.type.empty()) body += ", ";
                    body += std::to_string(enc.length) + " bytes";
                }
                body += ")</i>";
            }
        }
        body += "</p><hr>";
    }

    // RSS, RDF and Atom (x)html bodies are stored as "html". Anything
    // else is plain text, as classic Elfeed treated it. Feeds that put
    // escaped HTML in untyped Atom content show markup here, as they
    // did there.
    std::string content = e->content_type == "html"
        ? e->content : text_to_html(e->content);
    if (!content.empty()) {
        body += content;
    } else if (e->enclosures.empty()) {
        body += "<p><i>(no content)</i></p>";
    }

    fit_width_ = fit_width();
    fit_ = {};

    // Swap external http(s) image URLs for cached data: URIs in the
    // same pass that queues fetches for the ones we don't have yet.
    // Cheap for a document with no images; only the fetched-and-not-
    // yet-cached images trigger background work. Skippable via the
    // `inline-images no` config directive — for slow hardware where
    // wx's image decoding stalls the UI, running with this off
    // leaves the http(s) src untouched so wxHtmlWindow shows its
    // broken-image placeholder without fetching. image_cache_inline
    // still runs then, to bound the size wx draws each image at.
    body = bound_html(body);
    body = image_cache_inline(app_, body, fit_width_, list_indent(), &fit_);

    // Inline colors on <font>, <span>, <a> and table cells still
    // override the wrapper's: it's a baseline, not a theme enforcement.
    body = themed_body() + body + "</body>";

    // wx decodes images while parsing and reports a corrupt or
    // truncated one through wxLogGui, a modal dialog at the next idle
    // that would come back on every re-render. A broken-image cell
    // already says it.
    wxLogNull quiet;
    body_->SetPage(wxString::FromUTF8(body));
}

int EntryDetail::list_indent() const
{
    // wxHtmlListCell indents each level by two character widths and
    // sets the marker in two more, where a character is the width of
    // "H" in the default body font (wxHtmlWinParser::InitParser): the
    // SWISS family at the parser's normal size, which set_zoom sets.
    wxClientDC dc(body_);
    dc.SetFont(wxFont(html_font_size_, wxFONTFAMILY_SWISS,
                      wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL));
    int w = 4 * dc.GetTextExtent("H").GetWidth();
    // In window pixels, which are physical on MSW; see fit_width.
    double scale = 1.0;
#ifndef wxHAS_DPI_INDEPENDENT_PIXELS
    scale = body_->GetDPIScaleFactor();
#endif
    return (int)std::ceil(w / scale);
}

int EntryDetail::fit_width() const
{
    // wxHtmlWindow::CreateLayout first lays out at the client width
    // with the vertical scrollbar forced on, and any page taller than
    // the pane keeps that width. Derive it from the outer size, never
    // the client size: CreateLayout toggles the scrollbar, and on MSW
    // that sends size events, synchronously, whose client width
    // depends on the scrollbar state of the moment. Measured from
    // that, render() and the size handler disagree, and each
    // re-render would schedule the next. A short page gets the
    // scrollbar's width back, so its shrunk images can stretch a few
    // pixels past their natural width, which beats a horizontal
    // scrollbar on long ones. Overlay scrollbars (macOS) take no
    // width, so there the last 16 px before an image fits shrink it
    // slightly.
    int w = body_->GetSize().GetWidth() -
            body_->GetWindowBorderSize().GetWidth() -
            wxSystemSettings::GetMetric(wxSYS_VSCROLL_X, body_);
    // Content is indented by wxHtmlWindow's borders on both sides:
    // 10 px, set by its constructor (SetBorders has no getter).
    w -= 2 * 10;
    // Image cells scale HTML pixels by the parser's pixel scale, which
    // wxHtmlWindow::DoSetPage sets to this only where window
    // coordinates are physical pixels (MSW). The borders aren't scaled.
    double scale = 1.0;
#ifndef wxHAS_DPI_INDEPENDENT_PIXELS
    scale = body_->GetDPIScaleFactor();
#endif
    return w > 0 ? (int)(w / scale) : 0;
}
