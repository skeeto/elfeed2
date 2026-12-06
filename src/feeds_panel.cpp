#include "feeds_panel.hpp"
#include "keys.hpp"
#include "main_frame.hpp"
#include "util.hpp"

#include <wx/clipbrd.h>
#include <wx/menu.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/time.h>
#include <wx/utils.h>
#include <wx/variant.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <unordered_set>

class FeedsPanelModel : public wxDataViewVirtualListModel {
public:
    FeedsPanelModel(FeedsPanel *owner) : owner_(owner) {}

    unsigned int GetColumnCount() const override { return 4; }
    wxString GetColumnType(unsigned int) const override { return "string"; }

    void GetValueByRow(wxVariant &value,
                       unsigned int row,
                       unsigned int col) const override
    {
        if (row >= owner_->rows_.size()) { value = wxString(); return; }
        const FeedsPanel::Row &r = owner_->rows_[row];
        if ((r.all || r.header) && col != 3) {
            // No single date or URL describes every feed; leave
            // those cells blank rather than invent one.
            if (col != 0)
                value = wxString();
            else if (r.all)
                value = wxString("(all feeds)");
            else
                value = lossy_utf8(r.title);
        } else if (col == 0) {
            // Title, with a small trailing arrow if the feed's fetch
            // URL resolved through a redirect. Users who want to see
            // the redirect target can enable the Canonical URL
            // column from the header right-click menu.
            std::string label = r.title;
            if (!r.canonical_url.empty()) label += "  ↳";
            value = lossy_utf8(label);
        } else if (col == 1) {
            value = wxString::FromUTF8(format_date(r.updated));
        } else if (col == 2) {
            value = lossy_utf8(r.canonical_url);
        } else if (col == 3) {
            // Blank rather than "0": most feeds are read through most
            // of the time, and a column of zeros buries the few rows
            // that actually have something new.
            value = r.unread > 0
                ? wxString::Format("%lld", (long long)r.unread)
                : wxString();
        } else {
            value = wxString();
        }
    }

    bool SetValueByRow(const wxVariant &, unsigned int, unsigned int) override
    {
        return false;
    }

    // Italic so the pseudo-rows don't read as feeds that happen to
    // be titled "(all feeds)" or "(untagged)"; bold so headers stand
    // out as section labels rather than feeds.
    bool GetAttrByRow(unsigned int row, unsigned int,
                      wxDataViewItemAttr &attr) const override
    {
        if (row >= owner_->rows_.size()) return false;
        const FeedsPanel::Row &r = owner_->rows_[row];
        if (!r.all && !r.header) return false;
        if (r.header) attr.SetBold(true);
        if (r.all || r.category.empty()) attr.SetItalic(true);
        return true;
    }

    // See EntryListModel::Compare — we sort owner_->rows_ ourselves,
    // so the backend's native sort must be a no-op.
    int Compare(const wxDataViewItem &, const wxDataViewItem &,
                unsigned int, bool) const override
    {
        return 0;
    }

private:
    FeedsPanel *owner_;
};

// Scoped FeedsPanel::quiet_ increment; nests, so helpers that are
// also called from inside other quiet sections can take their own.
namespace {
struct Quiet {
    int &n;
    explicit Quiet(int &n) : n(n) { n++; }
    ~Quiet() { n--; }
};
}

// Default Unread width in DIP, shared with the 0.3.x upgrade below
// so the space it takes from Title is exactly what the column gets.
// Counts need far less, but the header itself is cut off under about
// 55 on Windows, and GTK's larger header font still cuts it at 65.
static constexpr int unread_width_dip = 75;

// Title + Unread + Updated must fit the Feeds pane's default 350 DIP
// (main_frame.cpp), or the last column starts out of sight. Windows
// needs room for a vertical scrollbar besides. NSTableView on macOS
// adds about 17 pt between cells and 10 pt at each edge on top of the
// column widths, about 70 pt for three columns, so Title gives that up
// there.
#ifdef __WXMAC__
static constexpr int title_width_dip = 110;
#else
static constexpr int title_width_dip = 160;
#endif

