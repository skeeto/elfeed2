#include "log_panel.hpp"
#include "util.hpp"

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/clipbrd.h>
#include <wx/filedlg.h>
#include <wx/file.h>
#include <wx/menu.h>
#include <wx/sizer.h>
#include <wx/variant.h>

#include <algorithm>
#include <string_view>
#include <unordered_set>

#ifdef __WXMAC__
#include <objc/message.h>
#include <objc/runtime.h>
#endif

static const char *kind_name(LogKind k)
{
    switch (k) {
    case LOG_INFO:    return "info";
    case LOG_REQUEST: return "req";
    case LOG_SUCCESS: return "ok";
    case LOG_ERROR:   return "err";
    }
    return "?";
}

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

class LogListModel : public wxDataViewVirtualListModel {
public:
    LogListModel(LogPanel *owner) : owner_(owner) {}

    unsigned int GetColumnCount() const override { return 4; }
    wxString GetColumnType(unsigned int) const override { return "string"; }

    void GetValueByRow(wxVariant &value,
                       unsigned int row,
                       unsigned int col) const override
    {
        if (row >= owner_->snapshot_.size()) { value = wxString(); return; }
        const LogPanel::Row &r = owner_->snapshot_[row];
        const LogEntry &e = r.e;
        switch (col) {
        case 0:
            value = wxString::FromUTF8(format_datetime(e.time));
            return;
        case 1:
            value = wxString::FromUTF8(kind_name(e.kind));
            return;
        case 2:
        case 3: {
            std::string_view m = e.message;
            if (r.split == std::string::npos) {
                value = (col == 2) ? lossy_utf8(m) : wxString();
                return;
            }
            if (col == 2)
                value = lossy_utf8(m.substr(0, r.split));
            else
                value = lossy_utf8(m.substr(r.split + 2));
            return;
        }
        }
        value = wxString();
    }

    bool SetValueByRow(const wxVariant &, unsigned int, unsigned int) override
    {
        return false;
    }

    // See EntryListModel::Compare — we sort owner_->snapshot_
    // ourselves, so the backend's native sort must be a no-op.
    int Compare(const wxDataViewItem &, const wxDataViewItem &,
                unsigned int, bool) const override
    {
        return 0;
    }

private:
    LogPanel *owner_;
};

