#include "downloads_panel.hpp"
#include "util.hpp"

#include <wx/button.h>
#include <wx/clipbrd.h>
#include <wx/filename.h>
#include <wx/menu.h>
#include <wx/sizer.h>
#include <wx/variant.h>

#include <algorithm>
#include <cstring>
#include <unordered_set>

// The percentage in a progress string such as "73.4%", or -1. Only a
// trailing '%' makes it one: the bar must never show some other
// number's mantissa as a fraction of 100.
static double progress_percent(const std::string &s)
{
    if (s.empty() || s.back() != '%') return -1;
    try { return std::stod(s); }
    catch (...) { return -1; }
}

// Bytes in a size string such as "114.29MiB", "512B" or yt-dlp's
// estimate "~52.34MiB", so that sorting by Size follows the units.
// Unparseable or empty sizes sort as 0.
static double size_bytes(const std::string &s)
{
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '~')) i++;
    size_t start = i;
    while (i < s.size() && (std::isdigit((unsigned char)s[i]) ||
                            s[i] == '.'))
        i++;
    if (i == start) return 0;
    double n;
    try { n = std::stod(s.substr(start, i - start)); }
    catch (...) { return 0; }
    static const char prefixes[] = "KMGTP";
    if (i < s.size()) {
        const char *p = std::strchr(prefixes, s[i]);
        if (p && *p) {
            double unit = (i + 1 < s.size() && s[i + 1] == 'i') ? 1024 : 1000;
            for (const char *q = prefixes; q <= p; q++) n *= unit;
        }
    }
    return n;
}

// Shared by the Status column and its sort so the two can't drift.
// "failed" is a row the scheduler has given up on: it stays queued
// but won't run again until the user chooses Retry.
static const char *row_status(const DownloadsPanel::Row &r, int max_failures)
{
    if (r.active) return "downloading";
    if (r.paused) return "paused";
    if (r.failures >= max_failures) return "failed";
    return "queued";
}

class DownloadsPanelModel : public wxDataViewVirtualListModel {
public:
    DownloadsPanelModel(DownloadsPanel *owner) : owner_(owner) {}

    unsigned int GetColumnCount() const override { return 5; }

    // Progress column is numeric (0-100) so wxDataViewProgressRenderer
    // can draw a native bar; everything else stays string.
    wxString GetColumnType(unsigned int col) const override
    {
        return col == 0 ? wxString("long") : wxString("string");
    }