// A cols.feeds string saved by 0.3.x has no Unread entry, so the merge
// inserts the column after Title at its default width, and with Title
// and Updated already filling the pane it lands out of view. Take its
// width out of the saved Title, as if the user had made room for it.
// The string isn't rewritten here; the next save_columns records the
// Unread entry, after which this no longer applies, so it happens
// once. 0.3.x strings carry no DPI tag and are applied as raw widths,
// so the adjustment is in the control's own units too.
static std::string make_room_for_unread(const std::string &saved,
                                        int unread_w, int min_title_w)
{
    auto order = dataview_parse_column_order(saved);
    if (order.empty() ||
        std::find(order.begin(), order.end(), "Unread") != order.end())
        return saved;
    std::string out;
    size_t pos = 0;
    while (pos < saved.size()) {
        size_t comma = saved.find(',', pos);
        if (comma == std::string::npos) comma = saved.size();
        std::string item = saved.substr(pos, comma - pos);
        pos = comma + 1;
        size_t colon = item.find(':');
        // Width 0 means "default" and a hidden Title gives up no room
        // on screen, so only a visible, sized Title shrinks.
        if (item.rfind("Title=", 0) == 0 && colon != std::string::npos &&
            item.substr(colon) == ":0") {
            int w = std::atoi(item.substr(6, colon - 6).c_str());
            if (w > 0) {
                w = std::max(w - unread_w, std::min(w, min_title_w));
                item = "Title=" + std::to_string(w) + item.substr(colon);
            }
        }
        if (!out.empty()) out += ',';
        out += item;
    }
    return out;
}

FeedsPanel::FeedsPanel(wxWindow *parent, Elfeed *app,
                       std::function<void(const std::string &,
                                          const std::string &, bool)>
                           on_activate)
    : wxPanel(parent, wxID_ANY)
    , app_(app)
    , on_activate_(std::move(on_activate))
{
    auto *sz = new wxBoxSizer(wxVERTICAL);

    list_ = new wxDataViewCtrl(this, wxID_ANY,
                               wxDefaultPosition, wxDefaultSize,
                               wxDV_SINGLE | wxDV_ROW_LINES);
    model_ = new FeedsPanelModel(this);
    list_->AssociateModel(model_.get());
    dataview_disable_type_ahead(list_);

    default_order_ = {"Title", "Unread", "Updated", "Canonical URL"};

    // Build columns in the saved display order (if any), then apply
    // saved widths / hidden / sort on top. First-run: no saved data,
    // build_columns(empty) falls back to default_order_.
    std::string saved_cols = make_room_for_unread(
        db_load_ui_state(app_, "cols.feeds"),
        FromDIP(unread_width_dip), FromDIP(80));
    build_columns(dataview_parse_column_order(saved_cols));
    dataview_apply_columns(list_, saved_cols);
    dataview_apply_sort(list_, db_load_ui_state(app_, "sort.feeds"));
    grouped_ = db_load_ui_state(app_, "feeds.grouped") != "0";
    sz->Add(list_, 1, wxEXPAND);
    SetSizer(sz);

    list_->Bind(wxEVT_DATAVIEW_ITEM_ACTIVATED,
                &FeedsPanel::on_activated, this);
    list_->Bind(wxEVT_DATAVIEW_SELECTION_CHANGED,
                &FeedsPanel::on_selection_changed, this);
    select_timer_.SetOwner(this);
    Bind(wxEVT_TIMER,
         [this](wxTimerEvent &) {
             if (select_pending_) {
                 select_pending_ = false;
                 emit_selection(false);
             }
         },
         select_timer_.GetId());
    list_->Bind(wxEVT_DATAVIEW_COLUMN_HEADER_RIGHT_CLICK,
                [this](wxDataViewEvent &) {
                    dataview_show_column_menu(list_,
                                              [this] { save_columns(); });
                });
    list_->Bind(wxEVT_DATAVIEW_ITEM_CONTEXT_MENU,
                &FeedsPanel::on_context_menu, this);
    list_->Bind(wxEVT_CHAR_HOOK, &FeedsPanel::on_key, this);
    list_->Bind(wxEVT_DATAVIEW_COLUMN_SORTED,
                &FeedsPanel::on_sort, this);

    refresh();
    sync_selection();
}

// Lowercase compare so "apple" sorts next to "Apple" rather than
// after all uppercase entries. Kept local to avoid pulling in a
// locale-collator dependency.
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