LogPanel::LogPanel(wxWindow *parent, Elfeed *app)
    : wxPanel(parent, wxID_ANY)
    , app_(app)
{
    auto *vsz = new wxBoxSizer(wxVERTICAL);

    // Toolbar-like row of filter checkboxes and Clear button
    auto *hsz = new wxBoxSizer(wxHORIZONTAL);
    cb_info_       = new wxCheckBox(this, wxID_ANY, "Info");
    cb_req_        = new wxCheckBox(this, wxID_ANY, "Requests");
    cb_ok_         = new wxCheckBox(this, wxID_ANY, "Success");
    cb_err_        = new wxCheckBox(this, wxID_ANY, "Errors");
    cb_autoscroll_ = new wxCheckBox(this, wxID_ANY, "Auto-scroll");
    cb_info_->SetValue(app_->log_show_info);
    cb_req_->SetValue(app_->log_show_requests);
    cb_ok_->SetValue(app_->log_show_success);
    cb_err_->SetValue(app_->log_show_errors);
    cb_autoscroll_->SetValue(app_->log_auto_scroll);
    hsz->Add(cb_info_,       0, wxALL, FromDIP(4));
    hsz->Add(cb_req_,        0, wxALL, FromDIP(4));
    hsz->Add(cb_ok_,         0, wxALL, FromDIP(4));
    hsz->Add(cb_err_,        0, wxALL, FromDIP(4));
    hsz->Add(cb_autoscroll_, 0, wxALL, FromDIP(4));
    hsz->AddStretchSpacer();
    auto *btn_clear = new wxButton(this, wxID_CLEAR, "Clear");
    hsz->Add(btn_clear, 0, wxALL, FromDIP(4));
    vsz->Add(hsz, 0, wxEXPAND);

    list_ = new wxDataViewCtrl(this, wxID_ANY,
                               wxDefaultPosition, wxDefaultSize,
                               wxDV_MULTIPLE | wxDV_ROW_LINES |
                               wxDV_VERT_RULES);
    model_ = new LogListModel(this);
    list_->AssociateModel(model_.get());

    default_order_ = {"Time", "Type", "URL", "Result"};
    std::string saved_cols = db_load_ui_state(app_, "cols.log");
    build_columns(dataview_parse_column_order(saved_cols));
    dataview_apply_columns(list_, saved_cols);
    dataview_apply_sort(list_, db_load_ui_state(app_, "sort.log"));
    list_->Bind(wxEVT_DATAVIEW_COLUMN_HEADER_RIGHT_CLICK,
                [this](wxDataViewEvent &) {
                    dataview_show_column_menu(list_,
                                              [this] { save_columns(); });
                });
    list_->Bind(wxEVT_DATAVIEW_COLUMN_SORTED,
                &LogPanel::on_sort, this);
    list_->Bind(wxEVT_DATAVIEW_ITEM_CONTEXT_MENU,
                &LogPanel::on_context_menu, this);
    vsz->Add(list_, 1, wxEXPAND);

    SetSizer(vsz);

    cb_info_->Bind(wxEVT_CHECKBOX, &LogPanel::on_filter_changed, this);
    cb_req_->Bind(wxEVT_CHECKBOX, &LogPanel::on_filter_changed, this);
    cb_ok_->Bind(wxEVT_CHECKBOX, &LogPanel::on_filter_changed, this);
    cb_err_->Bind(wxEVT_CHECKBOX, &LogPanel::on_filter_changed, this);
    cb_autoscroll_->Bind(wxEVT_CHECKBOX, &LogPanel::on_filter_changed, this);
    btn_clear->Bind(wxEVT_BUTTON, &LogPanel::on_clear, this);

    // The first refresh snapshots, and maybe sorts, the whole
    // retention window, which would delay the first window even with
    // the pane hidden (its default). Wait until MainFrame's AUI
    // Update has hidden or shown this window; a hidden pane gets its
    // first refresh from toggle_pane instead, and last_filter_mask_
    // still forces the full rebuild then.
    CallAfter([this] { if (IsShown()) refresh(); });
}

static int ci_compare_sv(std::string_view a, std::string_view b)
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

// URL and Result share the message string, split on the first ": "
// (the same split the model displays). A message without one is all
// URL and has an empty Result.
static std::string_view row_field(const std::string &m, size_t split,
                                  int col)
{
    std::string_view v = m;
    if (split == std::string::npos) return col == 2 ? v : v.substr(0, 0);
    return col == 2 ? v.substr(0, split) : v.substr(split + 2);
}

bool LogPanel::row_less(const Row &a, const Row &b, int col, bool asc)
{
    int c = 0;
    switch (col) {
    case 0:
        if (a.e.time != b.e.time) c = a.e.time < b.e.time ? -1 : 1;
        break;
    case 1:
        // LogKind enum order already reflects severity roughly;
        // numeric compare is cheap.
        c = (int)a.e.kind - (int)b.e.kind;
        break;
    case 2:
    case 3:
        c = ci_compare_sv(row_field(a.e.message, a.split, col),
                          row_field(b.e.message, b.split, col));
        break;
    }
    // Times are whole seconds and many lines share a key, so fall
    // back to insertion order (reversed with the column). That makes
    // the result independent of whatever order snapshot_ was in
    // before, and keeps a feed's req/ok/parsed lines in sequence.
    if (c == 0 && a.seq != b.seq) c = a.seq < b.seq ? -1 : 1;
    return asc ? c < 0 : c > 0;
}