    void GetValueByRow(wxVariant &value,
                       unsigned int row,
                       unsigned int col) const override
    {
        if (row >= owner_->snapshot_.size()) { value = wxString(); return; }
        const DownloadsPanel::Row &r = owner_->snapshot_[row];
        switch (col) {
        case 0: {
            // 0-100 long for the progress renderer, parsed from the
            // human progress string we already track ("73.4%") so we
            // don't need a separate progress field.
            double pct = r.active ? progress_percent(r.progress) : -1;
            value = pct < 0 ? 0L : (long)std::min(pct, 100.0);
            return;
        }
        case 1:
            value = wxString(row_status(r, owner_->app_->max_download_failures));
            return;
        case 2: value = wxString::FromUTF8(r.total); return;
        case 3: value = wxString::FromUTF8(r.name);  return;
        case 4:
            value = r.failures > 0 ? wxString::Format("%d", r.failures)
                                   : wxString();
            return;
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
    DownloadsPanel *owner_;
};

DownloadsPanel::DownloadsPanel(wxWindow *parent, Elfeed *app)
    : wxPanel(parent, wxID_ANY)
    , app_(app)
{
    auto *vsz = new wxBoxSizer(wxVERTICAL);

    auto *hsz = new wxBoxSizer(wxHORIZONTAL);
    btn_pause_  = new wxButton(this, wxID_ANY, "Pause/Resume");
    btn_remove_ = new wxButton(this, wxID_ANY, "Remove");
    hsz->Add(btn_pause_,  0, wxALL, FromDIP(4));
    hsz->Add(btn_remove_, 0, wxALL, FromDIP(4));
    vsz->Add(hsz, 0, wxEXPAND);

    list_ = new wxDataViewCtrl(this, wxID_ANY,
                               wxDefaultPosition, wxDefaultSize,
                               wxDV_MULTIPLE | wxDV_ROW_LINES |
                               wxDV_VERT_RULES);
    model_ = new DownloadsPanelModel(this);
    list_->AssociateModel(model_.get());
    dataview_disable_type_ahead(list_);

    default_order_ = {"Progress", "Status", "Size", "Name", "Fails"};
    std::string saved_cols = db_load_ui_state(app_, "cols.downloads");
    build_columns(dataview_parse_column_order(saved_cols));
    dataview_apply_columns(list_, saved_cols);
    dataview_apply_sort(list_, db_load_ui_state(app_, "sort.downloads"));
    list_->Bind(wxEVT_DATAVIEW_COLUMN_HEADER_RIGHT_CLICK,
                [this](wxDataViewEvent &) {
                    dataview_show_column_menu(list_,
                                              [this] { save_columns(); });
                });
    list_->Bind(wxEVT_DATAVIEW_COLUMN_SORTED,
                &DownloadsPanel::on_sort, this);
    list_->Bind(wxEVT_DATAVIEW_ITEM_CONTEXT_MENU,
                &DownloadsPanel::on_context_menu, this);
    vsz->Add(list_, 1, wxEXPAND);

    SetSizer(vsz);

    btn_pause_->Bind(wxEVT_BUTTON,  &DownloadsPanel::on_pause,  this);
    btn_remove_->Bind(wxEVT_BUTTON, &DownloadsPanel::on_remove, this);

    refresh();
}

static int ci_cmp_dl(const std::string &a, const std::string &b)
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

void DownloadsPanel::apply_sort(std::vector<Row> &rows)
{
    DataViewSort s = dataview_current_sort(list_);
    if (s.col < 0) return;  // insertion order — handled elsewhere
    std::stable_sort(
        rows.begin(), rows.end(),
        [col = s.col, asc = s.ascending,
         maxf = app_->max_download_failures](const Row &a, const Row &b) {
            int c = 0;
            switch (col) {
            case 0: {  // Progress (numeric)
                double na = progress_percent(a.progress);
                double nb = progress_percent(b.progress);
                if (na != nb) c = na < nb ? -1 : 1;
                break;
            }
            case 1:    // Status
                c = ci_cmp_dl(row_status(a, maxf), row_status(b, maxf));
                break;
            case 2: {  // Size (in bytes, whatever the unit shown)
                double na = size_bytes(a.total);
                double nb = size_bytes(b.total);
                if (na != nb) c = na < nb ? -1 : 1;
                break;
            }
            case 3:    // Name
                c = ci_cmp_dl(a.name, b.name);
                break;
            case 4:    // Fails
                c = a.failures - b.failures;
                break;
            }
            return asc ? c < 0 : c > 0;
        });
}

void DownloadsPanel::refresh()
{
    // Build new snapshot. Downloads live on the UI thread only.
    std::vector<Row> new_snap;
    new_snap.reserve(app_->downloads.size());
    int active_id = app_->download_active_id;
    for (auto &d : app_->downloads) {
        Row r;
        r.id = d.id;
        r.paused = d.paused;
        r.active = (d.id == active_id);
        r.progress = d.progress;
        r.total = d.total;
        r.name = d.title.empty() ? d.url : d.title;
        r.failures = d.failures;
        new_snap.push_back(std::move(r));
    }

    // This runs on every UI wake, so notify the control only about
    // rows that actually changed: each notification costs a native
    // reload, and Reset() drops the selection (generic, GTK) or
    // scrolls to the top (macOS) under the user's hands.
    DataViewSort sort = dataview_current_sort(list_);
    if (sort.col >= 0) {
        // Sorted rows can reorder as progress ticks change their
        // rank, so the differential path below doesn't apply.
        apply_sort(new_snap);
        bool same_order = new_snap.size() == snapshot_.size();
        for (size_t i = 0; same_order && i < new_snap.size(); i++)
            same_order = new_snap[i].id == snapshot_[i].id;
        if (same_order) {
            for (size_t i = 0; i < new_snap.size(); i++) {
                if (snapshot_[i] == new_snap[i]) continue;
                snapshot_[i] = std::move(new_snap[i]);
                model_->RowChanged((unsigned int)i);
            }
            return;
        }
        // Order really changed: Reset, then put back the selection
        // and the viewport by id.
        std::unordered_set<int> sel_ids;
        wxDataViewItemArray sel;
        list_->GetSelections(sel);
        for (auto &item : sel) {
            unsigned row = model_->GetRow(item);
            if (item.IsOk() && row < snapshot_.size())
                sel_ids.insert(snapshot_[row].id);
        }
        int anchor_id = -1;
        wxDataViewItem top = list_->GetTopItem();
        if (!top.IsOk() && !sel.empty()) top = sel[0];
        if (top.IsOk() && model_->GetRow(top) < snapshot_.size())
            anchor_id = snapshot_[model_->GetRow(top)].id;

        snapshot_ = std::move(new_snap);
        model_->Reset((unsigned int)snapshot_.size());
        for (size_t i = 0; i < snapshot_.size(); i++) {
            if (sel_ids.count(snapshot_[i].id))
                list_->Select(model_->GetItem((unsigned int)i));
            if (snapshot_[i].id == anchor_id)
                list_->EnsureVisible(model_->GetItem((unsigned int)i));
        }
        return;
    }

    // Differential update path (default order):
    // download.cpp doesn't reorder app->downloads (only push_back for
    // new, erase for finished), so old and new snapshots are aligned
    // subsequences.

    // Phase 1: remove rows whose id is gone. Walk backward so prior
    // indices stay valid as we delete.
    std::unordered_set<int> new_ids;
    new_ids.reserve(new_snap.size());
    for (auto &r : new_snap) new_ids.insert(r.id);
    for (size_t i = snapshot_.size(); i-- > 0; ) {
        if (!new_ids.count(snapshot_[i].id)) {
            snapshot_.erase(snapshot_.begin() + i);
            model_->RowDeleted((unsigned int)i);
        }
    }

    // Phase 2: align snapshot_ to new_snap. Where the id matches, just
    // refresh the row data and emit RowChanged (cheap). Where it
    // doesn't, the new row is brand new — insert it.
    for (size_t i = 0; i < new_snap.size(); i++) {
        if (i >= snapshot_.size() || snapshot_[i].id != new_snap[i].id) {
            snapshot_.insert(snapshot_.begin() + i, new_snap[i]);
            model_->RowInserted((unsigned int)i);
        } else if (!(snapshot_[i] == new_snap[i])) {
            snapshot_[i] = new_snap[i];
            model_->RowChanged((unsigned int)i);
        }
    }
}

void DownloadsPanel::on_sort(wxDataViewEvent &)
{
    apply_sort(snapshot_);
    model_->Reset((unsigned int)snapshot_.size());
    db_save_ui_state(app_, "sort.downloads",
                     dataview_serialize_sort(list_).c_str());
}

// Look up a DownloadItem by its id. The snapshot rows store id; the
// authoritative item lives in app->downloads with full URL / paths.
static const DownloadItem *find_item(const Elfeed *app, int id)
{
    for (auto &d : app->downloads)
        if (d.id == id) return &d;
    return nullptr;
}

void DownloadsPanel::on_context_menu(wxDataViewEvent &event)
{
    wxDataViewItem item = event.GetItem();
    if (!item.IsOk()) return;

    if (!list_->IsSelected(item)) {
        list_->UnselectAll();
        list_->Select(item);
    }

    // Look up the underlying DownloadItem for the right-clicked row
    // — we need URL, output_path, and directory which the row
    // snapshot doesn't carry. Copy everything used after the popup:
    // its nested event loop keeps running on_wake, which can erase
    // items from app->downloads and rebuild snapshot_.
    unsigned idx = model_->GetRow(item);
    if (idx >= snapshot_.size()) return;
    const Row &r = snapshot_[idx];
    const DownloadItem *d = find_item(app_, r.id);
    if (!d) return;
    const bool clicked_paused = r.paused;
    const int clicked_failures = r.failures;
    const std::string url = d->url;

    // Like the toolbar buttons, the queue actions apply to the whole
    // selection, which the right-click above kept if it included
    // the clicked row.
    std::vector<int> ids;
    {
        wxDataViewItemArray sel;
        list_->GetSelections(sel);
        for (auto &it : sel) {
            unsigned row = model_->GetRow(it);
            if (it.IsOk() && row < snapshot_.size())
                ids.push_back(snapshot_[row].id);
        }
        if (ids.empty()) ids.push_back(r.id);
    }

    enum {
        ID_PauseToggle = wxID_HIGHEST + 1,
        ID_Retry,
        ID_Remove,
        ID_CopyURL,
        ID_CopyDest,
        ID_Reveal,
    };

    // Choose the destination path we'll act on. HTTP downloads know
    // the exact file (set at enqueue time); subprocess downloads
    // (yt-dlp) only know the directory until completion. Fall back
    // sensibly so the menu items work for both cases.
    std::string dest_path = d->output_path;
    if (dest_path.empty()) dest_path = d->directory;

    wxMenu menu;
    menu.Append(ID_PauseToggle, clicked_paused ? "&Resume" : "&Pause");
    // Retry only when there's something to reset — failure counter
    // > 0 covers both "scheduler gave up" rows and merely-flaky
    // ones where the user wants to try again now without waiting
    // for the next download_tick.
    if (clicked_failures > 0)
        menu.Append(ID_Retry,   "Re&try");
    menu.Append(ID_Remove,      "Re&move");
    menu.AppendSeparator();
    menu.Append(ID_CopyURL,     "Copy &URL");
    if (!dest_path.empty()) {
        menu.Append(ID_CopyDest, "Copy &Destination Path");
#if defined(__WXMAC__)
        menu.Append(ID_Reveal,   "Show in &Finder");
#elif defined(__WXMSW__)
        menu.Append(ID_Reveal,   "Show in &Explorer");
#else
        menu.Append(ID_Reveal,   "Open Containing &Folder");
#endif
    }

    int choice = list_->GetPopupMenuSelectionFromUser(menu);
    switch (choice) {
    case ID_PauseToggle:
        // download_pause toggles; drive every row to the state the
        // menu label promised instead of inverting a mixed selection.
        for (int id : ids) {
            const DownloadItem *it = find_item(app_, id);
            if (it && it->paused == clicked_paused)
                download_pause(app_, id);
        }
        download_tick(app_);  // a resumed item starts without waiting
        refresh();
        break;
    case ID_Retry:
        for (int id : ids) {
            const DownloadItem *it = find_item(app_, id);
            if (it && it->failures > 0) download_retry(app_, id);
        }
        download_tick(app_);  // immediate try; no waiting
        refresh();
        break;
    case ID_Remove:
        for (int id : ids) download_remove(app_, id);
        refresh();
        break;
    case ID_CopyURL:
        if (wxTheClipboard->Open()) {
            wxTheClipboard->SetData(
                new wxTextDataObject(wxString::FromUTF8(url)));
            wxTheClipboard->Close();
        }
        break;
    case ID_CopyDest:
        if (wxTheClipboard->Open()) {
            wxTheClipboard->SetData(
                new wxTextDataObject(wxString::FromUTF8(dest_path)));
            wxTheClipboard->Close();
        }
        break;
    case ID_Reveal: {
        // An HTTP download still in progress lives under its .part
        // name until it completes.
        std::string p = dest_path;
        if (!wxFileName::FileExists(wxString::FromUTF8(p)) &&
            wxFileName::FileExists(wxString::FromUTF8(p + ".part")))
            p += ".part";
        reveal_in_file_manager(p);
        break;
    }
    }
}

void DownloadsPanel::on_pause(wxCommandEvent &)
{
    wxDataViewItemArray sel;
    list_->GetSelections(sel);
    for (auto &item : sel) {
        if (!item.IsOk()) continue;
        unsigned row = model_->GetRow(item);
        if (row < snapshot_.size())
            download_pause(app_, snapshot_[row].id);
    }
    // Nothing else ticks the queue while it is idle, so a resumed
    // item would sit at "queued" until some unrelated wake.
    download_tick(app_);
    refresh();
}

void DownloadsPanel::on_remove(wxCommandEvent &)
{
    // Collect ids first; download_remove mutates the queue.
    wxDataViewItemArray sel;
    list_->GetSelections(sel);
    std::vector<int> ids;
    for (auto &item : sel) {
        if (!item.IsOk()) continue;
        unsigned row = model_->GetRow(item);
        if (row < snapshot_.size()) ids.push_back(snapshot_[row].id);
    }
    for (int id : ids) download_remove(app_, id);
    refresh();
}

void DownloadsPanel::save_columns()
{
    db_save_ui_state(app_, "cols.downloads",
                     dataview_serialize_columns(list_).c_str());
}

void DownloadsPanel::append_column(const wxString &title)
{
    const int flags = wxDATAVIEW_COL_RESIZABLE |
                      wxDATAVIEW_COL_REORDERABLE |
                      wxDATAVIEW_COL_SORTABLE;
    if (title == "Progress") {
        // Native progress bar via wxDataViewProgressRenderer.
        // Reads a long 0-100 from model column 0; the model returns
        // 0 for paused/queued rows so the bar stays empty until
        // the download is actually running. The Status column
        // (next over) carries the words for those states.
        list_->AppendColumn(new wxDataViewColumn(
            "Progress",
            new wxDataViewProgressRenderer("", "long",
                                           wxDATAVIEW_CELL_INERT,
                                           wxALIGN_LEFT),
            0, FromDIP(120), wxALIGN_LEFT, flags));
    } else if (title == "Status") {
        list_->AppendTextColumn("Status", 1, wxDATAVIEW_CELL_INERT,
                                FromDIP(90),  wxALIGN_LEFT, flags);
    } else if (title == "Size") {
        list_->AppendTextColumn("Size",   2, wxDATAVIEW_CELL_INERT,
                                FromDIP(80),  wxALIGN_LEFT, flags);
    } else if (title == "Name") {
        list_->AppendTextColumn("Name",   3, wxDATAVIEW_CELL_INERT,
                                FromDIP(360), wxALIGN_LEFT, flags);
    } else if (title == "Fails") {
        list_->AppendTextColumn("Fails",  4, wxDATAVIEW_CELL_INERT,
                                FromDIP(50),  wxALIGN_LEFT, flags);
    }
}

void DownloadsPanel::build_columns(const std::vector<std::string> &order)
{
    dataview_clear_columns(list_);
    for (const auto &t :
         dataview_merge_column_order(order, default_order_)) {
        append_column(wxString::FromUTF8(t));
    }
}

void DownloadsPanel::reset_layout()
{
    build_columns(default_order_);
    db_save_ui_state(app_, "cols.downloads", "");
    db_save_ui_state(app_, "sort.downloads", "");
    // Force a full rebuild — the differential update path assumes
    // aligned snapshots, which doesn't hold after clearing state.
    snapshot_.clear();
    model_->Reset(0);
    refresh();
}