void FeedsPanel::apply_sort()
{
    DataViewSort s = dataview_current_sort(list_);
    // No explicit sort → default to title ascending, matching our
    // pre-sortable-headers behavior (most users expect to scan
    // feeds alphabetically).
    int col = s.col < 0 ? 0 : s.col;
    bool asc = s.col < 0 ? true : s.ascending;

    // "(all feeds)" stays pinned on top under every sort.
    auto first = rows_.begin();
    if (first != rows_.end() && first->all) ++first;
    std::sort(first, rows_.end(),
              [col, asc](const Row &a, const Row &b) {
                  // Sections come first and ignore the column sort:
                  // a header is a place to find, and reshuffling the
                  // sections on every Unread change would lose it.
                  // "(untagged)" goes last. Ungrouped rows all have
                  // an empty category, so this is a no-op then.
                  if (a.category != b.category) {
                      if (a.category.empty() || b.category.empty())
                          return b.category.empty();
                      int g = ci_compare(a.category, b.category);
                      // Tags are case-sensitive, so "News" and "news"
                      // are distinct sections; keep them apart.
                      if (g == 0) return a.category < b.category;
                      return g < 0;
                  }
                  if (a.header != b.header) return a.header;
                  int c = 0;
                  switch (col) {
                  case 0: c = ci_compare(a.title, b.title); break;
                  case 1:
                      // Numeric compare on epoch; ties fall back to
                      // title so the order is deterministic.
                      if (a.updated != b.updated)
                          c = a.updated < b.updated ? -1 : 1;
                      else
                          c = ci_compare(a.title, b.title);
                      break;
                  case 2: c = ci_compare(a.canonical_url, b.canonical_url);
                          break;
                  case 3:
                      if (a.unread != b.unread)
                          c = a.unread < b.unread ? -1 : 1;
                      else
                          c = ci_compare(a.title, b.title);
                      break;
                  default: c = 0;
                  }
                  return asc ? c < 0 : c > 0;
              });
}

void FeedsPanel::on_sort(wxDataViewEvent &)
{
    Quiet q(quiet_);
    apply_sort();
    model_->Reset((unsigned int)rows_.size());
    // Selection is by index, so after the reorder it is either gone
    // or on some other feed; put it back on the filter's.
    sync_selection();
    db_save_ui_state(app_, "sort.feeds",
                     dataview_serialize_sort(list_).c_str());
}

const FeedsPanel::Row *FeedsPanel::selected_row() const
{
    wxDataViewItem item = list_->GetSelection();
    if (!item.IsOk()) return nullptr;
    unsigned row = model_->GetRow(item);
    if (row >= rows_.size()) return nullptr;
    return &rows_[row];
}

bool FeedsPanel::copy_to_clipboard(const std::string &text)
{
    if (text.empty()) return false;
    if (!wxTheClipboard->Open()) return false;
    wxTheClipboard->SetData(
        new wxTextDataObject(wxString::FromUTF8(text)));
    wxTheClipboard->Close();
    // Confirm in the status bar via the parent frame. Walking the
    // window tree avoids hardcoding a back-pointer to MainFrame.
    if (auto *frame = MainFrame::of(this)) {
        frame->flash_status(wxString::FromUTF8("Copied: " + text));
    }
    return true;
}