bool LogPanel::keep(LogKind k) const
{
    switch (k) {
    case LOG_INFO:    return app_->log_show_info;
    case LOG_REQUEST: return app_->log_show_requests;
    case LOG_SUCCESS: return app_->log_show_success;
    case LOG_ERROR:   return app_->log_show_errors;
    }
    return false;
}

LogPanel::Row LogPanel::make_row(const LogEntry &e, size_t seq) const
{
    return Row{e, seq, e.message.find(": ")};
}

void LogPanel::apply_sort()
{
    DataViewSort s = dataview_current_sort(list_);
    // Without a sort key the order is insertion order, which is what
    // a rebuild produces; re-establish it only when a previous sort
    // left something else (Reset Layout, or clearing the sort).
    // Auto-scroll below relies on the last row being the newest.
    auto less = [col = s.col, asc = s.ascending](const Row &a, const Row &b) {
        return row_less(a, b, col, asc);
    };
    if (std::is_sorted(snapshot_.begin(), snapshot_.end(), less)) return;
    std::sort(snapshot_.begin(), snapshot_.end(), less);
}

void LogPanel::refresh()
{
    // Called from on_wake for every UI wake event — many per second
    // during a fetch storm, almost all unrelated to the log. Skip
    // when neither the log size nor the kind-filter mask has changed.
    // Growth appends (or, under a sort, inserts) just the new lines:
    // a full rebuild re-sorts the whole retention window and Reset()s
    // the model, which scrolls to the top and drops the selection.
    int filter_mask =
        (app_->log_show_info     ? 1 : 0) |
        (app_->log_show_requests ? 2 : 0) |
        (app_->log_show_success  ? 4 : 0) |
        (app_->log_show_errors   ? 8 : 0);
    DataViewSort s = dataview_current_sort(list_);

    size_t current_size;
    bool full = false;
    std::vector<Row> added;
    {
        std::lock_guard lock(app_->log_mutex);
        current_size = app_->log.size();
        // A shrink means Clear Log; a mask change refilters history.
        full = filter_mask != last_filter_mask_ ||
               current_size < last_log_size_;
        if (full) {
            snapshot_.clear();
            snapshot_.reserve(current_size);
            for (size_t i = 0; i < current_size; i++) {
                const LogEntry &e = app_->log[i];
                if (keep(e.kind)) snapshot_.push_back(make_row(e, i));
            }
        } else {
            for (size_t i = last_log_size_; i < current_size; i++) {
                const LogEntry &e = app_->log[i];
                if (keep(e.kind)) added.push_back(make_row(e, i));
            }
        }
    }
    last_log_size_    = current_size;
    last_filter_mask_ = filter_mask;

    // Auto-scroll only makes sense when the newest message is last —
    // i.e. chronological (no sort, or Time ascending). For other
    // orderings we'd fight the user; leave scroll where it is.
    //
    // And only trigger it when there's a reason: fresh data just
    // arrived OR the user just flipped auto-scroll ON (so the panel
    // should catch up to the bottom). Otherwise this call would
    // fight the user's manual scroll.
    bool changed            = full || !added.empty();
    bool autoscroll_on      = app_->log_auto_scroll;
    bool autoscroll_enabled = autoscroll_on && !last_autoscroll_;
    last_autoscroll_ = autoscroll_on;
    bool chronological = (s.col < 0) || (s.col == 0 && s.ascending);
    bool should_scroll =
        autoscroll_on && chronological &&
        (changed || autoscroll_enabled);

    auto less = [col = s.col, asc = s.ascending]
                (const Row &a, const Row &b) {
        return row_less(a, b, col, asc);
    };
    // New lines arrive in log order, which is already sorted for the
    // default view; under a column sort they may land anywhere.
    std::sort(added.begin(), added.end(), less);
    bool tail = added.empty() || snapshot_.empty() ||
                !less(added.front(), snapshot_.back());

#ifdef __WXMAC__
    // A row notification here is a full reloadData, as costly as a
    // Reset, and RowInserted leaves wx's index model unordered so every
    // later row lookup is a linear search. So one notification per
    // wake: a lone line at the bottom is appended, which doesn't move
    // the view; anything more is one Reset, which scrolls to row 0, so
    // the top row and selection are put back by identity around it.
    if (!full && !added.empty() && !(tail && added.size() == 1)) {
        const size_t none = (size_t)-1;
        size_t top_seq = none, cur_seq = none;
        std::unordered_set<size_t> sel_seq;
        auto seq_of = [&](const wxDataViewItem &it) {
            if (!it.IsOk()) return none;
            unsigned r = model_->GetRow(it);
            return r < snapshot_.size() ? snapshot_[r].seq : none;
        };
        top_seq = seq_of(list_->GetTopItem());
        cur_seq = seq_of(list_->GetCurrentItem());
        wxDataViewItemArray sel;
        list_->GetSelections(sel);
        for (auto &it : sel) {
            size_t q = seq_of(it);
            if (q != none) sel_seq.insert(q);
        }

        size_t mid = snapshot_.size();
        for (auto &r : added) snapshot_.push_back(std::move(r));
        if (!tail)
            std::inplace_merge(snapshot_.begin(),
                               snapshot_.begin() + (ptrdiff_t)mid,
                               snapshot_.end(), less);
        added.clear();
        model_->Reset((unsigned int)snapshot_.size());

        long top = -1, cur = -1;
        wxDataViewItemArray items;
        for (size_t i = 0; i < snapshot_.size(); i++) {
            size_t q = snapshot_[i].seq;
            if (q == top_seq) top = (long)i;
            if (q == cur_seq) cur = (long)i;
            if (sel_seq.count(q)) items.push_back(model_->GetItem((unsigned)i));
        }
        if (!items.empty()) list_->SetSelections(items);
        if (cur >= 0) list_->SetCurrentItem(model_->GetItem((unsigned)cur));
        if (top > 0 && !should_scroll) {
            // EnsureVisible scrolls just far enough, so asking for the
            // old bottom row from row 0 puts the old top row back on top.
            int page = list_->GetCountPerPage();
            size_t bottom = (size_t)top + (size_t)(page > 1 ? page - 1 : 0);
            if (bottom >= snapshot_.size()) bottom = snapshot_.size() - 1;
            list_->EnsureVisible(model_->GetItem((unsigned)bottom));
        }
    }
#else
    // A batch that piled up while the UI thread was busy is cheaper
    // as one Reset than as hundreds of notifications, at the price of
    // the scroll position and selection.
    const size_t max_incremental = 32;
    if (!full && added.size() > max_incremental) {
        size_t mid = snapshot_.size();
        for (auto &r : added) snapshot_.push_back(std::move(r));
        if (!tail)
            std::inplace_merge(snapshot_.begin(),
                               snapshot_.begin() + (ptrdiff_t)mid,
                               snapshot_.end(), less);
        added.clear();
        model_->Reset((unsigned int)snapshot_.size());
    }
#endif
    if (full) {
        apply_sort();
        model_->Reset((unsigned int)snapshot_.size());
    } else if (tail) {
        for (auto &r : added) {
            snapshot_.push_back(std::move(r));
            model_->RowAppended();
        }
    } else {
        for (auto &r : added) {
            auto pos = std::upper_bound(snapshot_.begin(), snapshot_.end(),
                                        r, less);
            size_t at = (size_t)(pos - snapshot_.begin());
            snapshot_.insert(pos, std::move(r));
            model_->RowInserted((unsigned int)at);
        }
    }

    if (should_scroll && !snapshot_.empty()) {
        wxDataViewItem last = model_->GetItem(
            (unsigned int)snapshot_.size() - 1);
        list_->EnsureVisible(last);
    }
}

