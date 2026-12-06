#ifndef ELFEED_FEEDS_PANEL_HPP
#define ELFEED_FEEDS_PANEL_HPP

#include <wx/dataview.h>
#include <wx/panel.h>
#include <wx/timer.h>
#include <functional>
#include "elfeed.hpp"

class FeedsPanelModel;

// wxAUI-dockable panel listing all configured feeds under a pinned
// "(all feeds)" row. Selecting a feed swaps the filter's `=` term
// for that feed; selecting "(all feeds)" removes it.
class FeedsPanel : public wxPanel {
public:
    // `on_activate` is invoked with the feed's URL (empty for the
    // "(all feeds)" row) when the user selects a row, with
    // `activated` true for a double-click / Enter. MainFrame uses it
    // to rewrite the filter bar text.
    FeedsPanel(wxWindow *parent, Elfeed *app,
               std::function<void(const std::string &, bool activated)>
                   on_activate);

    // Re-snapshot from app->feeds and repopulate. UI-thread only.
    // Keeps the selected feed selected across the rebuild.
    void refresh();

    // Highlight the row matching app->current_filter's `=` terms:
    // "(all feeds)" for none, the feed whose URL minus scheme equals
    // a lone term, otherwise nothing. Never calls on_activate. Call
    // after every filter change so the highlight can't go stale.
    void sync_selection();

    // Re-query only the Unread column into the existing rows. Cheap
    // enough for every r/u keypress: rows whose count changed are
    // repainted in place, and the full Reset (which drops selection
    // and can scroll to the top) happens only when sorted by Unread
    // and the order actually moved.
    void refresh_counts();

    // Persist current column widths/visibility into the DB.
    void save_columns();

    // Reset column widths, visibility, and sort to construction
    // defaults, and clear the persisted state so nothing comes back
    // on next launch. Refreshes the view in-place.
    void reset_layout();

    // Snapshot of the rows currently displayed, in display order.
    // Read by the model; lookup target for the activate event.
    struct Row {
        std::string url;
        std::string title;
        // Populated only when the feed's fetched URL resolved through
        // a redirect to a different URL. Empty means "no redirect".
        std::string canonical_url;
        double updated;
        // Unread entries under url plus canonical_url.
        int64_t unread;
        // The "(all feeds)" pseudo-row, always rows_[0]. Its url is
        // empty and unread is the sum over the real rows.
        bool all = false;
    };

private:
    void on_activated(wxDataViewEvent &);
    void on_selection_changed(wxDataViewEvent &);
    // Hand the current selection to on_activate_, if any.
    void emit_selection(bool activated);
    void on_context_menu(wxDataViewEvent &);
    void on_key(wxKeyEvent &);
    void on_sort(wxDataViewEvent &);

    // Confirm, then clear `unread` from every entry of the feed.
    // Takes a copy because the refresh it triggers rebuilds rows_.
    void mark_all_read(Row r);

    // Sort rows_ in place by the current column header sort state.
    // Called from refresh() and the column-sorted event handler.
    void apply_sort();

    // Copy `text` to the clipboard and flash a status line so the user
    // has some feedback that something happened. Returns false if the
    // clipboard couldn't be opened.
    bool copy_to_clipboard(const std::string &text);

    // Return the currently-selected row (if any). Used by the
    // right-click menu and keystroke handlers.
    const Row *selected_row() const;

    // Select and scroll to the row for `url`, if present. Rows are
    // addressed by index, so after a Reset the URL is the only
    // stable handle on what the user had selected. An empty `url`
    // is the "(all feeds)" row.
    void select_url(const std::string &url);

    Elfeed *app_;
    std::function<void(const std::string &, bool)> on_activate_;
    wxDataViewCtrl *list_ = nullptr;
    wxObjectDataPtr<FeedsPanelModel> model_;

    // Nonzero while we change the selection ourselves. macOS reports
    // programmatic Select and Reset as SELECTION_CHANGED, and none of
    // those may rewrite the filter.
    int quiet_ = 0;
    // Coalesces selection changes from arrow-key repeat: the first
    // change applies at once, later ones within the window apply
    // once at its end. See on_selection_changed.
    wxTimer select_timer_;
    bool select_pending_ = false;

    // Append one column at construction-time defaults, by title. Used
    // both on first build and on reset_layout. Encapsulates the
    // per-title width/flags/hidden knowledge so column ordering can
    // be restored from DB state.
    void append_column(const wxString &title);
    // Clear + re-append columns in the given title order. Titles not
    // recognized are skipped; defaults not listed get appended last
    // so the user always sees every known column.
    void build_columns(const std::vector<std::string> &order);

    friend class FeedsPanelModel;
    std::vector<Row> rows_;

    // Default column order at construction time. Also serves as the
    // reset target for reset_layout() and the fallback completion
    // list when a saved order omits a column we now know about.
    std::vector<std::string> default_order_;
};

#endif