void FeedsPanel::on_context_menu(wxDataViewEvent &e)
{
    // Every port delivers this with an invalid item for a click below
    // the last row, which still gets the menu for the grouping toggle.
    wxDataViewItem item = e.GetItem();
    Row r{};
    bool on_row = false;
    if (item.IsOk()) {
        unsigned idx = model_->GetRow(item);
        if (idx >= rows_.size()) return;
        // A copy: a wake during the modal menu may refresh rows_.
        r = rows_[idx];
        on_row = true;
    }
    bool feed = on_row && !r.all && !r.header;

    // No y / Ctrl+C hints here, unlike the entry list's menu: those
    // keys copy the selected feed, and sync_selection() moves the
    // highlight back to the filter's feed when the menu closes, so a
    // hint would name a row the keystroke doesn't act on.
    enum { ID_CopyFeed = wxID_HIGHEST + 1,
           ID_CopyCanonical,
           ID_OpenBrowser,
           ID_MarkAllRead,
           ID_Grouped };
    wxMenu menu;
    if (feed) {
        // Canonical URL copy only shows up when there is one — hiding
        // rather than graying it out keeps the menu short on the
        // common case (most feeds don't redirect).
        if (!r.canonical_url.empty()) {
            menu.Append(ID_CopyFeed, "Copy Feed &URL");
            menu.Append(ID_CopyCanonical, "Copy &Canonical URL");
        } else {
            menu.Append(ID_CopyFeed, "Copy Feed &URL");
        }
        menu.AppendSeparator();
        menu.Append(ID_OpenBrowser, "Open in &Browser");
        menu.AppendSeparator();
        menu.Append(ID_MarkAllRead, "Mark All as &Read");
        menu.AppendSeparator();
    } else if (on_row && r.header && !r.category.empty()) {
        // Not on "(untagged)": no tag selects exactly those entries.
        menu.Append(ID_MarkAllRead, "Mark All as &Read");
        menu.AppendSeparator();
    }
    menu.AppendCheckItem(ID_Grouped, "&Group by Category");
    menu.Check(ID_Grouped, grouped_);

    // The row doesn't auto-select on right-click (macOS especially);
    // select it so the user can see which row the menu acts on.
    if (on_row) {
        Quiet q(quiet_);
        list_->Select(item);
    }

    int choice = list_->GetPopupMenuSelectionFromUser(menu);
    // The right-clicked row usually isn't the filter's feed, and
    // leaving it highlighted would make a later left-click on it a
    // no-op, since the selection wouldn't change.
    sync_selection();
    if (choice == ID_CopyFeed)          copy_to_clipboard(r.url);
    else if (choice == ID_CopyCanonical) copy_to_clipboard(r.canonical_url);
    else if (choice == ID_OpenBrowser) {
        // Prefer the canonical URL if known — the user likely wants
        // to verify *where it redirects to*, not watch the redirect
        // happen again.
        const std::string &target =
            r.canonical_url.empty() ? r.url : r.canonical_url;
        if (!open_in_browser(target)) {
            auto *frame = MainFrame::of(this);
            if (frame)
                frame->flash_status(
                    wxString::FromUTF8("Not a web link: " + target));
        }
    } else if (choice == ID_MarkAllRead) {
        mark_all_read(r);
    } else if (choice == ID_Grouped) {
        toggle_grouped();
    }
}

void FeedsPanel::toggle_grouped()
{
    grouped_ = !grouped_;
    db_save_ui_state(app_, "feeds.grouped", grouped_ ? "1" : "0");
    // refresh() re-syncs the selection since the categories changed.
    refresh();
}

// Entries are stored under the configured URL only (parse_feed gets
// the subscription URL, and a refetch moves an entry only away from a
// URL no longer configured), so a redirect's canonical_url keys
// nothing of this feed's. If another subscription is configured at
// that URL, the entries there are its.
static int64_t unread_for(
    const std::unordered_map<std::string, int64_t> &unread,
    const FeedsPanel::Row &r)
{
    auto it = unread.find(r.url);
    return it != unread.end() ? it->second : 0;
}

// Unread total for "(all feeds)": every unread entry, including those
// of feeds no longer (or never) in the config, such as the welcome
// entry and classic-import feeds. Picking the row lists those too,
// so a sum over the visible rows would undercount.
static int64_t total_unread(
    const std::unordered_map<std::string, int64_t> &unread)
{
    int64_t n = 0;
    for (auto &kv : unread) n += kv.second;
    return n;
}