void LogPanel::on_sort(wxDataViewEvent &)
{
    apply_sort();
    model_->Reset((unsigned int)snapshot_.size());
    db_save_ui_state(app_, "sort.log",
                     dataview_serialize_sort(list_).c_str());
}

void LogPanel::on_context_menu(wxDataViewEvent &event)
{
    wxDataViewItem item = event.GetItem();
    if (!item.IsOk()) return;
    if (!list_->IsSelected(item)) {
        list_->UnselectAll();
        list_->Select(item);
    }

    // Build the Copy text now: wakes run during the modal popup, and
    // a refresh() there can Reset the model, dropping the selection
    // (or, on macOS, leaving it on whatever line now has that index).
    // Each line is "<datetime> [<kind>] <message>" — same shape as
    // the panel itself, so what you copy reads like what you see.
    // Rows go in display order; GetSelections order is unspecified.
    std::string copy_text;
    {
        wxDataViewItemArray sel;
        list_->GetSelections(sel);
        std::vector<unsigned> rows;
        rows.reserve(sel.size());
        for (auto &it : sel) {
            unsigned r = model_->GetRow(it);
            if (r < snapshot_.size()) rows.push_back(r);
        }
        std::sort(rows.begin(), rows.end());
        for (unsigned r : rows) {
            const LogEntry &e = snapshot_[r].e;
            if (!copy_text.empty()) copy_text += '\n';
            copy_text += format_datetime(e.time);
            copy_text += " [";
            copy_text += kind_name(e.kind);
            copy_text += "] ";
            copy_text += e.message;
        }
    }

    // Whether to enable Copy depends on having a selection — empty
    // selection (right-click on empty area) shouldn't be reachable
    // here since item.IsOk() above would have returned false.
    enum { ID_Copy = wxID_HIGHEST + 1, ID_Export, ID_Clear };
    wxMenu menu;
    menu.Append(ID_Copy,   "&Copy");
    // wxT so the ellipsis goes through the compiler as a wide-char
    // literal rather than through wxConvLibc at runtime — which
    // truncates at the first non-ASCII byte on a POSIX/C locale
    // and produces a blank menu item.
    menu.Append(ID_Export, wxT("&Export to File…"));
    menu.AppendSeparator();
    menu.Append(ID_Clear,  "Clear &Log");

    int choice = list_->GetPopupMenuSelectionFromUser(menu);
    if (choice == ID_Export) {
        // Save the FULL in-memory log (which includes whatever we
        // loaded from DB on startup plus this session's entries),
        // ignoring panel filter checkboxes — bug reports want the
        // unfiltered context. Header lines name the program and
        // export time so the recipient can tell what they're
        // looking at.
        wxFileDialog dlg(this, "Export Log", wxString(),
                         "elfeed2-log.txt",
                         "Text files (*.txt)|*.txt|All files|*",
                         wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
        if (dlg.ShowModal() != wxID_OK) return;
        std::vector<LogEntry> all;
        {
            std::lock_guard lock(app_->log_mutex);
            all = app_->log;
        }
        std::string out;
        out += "Elfeed2 " ELFEED_VERSION "\n";
        out += "Exported " + format_datetime((double)::time(nullptr));
        out += "\n";
        out += "----------------------------------------\n";
        for (auto &e : all) {
            const char *kind = "?";
            switch (e.kind) {
            case LOG_INFO:    kind = "info"; break;
            case LOG_REQUEST: kind = "req";  break;
            case LOG_SUCCESS: kind = "ok";   break;
            case LOG_ERROR:   kind = "err";  break;
            }
            out += format_datetime(e.time);
            out += " [";
            out += kind;
            out += "] ";
            out += e.message;
            out += "\n";
        }
        wxFile f(dlg.GetPath(), wxFile::write);
        // Raw bytes on the wire — `out` is already UTF-8; routing
        // it through wxString (FromUTF8 → Write(wxString, wxConvUTF8))
        // adds a round-trip whose failure mode on a non-UTF-8
        // locale is a blank file.
        if (f.IsOpened()) f.Write(out.data(), out.size());
        return;
    }
    if (choice == ID_Copy) {
        if (!copy_text.empty() && wxTheClipboard->Open()) {
            wxTheClipboard->SetData(
                new wxTextDataObject(lossy_utf8(copy_text)));
            wxTheClipboard->Close();
        }
    } else if (choice == ID_Clear) {
        wxCommandEvent dummy;
        on_clear(dummy);
    }
}

void LogPanel::on_filter_changed(wxCommandEvent &)
{
    app_->log_show_info     = cb_info_->GetValue();
    app_->log_show_requests = cb_req_->GetValue();
    app_->log_show_success  = cb_ok_->GetValue();
    app_->log_show_errors   = cb_err_->GetValue();
    app_->log_auto_scroll   = cb_autoscroll_->GetValue();
    // Persist so the next launch starts with the same kinds
    // visible / hidden as the user last had.
    auto save = [&](const char *k, bool v) {
        db_save_ui_state(app_, k, v ? "1" : "0");
    };
    save("log.show_info",     app_->log_show_info);
    save("log.show_requests", app_->log_show_requests);
    save("log.show_success",  app_->log_show_success);
    save("log.show_errors",   app_->log_show_errors);
    save("log.auto_scroll",   app_->log_auto_scroll);
    refresh();
}

void LogPanel::on_clear(wxCommandEvent &)
{
    {
        std::lock_guard lock(app_->log_mutex);
        app_->log.clear();
        // Reset the persisted-up-to mark — we just dropped every
        // entry from memory and the DB. The next log_drain_to_db
        // starts fresh from index 0.
        app_->log_db_committed = 0;
        // Force a rebuild: a download thread may log during
        // db_log_clear, and refresh() would read the regrown log as
        // growth past the cleared rows.
        last_filter_mask_ = -1;
    }
    db_log_clear(app_);
    refresh();
}

void LogPanel::save_columns()
{
    db_save_ui_state(app_, "cols.log",
                     dataview_serialize_columns(list_).c_str());
}

void LogPanel::append_column(const wxString &title)
{
    const int flags = wxDATAVIEW_COL_RESIZABLE |
                      wxDATAVIEW_COL_REORDERABLE |
                      wxDATAVIEW_COL_SORTABLE;
    if (title == "Time") {
        list_->AppendTextColumn("Time",   0, wxDATAVIEW_CELL_INERT,
                                FromDIP(140), wxALIGN_LEFT, flags);
    } else if (title == "Type") {
        list_->AppendTextColumn("Type",   1, wxDATAVIEW_CELL_INERT,
                                FromDIP(50),  wxALIGN_LEFT, flags);
    } else if (title == "URL") {
        list_->AppendTextColumn("URL",    2, wxDATAVIEW_CELL_INERT,
                                FromDIP(250), wxALIGN_LEFT, flags);
    } else if (title == "Result") {
        list_->AppendTextColumn("Result", 3, wxDATAVIEW_CELL_INERT,
                                FromDIP(400), wxALIGN_LEFT, flags);
    }
}

void LogPanel::build_columns(const std::vector<std::string> &order)
{
    dataview_clear_columns(list_);
    for (const auto &t :
         dataview_merge_column_order(order, default_order_)) {
        append_column(wxString::FromUTF8(t));
    }
}

void LogPanel::reset_layout()
{
    build_columns(default_order_);
    db_save_ui_state(app_, "cols.log", "");
    db_save_ui_state(app_, "sort.log", "");
    // The rebuild cleared the sort key but snapshot_ still holds the
    // old sorted order, and refresh() only touches it on growth.
    apply_sort();
    model_->Reset((unsigned int)snapshot_.size());
    refresh();
}
