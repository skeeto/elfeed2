#ifndef ELFEED_FEEDS_PANEL_HPP
#define ELFEED_FEEDS_PANEL_HPP

#include <wx/dataview.h>
#include <wx/panel.h>
#include <wx/timer.h>
#include <functional>
#include "elfeed.hpp"

class FeedsPanelModel;

// wxAUI-dockable panel listing all configured feeds under a pinned
// "(all feeds)" row, optionally grouped under category headers (a
// feed's category is its first autotag). Selecting a feed swaps the
// filter's `=` term for that feed; selecting a header swaps in its
// `+tag`; selecting "(all feeds)" removes both.
class FeedsPanel : public wxPanel {
public:
    // `on_activate` is invoked when the user selects a row, with the
    // feed's URL (empty for the "(all feeds)" row) or, for a category
    // header, its tag, and `activated` true for a double-click /
    // Enter. MainFrame uses it to rewrite the filter bar text.
    FeedsPanel(wxWindow *parent, Elfeed *app,
               std::function<void(const std::string &url,
                                  const std::string &tag,
                                  bool activated)>
                   on_activate);

    // Re-snapshot from app->feeds and repopulate. UI-thread only.
    // Keeps the selected feed selected across the rebuild.
    void refresh();

    // Highlight the row matching app->current_filter's `=` terms:
    // the feed whose URL minus scheme equals a lone term; with no `=`
    // term, the header of a lone category `+tag`, or "(all feeds)"
    // when there is neither; otherwise nothing. Never calls
    // on_activate. Call after every filter change so the highlight
    // can't go stale.
    void sync_selection();

    // Category tags (every feed's first tag), sorted, whether or not
    // grouping shows them as headers. These are the `+tag` terms a
    // feed or header pick replaces; with no tagged feeds it's empty
    // and picks leave every `+tag` alone, as before categories.
    const std::vector<std::string> &categories() const
    {
        return categories_;
    }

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
        // Unread entries stored under url.
        int64_t unread;
        // The "(all feeds)" pseudo-row, always rows_[0]. Its url is
        // empty and unread counts every unread entry, subscribed or
        // not.
        bool all = false;
        // A category header pseudo-row: url is empty, title is the
        // tag, and unread counts unread entries carrying the tag.
        bool header = false;
        // The tag a header heads, or a feed row's first autotag when
        // grouping. Empty on the "(untagged)" header and its feeds.
        std::string category;
    };

private:
    void on_activated(wxDataViewEvent &);
    void on_selection_changed(wxDataViewEvent &);
    // Hand the current selection to on_activate_, if any.
    void emit_selection(bool activated);
    void emit_row(const Row &r, bool activated);
    void on_context_menu(wxDataViewEvent &);
    void on_key(wxKeyEvent &);
    void on_sort(wxDataViewEvent &);

    // Confirm, then clear `unread` from every entry of the feed, or
    // for a header, every entry carrying its tag. Takes a copy
    // because the refresh it triggers rebuilds rows_.
    void mark_all_read(Row r);
    // Flip and persist grouping, then rebuild.
    void toggle_grouped();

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

    // Select and scroll to the row that is the same feed, header, or
    // pseudo-row as `like`, if present. Rows are addressed by index,
    // so after a Reset this identity is the only stable handle on
    // what the user had selected. Returns false if the row is gone.
    bool select_like(const Row &like);

    Elfeed *app_;
    std::function<void(const std::string &, const std::string &, bool)>
        on_activate_;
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
    // Set by build_columns: on macOS ClearColumns swaps in a new
    // native view with no selection, so the next refresh must take
    // the Reset-and-reselect path even if no row changed.
    bool columns_rebuilt_ = false;
    // Persisted as "feeds.grouped". On by default: a config without
    // tags shows no headers anyway.
    bool grouped_ = true;
    std::vector<std::string> categories_;
    // Whether rows_ carries category headers.
    bool headers() const { return grouped_ && !categories_.empty(); }

    // Default column order at construction time. Also serves as the
    // reset target for reset_layout() and the fallback completion
    // list when a saved order omits a column we now know about.
    std::vector<std::string> default_order_;
};

#endif