void FeedsPanel::mark_all_read(Row r)
{
    auto *frame = MainFrame::of(this);
    // Recount rather than trust r.unread: it was copied before the
    // popup menu, and wakes during the menu can store new entries
    // that the gate and the confirmation should both see.
    if (r.header) {
        std::unordered_map<std::string, int64_t> tag_unread;
        db_tag_unread_counts(app_, tag_unread);
        auto it = tag_unread.find(r.category);
        r.unread = it != tag_unread.end() ? it->second : 0;
    } else {
        std::unordered_map<std::string, int64_t> unread;
        db_feed_unread_counts(app_, unread);
        r.unread = unread_for(unread, r);
    }
    if (r.unread <= 0) {
        if (frame) frame->flash_status("No unread entries");
        return;
    }
    // Confirm because there's no undo: read state isn't recorded
    // anywhere else, so a misclick would otherwise lose track of
    // everything still waiting in the feed.
    wxString msg = wxString::Format(
        r.header ? "Mark %lld %s tagged " : "Mark %lld %s in ",
        (long long)r.unread, r.unread == 1 ? "entry" : "entries");
    msg += lossy_utf8(r.title);
    msg += " as read?";
    if (wxMessageBox(msg, "Mark All as Read",
                     wxYES_NO | wxICON_QUESTION, this) != wxYES)
        return;

    int64_t n = r.header ? db_tag_mark_read(app_, r.category)
                         : db_feed_mark_read(app_, r.url);
    if (frame) {
        // Requery even after a failure: other tag edits may have
        // landed since the last one, and it costs nothing to be sure.
        frame->entries_changed();
        if (n < 0)
            frame->flash_status("Mark as read failed; see Log");
        else
            frame->flash_status(wxString::Format(
                "Marked %lld %s as read", (long long)n,
                n == 1 ? "entry" : "entries"));
    }
}

void FeedsPanel::on_key(wxKeyEvent &e)
{
    int code = e.GetKeyCode();
    // User `preset` bindings beat our built-ins — see the
    // on_list_key comment in main_frame.cpp. Ctrl+C (platform
    // copy) still wins because try_preset_key bails on any held
    // modifier; plain `y` loses to a user `preset y something`
    // if they've defined one.
    if (auto *frame = MainFrame::of(this)) {
        if (frame->try_preset_key(e)) return;
    }
    // `y` matches the entry list's "copy link" convention; Cmd/Ctrl+C
    // covers the OS-standard expectation. Both copy the canonical URL
    // when known, otherwise the feed URL — the URL the user most
    // likely wants is always the most-up-to-date one.
    // The typed y, as in the entry list (see keys.hpp). Cmd+Y has
    // copied on macOS too, where only the physical Control key was
    // ruled out; it stays on the key code like any Cmd chord.
    int ch = command_char(e);
    bool is_y = ch == 'y' || ch == 'Y' ||
                (code == 'Y' && e.ControlDown() && !e.RawControlDown() &&
                 !e.AltDown());
    bool is_copy = (code == 'C' || code == 'c') &&
                   (e.RawControlDown() || e.ControlDown()) &&
                   !e.AltDown();
    if (is_y || is_copy) {
        const Row *r = selected_row();
        if (r && !r->all && !r->header) {
            const std::string &target =
                r->canonical_url.empty() ? r->url : r->canonical_url;
            copy_to_clipboard(target);
        }
        return;
    }
    e.Skip();
}

void FeedsPanel::save_columns()
{
    db_save_ui_state(app_, "cols.feeds",
                     dataview_serialize_columns(list_).c_str());
}

void FeedsPanel::append_column(const wxString &title)
{
    const int flags = wxDATAVIEW_COL_RESIZABLE |
                      wxDATAVIEW_COL_REORDERABLE |
                      wxDATAVIEW_COL_SORTABLE;
    if (title == "Title") {
        list_->AppendTextColumn("Title", 0, wxDATAVIEW_CELL_INERT,
                                FromDIP(title_width_dip), wxALIGN_LEFT,
                                flags);
    } else if (title == "Unread") {
        // Model column 3, not 1: sort state persists by model column
        // index, so existing indices must stay put for saved
        // "sort.feeds" values to keep meaning the same column.
        list_->AppendTextColumn("Unread", 3, wxDATAVIEW_CELL_INERT,
                                FromDIP(unread_width_dip), wxALIGN_RIGHT,
                                flags);
    } else if (title == "Updated") {
        list_->AppendTextColumn("Updated", 1, wxDATAVIEW_CELL_INERT,
                                FromDIP(90), wxALIGN_LEFT, flags);
    } else if (title == "Canonical URL") {
        // Power-user column; hidden at construction until the user
        // enables it from the right-click header menu.
        auto *col =
            list_->AppendTextColumn("Canonical URL", 2,
                                    wxDATAVIEW_CELL_INERT,
                                    FromDIP(300), wxALIGN_LEFT, flags);
        col->SetHidden(true);
    }
}

