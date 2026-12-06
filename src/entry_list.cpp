#include "entry_list.hpp"
#include "main_frame.hpp"
#include "util.hpp"

#include <wx/dc.h>
#include <wx/event.h>
#include <wx/dcscreen.h>
#include <wx/font.h>
#include <wx/variant.h>

#include <algorithm>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#ifdef __WXMAC__
#include <CoreText/CoreText.h>

// Build a wxFont based on the system font at `point_size` with the
// "monospaced numbers" OpenType feature enabled. Letters and
// punctuation stay in their natural proportional shapes; only
// digits get equal advance widths so successive dates line up.
// macOS exposes this via Core Text feature settings; wxFont has a
// CTFontRef constructor we can pass the result to.
static wxFont tabular_system_font(double point_size)
{
    CTFontRef base = CTFontCreateUIFontForLanguage(
        kCTFontUIFontSystem, (CGFloat)point_size, NULL);
    if (!base) return *wxNORMAL_FONT;

    int feat_type = kNumberSpacingType;
    int feat_sel  = kMonospacedNumbersSelector;
    CFNumberRef nType = CFNumberCreate(NULL, kCFNumberIntType, &feat_type);
    CFNumberRef nSel  = CFNumberCreate(NULL, kCFNumberIntType, &feat_sel);

    const void *fkeys[] = {
        kCTFontFeatureTypeIdentifierKey,
        kCTFontFeatureSelectorIdentifierKey,
    };
    const void *fvals[] = { nType, nSel };
    CFDictionaryRef feature = CFDictionaryCreate(
        NULL, fkeys, fvals, 2,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(nType); CFRelease(nSel);

    const void *farr[] = { feature };
    CFArrayRef features = CFArrayCreate(NULL, farr, 1,
                                        &kCFTypeArrayCallBacks);
    CFRelease(feature);

    const void *akeys[] = { kCTFontFeatureSettingsAttribute };
    const void *avals[] = { features };
    CFDictionaryRef attrs = CFDictionaryCreate(
        NULL, akeys, avals, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(features);

    CTFontDescriptorRef desc =
        CTFontDescriptorCreateWithAttributes(attrs);
    CFRelease(attrs);

    CTFontRef tabular =
        CTFontCreateCopyWithAttributes(base, 0.0, NULL, desc);
    CFRelease(base);
    CFRelease(desc);

    if (!tabular) return *wxNORMAL_FONT;
    wxFont f(tabular);
    CFRelease(tabular);
    return f;
}
#endif  // __WXMAC__

// Renders the cell text using the system font with tabular figures
// so successive rows' digits align. On macOS the system font's
// "monospaced numbers" OpenType feature does this without changing
// the typeface — letters/dashes look identical to the rest of the
// list. On other platforms we fall back to the default font (the
// renderer becomes a no-op wrapper); fix per-platform if it ever
// matters there.
class TabularTextRenderer : public wxDataViewCustomRenderer {
public:
    TabularTextRenderer()
        : wxDataViewCustomRenderer(
              "string", wxDATAVIEW_CELL_INERT, wxALIGN_LEFT) {}

    bool SetValue(const wxVariant &v) override {
        value_ = v.GetString();
        return true;
    }
    bool GetValue(wxVariant &v) const override {
        v = value_;
        return true;
    }

    wxSize GetSize() const override {
        // Measure with the same weight Render() will use, otherwise
        // the framework reserves a too-narrow cell and truncates
        // bold rows ("2026...21"). GetAttr is populated by the
        // framework before this call, same as in Render.
        wxScreenDC dc;
        dc.SetFont(font_for_cell());
        return dc.GetTextExtent(value_);
    }

    bool Render(wxRect rect, wxDC *dc, int state) override {
        const wxDataViewItemAttr &attr = GetAttr();
        wxFont saved_font = dc->GetFont();
        wxColour saved_fg = dc->GetTextForeground();
        dc->SetFont(font_for_cell());
        if (attr.HasColour()) dc->SetTextForeground(attr.GetColour());
        RenderText(value_, 0, rect, dc, state);
        dc->SetFont(saved_font);
        dc->SetTextForeground(saved_fg);
        return true;
    }

private:
    wxFont font_for_cell() const {
        wxDataViewCtrl *view = GetView();
        wxFont base = view ? view->GetFont() : *wxNORMAL_FONT;
        const wxDataViewItemAttr &attr = GetAttr();
        bool bold = attr.GetBold(), italic = attr.GetItalic();
#ifdef __WXMAC__
        // Cocoa calls GetSize before every Render, so building the
        // Core Text font per call cost two font constructions per
        // painted cell. The view font changes only on zoom, which
        // the size key catches.
        double size = base.GetFractionalPointSize();
        if (size != cached_size_) {
            for (auto &f : cached_) f = wxFont();
            cached_size_ = size;
        }
        wxFont &f = cached_[(bold ? 1 : 0) | (italic ? 2 : 0)];
        if (!f.IsOk()) {
            f = tabular_system_font(size);
            if (bold)   f.MakeBold();
            if (italic) f.MakeItalic();
        }
        return f;
#else
        if (bold)   base.MakeBold();
        if (italic) base.MakeItalic();
        return base;
#endif
    }

#ifdef __WXMAC__
    mutable double cached_size_ = 0;
    mutable wxFont cached_[4];  // indexed by bold | italic << 1
#endif
    wxString value_;
};

static bool has_tag(const Entry &e, const char *tag)
{
    return std::find(e.tags.begin(), e.tags.end(), tag) != e.tags.end();
}

// ---- Model ----------------------------------------------------------

class EntryListModel : public wxDataViewVirtualListModel {
public:
    EntryListModel(Elfeed *app) : app_(app) {}

    unsigned int GetColumnCount() const override { return 4; }

    wxString GetColumnType(unsigned int) const override
    {
        return "string";
    }

    void GetValueByRow(wxVariant &value,
                       unsigned int row,
                       unsigned int col) const override
    {
        if (row >= app_->entries.size()) { value = wxString(); return; }
        const Entry &e = app_->entries[row];
        switch (col) {
        case 0:
            value = wxString::FromUTF8(format_date(e.date));
            return;
        case 1:
            value = lossy_utf8(e.title);
            return;
        case 2: {
            auto it = app_->feed_titles.find(e.feed_url);
            value = lossy_utf8(
                it != app_->feed_titles.end() ? it->second : e.feed_url);
            return;
        }
        case 3: {
            std::string tags;
            for (auto &t : e.tags) {
                if (!tags.empty()) tags += ',';
                tags += t;
            }
            value = lossy_utf8(tags);
            return;
        }
        }
        value = wxString();
    }

    bool SetValueByRow(const wxVariant &, unsigned int, unsigned int) override
    {
        return false;  // read-only
    }

    // We sort app_->entries ourselves in EntryList::apply_sort, so
    // the backend's native sort needs to be a no-op. Without this,
    // wxDataViewVirtualListModel's default implementation reverses
    // the display for descending sorts (it returns pos2-pos1),
    // stacking a second sort on top of ours. The display would end
    // up reverse-ordered from our vector and row+1 advance would
    // visit rows "at random".
    int Compare(const wxDataViewItem &, const wxDataViewItem &,
                unsigned int, bool) const override
    {
        return 0;
    }

    bool GetAttrByRow(unsigned int row, unsigned int /*col*/,
                      wxDataViewItemAttr &attr) const override
    {
        if (row >= app_->entries.size()) return false;
        const Entry &e = app_->entries[row];
        bool used = false;
        if (has_tag(e, "unread")) {
            attr.SetBold(true);
            used = true;
        }
        // First-match-wins per `color TAG #RGB` directives. Walked
        // in config order so the user controls priority by stanza
        // sequence; duplicate `color` entries for the same tag let
        // the earliest definition win.
        for (auto &tc : app_->tag_colors) {
            if (has_tag(e, tc.first.c_str())) {
                uint32_t c = tc.second;
                attr.SetColour(wxColour(
                    (unsigned char)((c >> 16) & 0xFF),
                    (unsigned char)((c >> 8)  & 0xFF),
                    (unsigned char)( c        & 0xFF)));
                used = true;
                break;
            }
        }
        return used;
    }

private:
    Elfeed *app_;
};

// ---- View -----------------------------------------------------------

EntryList::EntryList(wxWindow *parent, Elfeed *app, double zoom)
    : wxDataViewCtrl(parent, wxID_ANY,
                     wxDefaultPosition, wxDefaultSize,
                     wxDV_MULTIPLE | wxDV_ROW_LINES |
                     wxDV_VERT_RULES)
    , app_(app)
    , model_(new EntryListModel(app))
    , zoom_(zoom)
{
    AssociateModel(model_.get());
    dataview_disable_type_ahead(this);

    // Zoom before any column exists: Cocoa copies the control's font
    // into each column's cell when the column is created. Saved
    // column widths below were persisted at this same zoom.
    base_font_size_ = GetFont().GetFractionalPointSize();
    wxFont f = GetFont();
    f.SetFractionalPointSize(base_font_size_ * zoom_);
    SetFont(f);

    default_order_ = {"Date", "Title", "Feed", "Tags"};

    std::string saved_cols = db_load_ui_state(app_, "cols.entry_list");
    build_columns(dataview_parse_column_order(saved_cols));
    dataview_apply_columns(this, saved_cols);
    dataview_apply_sort(this, db_load_ui_state(app_, "sort.entry_list"));

    // Provide our own column-visibility menu — wxDataViewCtrl exposes
    // the right-click event but doesn't pop a menu by default.
    Bind(wxEVT_DATAVIEW_COLUMN_HEADER_RIGHT_CLICK,
         [this](wxDataViewEvent &) {
             dataview_show_column_menu(this, [this] { save_columns(); });
         });
    Bind(wxEVT_DATAVIEW_COLUMN_SORTED, &EntryList::on_sort, this);
}

static int ci_compare(const std::string &a, const std::string &b)
{
    size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; i++) {
        int ca = std::tolower((unsigned char)a[i]);
        int cb = std::tolower((unsigned char)b[i]);
        if (ca != cb) return ca - cb;
    }
    if (a.size() < b.size()) return -1;
    if (a.size() > b.size()) return 1;
    return 0;
}

void EntryList::apply_sort()
{
    DataViewSort s = dataview_current_sort(this);
    // Default: keep the SQL order (date DESC). That's the "recent
    // first" view users expect when they haven't chosen a sort.
    if (s.col < 0) return;

    // Stable sort so equal rows keep their date-DESC order as a
    // tiebreak — meaningful for Tags/Feed sorts where many entries
    // share the key. Preserves intuitive "within this group, newer
    // first" behavior at no cost.
    auto &entries = app_->entries;
    if (s.col == 2 || s.col == 3) {
        // Feed and Tags keys come from a hash lookup or a join, and
        // a listing holds only a handful of distinct values. Rank the
        // distinct keys once, then sort on integer ranks, rather
        // than rebuilding both keys on every one of the N log N
        // comparisons.
        std::vector<std::string> keys(entries.size());
        for (size_t i = 0; i < entries.size(); i++) {
            const Entry &e = entries[i];
            if (s.col == 2) {
                auto it = app_->feed_titles.find(e.feed_url);
                keys[i] = it != app_->feed_titles.end() ? it->second
                                                        : e.feed_url;
            } else {
                for (auto &t : e.tags) { keys[i] += t; keys[i] += ','; }
            }
        }
        std::vector<const std::string *> distinct;
        {
            std::unordered_set<std::string_view> seen;
            for (auto &k : keys)
                if (seen.insert(k).second) distinct.push_back(&k);
        }
        std::sort(distinct.begin(), distinct.end(),
                  [](const std::string *a, const std::string *b) {
                      return ci_compare(*a, *b) < 0;
                  });
        // Keys equal under ci_compare share a rank so that they
        // remain ties, as they were with the direct comparison.
        std::unordered_map<std::string_view, int> rank;
        int r = 0;
        for (size_t i = 0; i < distinct.size(); i++) {
            if (i > 0 && ci_compare(*distinct[i - 1], *distinct[i]) != 0)
                r++;
            rank.emplace(*distinct[i], r);
        }
        std::vector<int> key_rank(entries.size());
        for (size_t i = 0; i < entries.size(); i++)
            key_rank[i] = rank[keys[i]];

        std::vector<size_t> perm(entries.size());
        for (size_t i = 0; i < perm.size(); i++) perm[i] = i;
        bool asc = s.ascending;
        std::stable_sort(perm.begin(), perm.end(),
                         [&](size_t a, size_t b) {
                             return asc ? key_rank[a] < key_rank[b]
                                        : key_rank[a] > key_rank[b];
                         });
        // Move back into the same buffer, as stable_sort would have:
        // the preview holds a pointer into app->entries.
        std::vector<Entry> sorted;
        sorted.reserve(entries.size());
        for (size_t i : perm) sorted.push_back(std::move(entries[i]));
        std::move(sorted.begin(), sorted.end(), entries.begin());
        return;
    }

    std::stable_sort(
        entries.begin(), entries.end(),
        [col = s.col, asc = s.ascending]
        (const Entry &a, const Entry &b) {
            int c = 0;
            switch (col) {
            case 0:
                if (a.date != b.date) c = a.date < b.date ? -1 : 1;
                break;
            case 1:
                c = ci_compare(a.title, b.title);
                break;
            }
            return asc ? c < 0 : c > 0;
        });
}

static std::string entry_key(const Entry &e)
{
    std::string k = e.namespace_;
    k += '\0';
    k += e.id;
    return k;
}

void EntryList::on_sort(wxDataViewEvent &)
{
    db_save_ui_state(app_, "sort.entry_list",
                     dataview_serialize_sort(this).c_str());
    if (zooming_) {
        apply_sort();
        model_->Reset((unsigned int)app_->entries.size());
        return;
    }

    // Re-run the query rather than re-sorting app->entries in place.
    // The listing may be a capped subset chosen for the old order
    // (`#N`, or the live-typing cap), Date ascending must come from
    // SQL in that direction, and ties should fall back to date order
    // rather than to whatever the previous sort left. MainFrame's
    // requery picks the SQL direction from the new sort, re-homes the
    // primary row by identity, re-points the preview (which otherwise
    // holds a pointer into the refilled vector), leaves visual mode
    // and refreshes the status counts, so go through it.
    auto *frame = MainFrame::of(this);
    if (!frame) {
        apply_sort();
        model_->Reset((unsigned int)app_->entries.size());
        return;
    }
    std::unordered_set<std::string> keys;
    for (long r : selection()) {
        if ((size_t)r < app_->entries.size())
            keys.insert(entry_key(app_->entries[(size_t)r]));
    }
    frame->entries_changed();

    // requery keeps only the primary row selected; put back the rest
    // of a multi-row selection so the next r/u/+ acts on the same
    // entries.
    long cur = primary();
    if (keys.size() > 1) {
        wxDataViewItemArray items;
        for (size_t i = 0; i < app_->entries.size(); i++) {
            if ((long)i == cur || keys.count(entry_key(app_->entries[i])))
                items.push_back(model_->GetItem((unsigned)i));
        }
        set_selection_quietly(items, cur);
    }

    // Cocoa reloads (and scrolls to the top) again after this
    // handler returns, so scroll once that has happened.
    if (cur >= 0)
        CallAfter([this, cur] { ensure_visible_row(cur); });
}

void EntryList::save_columns()
{
    db_save_ui_state(app_, "cols.entry_list",
                     dataview_serialize_columns(this).c_str());
}

void EntryList::append_column(const wxString &title)
{
    const int flags = wxDATAVIEW_COL_RESIZABLE |
                      wxDATAVIEW_COL_REORDERABLE |
                      wxDATAVIEW_COL_SORTABLE;
    // Default widths follow the zoom so the Date column still fits
    // its text when the list starts zoomed without a saved layout.
    auto width = [this](int dip) {
        return (int)(FromDIP(dip) * zoom_ + 0.5);
    };
    if (title == "Date") {
        // Custom renderer (instead of AppendTextColumn) so dates
        // render in tabular figures and digits line up across rows
        // — proportional shapes for everything else.
        AppendColumn(new wxDataViewColumn(
            "Date", new TabularTextRenderer(), 0,
            width(90), wxALIGN_LEFT, flags));
    } else if (title == "Title") {
        // All four columns fit the default 650 DIP centre pane
        // (main_frame.cpp) with Tags in view. NSTableView adds about
        // 17 pt between cells and 10 pt at each edge, about 90 pt for
        // four columns, so Title gives that up on macOS.
#ifdef __WXMAC__
        const int title_dip = 200;
#else
        const int title_dip = 260;
#endif
        AppendTextColumn("Title", 1, wxDATAVIEW_CELL_INERT,
                         width(title_dip), wxALIGN_LEFT, flags);
    } else if (title == "Feed") {
        AppendTextColumn("Feed",  2, wxDATAVIEW_CELL_INERT,
                         width(150), wxALIGN_LEFT, flags);
    } else if (title == "Tags") {
        AppendTextColumn("Tags",  3, wxDATAVIEW_CELL_INERT,
                         width(120), wxALIGN_LEFT, flags);
    }
}

void EntryList::build_columns(const std::vector<std::string> &order)
{
    dataview_clear_columns(this);
    for (const auto &t :
         dataview_merge_column_order(order, default_order_)) {
        append_column(wxString::FromUTF8(t));
    }
}

// Rewrite each "title=W:h" item of a dataview_serialize_columns
// string with W scaled by ratio. Non-positive widths mean "default"
// to dataview_apply_columns, so they pass through untouched.
static std::string scale_column_widths(const std::string &cols,
                                       double ratio)
{
    std::string out;
    size_t pos = 0;
    while (pos < cols.size()) {
        size_t comma = cols.find(',', pos);
        if (comma == std::string::npos) comma = cols.size();
        std::string item = cols.substr(pos, comma - pos);
        pos = comma + 1;
        size_t eq = item.find('=');
        size_t colon = eq == std::string::npos
                     ? std::string::npos : item.find(':', eq);
        if (colon != std::string::npos) {
            int w = std::atoi(item.substr(eq + 1, colon - eq - 1).c_str());
            if (w > 0) {
                w = (int)(w * ratio + 0.5);
                item = item.substr(0, eq + 1) + std::to_string(w)
                     + item.substr(colon);
            }
        }
        if (!out.empty()) out += ',';
        out += item;
    }
    return out;
}

void EntryList::set_zoom(double zoom)
{
    if (zoom == zoom_) return;
    std::string cols = dataview_serialize_columns(this);
    std::string sort = dataview_serialize_sort(this);
    // The rebuild below drops the selection on macOS, which would
    // leave row actions and the reader with nothing to act on.
    std::vector<long> sel = selection();
    long cur = primary();

    wxFont f = GetFont();
    f.SetFractionalPointSize(base_font_size_ * zoom);
    SetFont(f);

    // The selection is the same before and after; any events the
    // rebuild and restore emit would only make MainFrame re-render
    // each restored row into the preview and lose the reader's
    // scroll position.
    wxEventBlocker block(this, wxEVT_DATAVIEW_SELECTION_CHANGED);

    // SetFont resizes the rows, but on macOS the text columns keep
    // the font their cells were created with, so rebuild them. Widths
    // scale with the text, like a browser zoom, so the Date column
    // doesn't truncate and the user's proportions survive.
    // Scale the serialized widths rather than reading GetWidth() back
    // after the rebuild: on GTK that reports the allocated width, which
    // is 0 for a fresh column until the next size-allocate.
    cols = scale_column_widths(cols, zoom / zoom_);
    zoom_ = zoom;
    build_columns(dataview_parse_column_order(cols));
    dataview_apply_columns(this, cols);
    zooming_ = true;
    dataview_apply_sort(this, sort);
    zooming_ = false;
    // The constructor applies saved widths as-is at the saved zoom,
    // so keep the two paired rather than waiting for app close.
    db_save_ui_state(app_, "cols.entry_list", cols.c_str());
    if (selection() != sel) {
        wxDataViewItemArray items;
        items.reserve(sel.size());
        for (long r : sel) items.push_back(model_->GetItem((unsigned)r));
        set_selection_quietly(items, cur);
    } else if (cur >= 0) {
        SetCurrentItem(model_->GetItem((unsigned int)cur));
    }
    Refresh();
}

void EntryList::reset_layout()
{
    build_columns(default_order_);
    db_save_ui_state(app_, "cols.entry_list", "");
    db_save_ui_state(app_, "sort.entry_list", "");
    // Caller (MainFrame) is expected to requery() afterwards to
    // restore SQL-order (date DESC) rows in app->entries.
}

void EntryList::refresh_items()
{
    // Re-apply current sort in case the new query results came back
    // in DB order (date DESC) but the user has a custom sort active.
    apply_sort();
    model_->Reset((unsigned int)app_->entries.size());
}

void EntryList::refresh_row(long row)
{
    if (row >= 0 && (size_t)row < app_->entries.size())
        model_->RowChanged((unsigned int)row);
}

long EntryList::primary() const
{
    wxDataViewItem item = GetCurrentItem();
    if (!item.IsOk()) return -1;
    return (long)model_->GetRow(item);
}

long EntryList::row_of(const wxDataViewItem &item) const
{
    if (!item.IsOk()) return -1;
    return (long)model_->GetRow(item);
}

std::vector<long> EntryList::selection() const
{
    wxDataViewItemArray sel;
    GetSelections(sel);
    std::vector<long> rows;
    rows.reserve(sel.size());
    for (auto &item : sel) {
        if (item.IsOk()) rows.push_back((long)model_->GetRow(item));
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

void EntryList::select_only(long row)
{
    if (row < 0 || (size_t)row >= app_->entries.size()) return;
    UnselectAll();
    wxDataViewItem item = model_->GetItem((unsigned int)row);
    Select(item);
    SetCurrentItem(item);
}

void EntryList::select_range(long lo, long hi, long primary)
{
    long n = (long)app_->entries.size();
    if (lo < 0) lo = 0;
    if (hi >= n) hi = n - 1;
    if (lo > hi) return;
    wxDataViewItemArray items;
    items.reserve((size_t)(hi - lo + 1));
    for (long r = lo; r <= hi; r++)
        items.push_back(model_->GetItem((unsigned int)r));
    set_selection_quietly(items, primary >= lo && primary <= hi
                                     ? primary : -1);
}

void EntryList::set_selection_quietly(const wxDataViewItemArray &items,
                                      long primary)
{
    // Per-row Select() is one native call each, quadratic on Cocoa,
    // and on macOS each fires SELECTION_CHANGED with the row just
    // added as current, so MainFrame rendered every row of a visual
    // range into the preview (and prefetched all their images).
    wxEventBlocker block(this, wxEVT_DATAVIEW_SELECTION_CHANGED);
    SetSelections(items);
    if (primary >= 0 && (size_t)primary < app_->entries.size())
        SetCurrentItem(model_->GetItem((unsigned int)primary));
}

void EntryList::ensure_visible_row(long row)
{
    if (row < 0 || (size_t)row >= app_->entries.size()) return;
    EnsureVisible(model_->GetItem((unsigned int)row));
}

int EntryList::desired_row_count() const
{
    // Estimate row height from the control's font. wxDataViewCtrl
    // doesn't expose a reliable "measured row height" when the
    // view might still be empty (no rendered row to query), and
    // "char height plus a few pixels of padding" matches what the
    // generic backend produces on all three platforms closely
    // enough for our bounding purpose.
    int row_h = GetCharHeight() + FromDIP(6);
    if (row_h < 10) row_h = FromDIP(22);

    int client_h = GetClientSize().GetHeight();
    int visible  = client_h / row_h;
    if (visible < 1) visible = 1;

    // Scroll buffer: 3× the visible count so a user who flings
    // the scrollbar down a page or two doesn't land on a
    // truncated view. Classic-Elfeed "stop once the window is
    // filled" behaviour scaled up slightly for flickability.
    int cap = visible * 3;
    // Floor: narrow windows shouldn't punish the filter (50 rows
    // is basically free).  Ceiling: stop pathological requests
    // from ballooning, while still giving explicit `#N` an out
    // above it (that path overrides this default in db.cpp).
    if (cap < 50)   cap = 50;
    if (cap > 2000) cap = 2000;
    return cap;
}
