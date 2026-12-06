#ifndef ELFEED_LOG_PANEL_HPP
#define ELFEED_LOG_PANEL_HPP

#include <wx/dataview.h>
#include <wx/panel.h>
#include "elfeed.hpp"

#include <string_view>

class wxCheckBox;
class LogListModel;

// UTF-8 to wxString that substitutes U+FFFD for invalid bytes, where
// wxString::FromUTF8 would return an empty string. For text that
// comes from feeds or subprocesses unvalidated; the entry list and
// Feeds panel use it for titles too.
wxString lossy_utf8(std::string_view s);

// wxDataViewCtrl::ClearColumns, minus a stale sort. On macOS the wx
// data source keeps its sort descriptors, holding raw pointers to the
// deleted columns, across ClearColumns, and every later Reset sorts
// through them.
void dataview_clear_columns(wxDataViewCtrl *ctrl);

// Fetch/download log as a wxAUI-dockable panel. Four columns: Time,
// Type, URL, Result. Filter checkboxes at top hide message kinds.
// Backed by wxDataViewCtrl so the column-visibility menu and reorder
// drag come for free.
class LogPanel : public wxPanel {
public:
    LogPanel(wxWindow *parent, Elfeed *app);

    // Snapshot filtered log entries and re-size the list. UI-thread
    // only; takes app->log_mutex internally.
    void refresh();

    // Persist current column widths/visibility into the DB.
    void save_columns();

    // Restore construction-time columns + clear sort, then refresh.
    void reset_layout();

private:
    void on_filter_changed(wxCommandEvent &);
    void on_clear(wxCommandEvent &);
    void on_sort(wxDataViewEvent &);
    void on_context_menu(wxDataViewEvent &);

    // Sort snapshot_ in place per the current column header state.
    // Default (no sort key) is insertion order, i.e. chronological.
    void apply_sort();

    // One snapshot row: a copy of the log line plus what sorting and
    // display need without re-deriving it per comparison.
    struct Row {
        LogEntry e;
        size_t seq;    // index in app->log: insertion order, the tiebreak
        size_t split;  // offset of the first ": " in e.message, or npos
    };
    // Strict total order for column `col` (-1: insertion order).
    static bool row_less(const Row &a, const Row &b, int col, bool asc);
    bool keep(LogKind k) const;
    Row make_row(const LogEntry &e, size_t seq) const;

    Elfeed *app_;
    wxCheckBox *cb_info_ = nullptr;
    wxCheckBox *cb_req_ = nullptr;
    wxCheckBox *cb_ok_ = nullptr;
    wxCheckBox *cb_err_ = nullptr;
    wxCheckBox *cb_autoscroll_ = nullptr;
    wxDataViewCtrl *list_ = nullptr;
    wxObjectDataPtr<LogListModel> model_;

    void append_column(const wxString &title);
    void build_columns(const std::vector<std::string> &order);

    friend class LogListModel;
    std::vector<Row> snapshot_;
    std::vector<std::string> default_order_;

    // Change-tracking for refresh() so it short-circuits on the
    // common "on_wake polled me but nothing actually happened" path,
    // and so growth only appends or inserts the new lines. A full
    // model->Reset() yanks the user's manual scroll back to the top
    // (and drops the selection off macOS), which made the log
    // un-scrollable during active fetches. last_log_size_ counts
    // the app->log entries already consumed into snapshot_.
    size_t last_log_size_     = 0;
    int    last_filter_mask_  = -1;  // sentinel: never refreshed
    bool   last_autoscroll_   = false;
};

#endif