void FeedsPanel::build_columns(const std::vector<std::string> &order)
{
    Quiet q(quiet_);
    dataview_clear_columns(list_);
    columns_rebuilt_ = true;
    for (const auto &t :
         dataview_merge_column_order(order, default_order_)) {
        append_column(wxString::FromUTF8(t));
    }
}

void FeedsPanel::reset_layout()
{
    // Rebuilding in default order gives us fresh columns at
    // construction-time widths + hidden flags, and drops any
    // header-click sort state (dataview_clear_columns sees to the
    // copy macOS keeps outside the columns).
    build_columns(default_order_);
    db_save_ui_state(app_, "cols.feeds", "");
    db_save_ui_state(app_, "sort.feeds", "");
    refresh();
}

// Whether two rows are the same feed, header, or pseudo-row, across
// rebuilds. A feed is its URL alone, so it stays selected even when
// a config reload moves it to another category.
static bool same_row(const FeedsPanel::Row &a, const FeedsPanel::Row &b)
{
    if (a.all || b.all) return a.all == b.all;
    if (a.header != b.header) return false;
    return a.header ? a.category == b.category : a.url == b.url;
}

// Unread count for a header: entries carrying its tag, or for
// "(untagged)", the sum over its feeds, which no tag can select.
static int64_t header_unread(
    const std::unordered_map<std::string, int64_t> &tag_unread,
    const std::vector<FeedsPanel::Row> &rows,
    const FeedsPanel::Row &h)
{
    if (!h.category.empty()) {
        auto it = tag_unread.find(h.category);
        return it != tag_unread.end() ? it->second : 0;
    }
    int64_t n = 0;
    for (auto &r : rows)
        if (!r.all && !r.header && r.category.empty()) n += r.unread;
    return n;
}

bool FeedsPanel::select_like(const Row &like)
{
    Quiet q(quiet_);
    for (size_t i = 0; i < rows_.size(); i++) {
        if (same_row(rows_[i], like)) {
            wxDataViewItem item = model_->GetItem((unsigned int)i);
            list_->Select(item);
            list_->EnsureVisible(item);
            return true;
        }
    }
    return false;
}

void FeedsPanel::refresh_counts()
{
    Quiet q(quiet_);
    std::unordered_map<std::string, int64_t> unread;
    db_feed_unread_counts(app_, unread);
    std::unordered_map<std::string, int64_t> tag_unread;
    if (headers()) db_tag_unread_counts(app_, tag_unread);

    std::vector<unsigned> changed;
    int64_t total = total_unread(unread);
    for (size_t i = 0; i < rows_.size(); i++) {
        if (rows_[i].all || rows_[i].header) continue;
        int64_t n = unread_for(unread, rows_[i]);
        if (n != rows_[i].unread) {
            rows_[i].unread = n;
            changed.push_back((unsigned)i);
        }
    }
    // After the feeds, since "(untagged)" sums its feeds' new counts.
    for (size_t i = 0; i < rows_.size(); i++) {
        if (!rows_[i].header) continue;
        int64_t n = header_unread(tag_unread, rows_, rows_[i]);
        if (n != rows_[i].unread) {
            rows_[i].unread = n;
            changed.push_back((unsigned)i);
        }
    }
    if (!rows_.empty() && rows_[0].all && rows_[0].unread != total) {
        rows_[0].unread = total;
        changed.push_back(0);
    }
    if (changed.empty()) return;

    if (dataview_current_sort(list_).col == 3) {
        std::vector<Row> before = rows_;
        apply_sort();
        bool moved = false;
        for (size_t i = 0; i < rows_.size() && !moved; i++)
            moved = !same_row(rows_[i], before[i]);
        if (moved) {
            // Selection is by index, so read it against the old
            // order (still what the view shows) before Reset.
            bool had_sel = false;
            Row sel{};
            wxDataViewItem item = list_->GetSelection();
            if (item.IsOk()) {
                unsigned row = model_->GetRow(item);
                if (row < before.size()) {
                    had_sel = true;
                    sel = before[row];
                }
            }
            model_->Reset((unsigned int)rows_.size());
            if (had_sel) select_like(sel);
            return;
        }
    }
    for (unsigned i : changed) model_->RowValueChanged(i, 3);
}

void FeedsPanel::refresh()
{
    Quiet q(quiet_);
    // Tracked separately because every pseudo-row's url is empty
    // too, so a default Row alone can't mean "nothing".
    bool had_sel = false;
    Row sel{};
    if (const Row *r = selected_row()) {
        had_sel = true;
        sel = *r;
    }

    // A feed's category is its first tag line's first tag, so the
    // config's own order decides, and each feed sits in one section.
    // Collected even with grouping off: a header pick's `+tag` may
    // still be in the filter after the toggle, and later picks must
    // still be able to remove it.
    std::vector<std::string> old_categories = std::move(categories_);
    bool old_headers = std::any_of(rows_.begin(), rows_.end(),
                                   [](const Row &r) { return r.header; });
    categories_.clear();
    bool untagged = false;
    for (auto &f : app_->feeds) {
        if (f.autotags.empty()) untagged = true;
        else categories_.push_back(f.autotags[0]);
    }
    std::sort(categories_.begin(), categories_.end());
    categories_.erase(std::unique(categories_.begin(), categories_.end()),
                      categories_.end());

    // Snapshot (url, display title) pairs in display order. Display
    // title comes from the DB-backed map (which honors user_title
    // overrides), with a fallback to the raw URL for feeds that
    // haven't been fetched yet. The Updated column shows the date
    // of the feed's newest entry (not the last fetch time) so the
    // user can spot feeds that have gone quiet — a feed polled
    // today but with no new entries in six months reads very
    // differently under the two interpretations.
    std::unordered_map<std::string, double> newest;
    db_feed_newest_entry_dates(app_, newest);
    std::unordered_map<std::string, int64_t> unread;
    db_feed_unread_counts(app_, unread);

    std::vector<Row> old_rows = std::move(rows_);
    rows_.clear();
    rows_.reserve(app_->feeds.size() + categories_.size() + 2);
    bool grouping = headers();
    Row all{};
    all.all = true;
    rows_.push_back(std::move(all));
    for (auto &f : app_->feeds) {
        Row r;
        r.url = f.url;
        auto it = app_->feed_titles.find(f.url);
        r.title = (it != app_->feed_titles.end()) ? it->second : f.url;
        if (!f.canonical_url.empty() && f.canonical_url != f.url)
            r.canonical_url = f.canonical_url;
        // Keyed by the configured URL only; see unread_for.
        auto nit = newest.find(f.url);
        r.updated = (nit != newest.end()) ? nit->second : 0.0;
        r.unread = unread_for(unread, r);
        if (grouping && !f.autotags.empty()) r.category = f.autotags[0];
        rows_.push_back(std::move(r));
    }
    rows_[0].unread = total_unread(unread);

    // When no feed has a tag, there is nothing to group by, and a
    // lone "(untagged)" header would only push every feed down.
    if (grouping) {
        std::unordered_map<std::string, int64_t> tag_unread;
        db_tag_unread_counts(app_, tag_unread);
        for (auto &tag : categories_) {
            Row h{};
            h.header = true;
            h.title = tag;
            h.category = tag;
            rows_.push_back(std::move(h));
        }
        if (untagged) {
            Row h{};
            h.header = true;
            h.title = "(untagged)";
            rows_.push_back(std::move(h));
        }
        for (auto &r : rows_)
            if (r.header) r.unread = header_unread(tag_unread, rows_, r);
    }

    apply_sort();

    // Every fetch result lands here, usually without changing which
    // rows exist or their order. A Reset would scroll to the top on
    // macOS and select_like would then pull the selected row back
    // into view, so the list couldn't be scrolled during a fetch.
    // When the rows line up one for one, repaint only the changed
    // ones and leave selection and scroll alone.
    bool structural = columns_rebuilt_ ||
                      categories_ != old_categories ||
                      grouping != old_headers ||
                      rows_.size() != old_rows.size();
    for (size_t i = 0; !structural && i < rows_.size(); i++)
        structural = !same_row(rows_[i], old_rows[i]) ||
                     rows_[i].category != old_rows[i].category;
    if (!structural) {
        for (size_t i = 0; i < rows_.size(); i++) {
            const Row &a = rows_[i], &b = old_rows[i];
            if (a.title != b.title || a.updated != b.updated ||
                a.unread != b.unread || a.canonical_url != b.canonical_url)
                model_->RowChanged((unsigned int)i);
        }
        return;
    }

    columns_rebuilt_ = false;
    model_->Reset((unsigned int)rows_.size());
    // New categories, or headers appearing or vanishing, change which
    // row the filter's `+tag` terms name, so the old selection can't
    // be trusted to match it.
    if (categories_ != old_categories || grouping != old_headers ||
        !had_sel || !select_like(sel))
        sync_selection();
}

void FeedsPanel::on_activated(wxDataViewEvent &e)
{
    wxDataViewItem item = e.GetItem();
    if (!item.IsOk()) return;
    unsigned row = model_->GetRow(item);
    // The click that started a double-click already filtered via
    // on_selection_changed; a pending coalesced change is superseded.
    select_pending_ = false;
    if (row < rows_.size()) emit_row(rows_[row], true);
}

void FeedsPanel::emit_row(const Row &r, bool activated)
{
    if (!on_activate_) return;
    if (!r.header) {
        on_activate_(r.url, std::string(), activated);
    } else if (!r.category.empty()) {
        on_activate_(std::string(), r.category, activated);
    }
    // "(untagged)" leaves the filter alone: no tag term selects
    // exactly its feeds. Its highlight stays put rather than snapping
    // back to the filter's row, which would trap arrow keys above it.
}

void FeedsPanel::emit_selection(bool activated)
{
    const Row *r = selected_row();
    if (r) emit_row(*r, activated);
}

void FeedsPanel::on_selection_changed(wxDataViewEvent &)
{
    if (quiet_) return;
    // GTK and the generic control (Windows) select the row under a
    // right-click natively, before the context menu event. That's
    // not a request to filter; on_context_menu re-syncs afterwards.
    if (wxGetMouseState().RightIsDown()) return;
    // Each change requeries the entry list. A click should feel
    // instant, so the first change applies immediately; holding an
    // arrow key then auto-repeats faster than requery+repaint, so
    // further changes inside the window collapse into one applied
    // when it closes, against whatever is selected by then.
    if (select_timer_.IsRunning()) {
        select_pending_ = true;
    } else {
        select_pending_ = false;
        emit_selection(false);
    }
    select_timer_.StartOnce(150);
}

void FeedsPanel::sync_selection()
{
    Quiet q(quiet_);
    // Only an exact `==` term highlights a feed: a typed `=` substring
    // may list several feeds, and highlighting one of them would claim
    // the list is that feed's.
    const Filter &f = app_->current_filter;
    const std::vector<std::string> &terms = f.exact_feeds;
    long target = -1;
    if (terms.empty() && f.feeds.empty()) {
        std::vector<const std::string *> cats;
        for (auto &t : f.must_have)
            if (std::binary_search(categories_.begin(), categories_.end(),
                                   t))
                cats.push_back(&t);
        if (cats.empty()) {
            if (!rows_.empty() && rows_[0].all) target = 0;
        } else if (cats.size() == 1 && headers()) {
            for (size_t i = 0; i < rows_.size(); i++) {
                if (rows_[i].header && rows_[i].category == *cats[0]) {
                    target = (long)i;
                    break;
                }
            }
        }
    } else if (terms.size() == 1 && f.feeds.empty()) {
        for (size_t i = 0; i < rows_.size(); i++) {
            if (!rows_[i].all && !rows_[i].header &&
                filter_feed_term_matches(rows_[i].url, terms[0])) {
                target = (long)i;
                break;
            }
        }
    }

    // Leave an already-correct selection alone: re-selecting would
    // EnsureVisible and yank the list back to a row the user may
    // have scrolled away from, on every keystroke in the filter bar.
    wxDataViewItem cur = list_->GetSelection();
    long cur_row = cur.IsOk() ? (long)model_->GetRow(cur) : -1;
    if (cur_row == target) return;
    if (target < 0) {
        list_->UnselectAll();
        return;
    }
    wxDataViewItem item = model_->GetItem((unsigned int)target);
    list_->Select(item);
    list_->EnsureVisible(item);
}
