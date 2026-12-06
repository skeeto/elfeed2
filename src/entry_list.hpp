#ifndef ELFEED_ENTRY_LIST_HPP
#define ELFEED_ENTRY_LIST_HPP

#include <wx/dataview.h>
#include "elfeed.hpp"

class EntryListModel;

// Virtual wxDataViewCtrl displaying `app->entries`. Columns: Date,
// Title, Feed, Tags. Unread entries are drawn bold; read entries dim.
// Multi-select; users can right-click the header to hide columns and
// drag to reorder.
class EntryList : public wxDataViewCtrl {
public:
    // `zoom` scales the font relative to the platform default (1.0
    // is 100%), applied before the columns are built.
    EntryList(wxWindow *parent, Elfeed *app, double zoom);

    // Re-snapshot from app->entries.
    void refresh_items();

    // Mark a single row as needing repaint (e.g. after a tag change).
    void refresh_row(long row);

    // Index of the focused row, or -1 if none.
    long primary() const;

    // Row index for an item from a wxDataViewEvent, or -1.
    long row_of(const wxDataViewItem &item) const;

    // Indices of all selected rows, in ascending order.
    std::vector<long> selection() const;

    // How many rows the filter query should aim to produce by
    // default — derived from the current viewport height, with a
    // multi-page scroll buffer and safety clamps. Used to bound
    // live-filter work to "as much as the user can plausibly see"
    // rather than scanning the full history on every keystroke.
    // Overridden by an explicit `#N` in the filter expression.
    int desired_row_count() const;

    // Replace the current selection with just `row` (and focus it).
    void select_only(long row);

    // Replace the current selection with the contiguous range
    // [lo, hi] inclusive, focusing `primary` (which should be within
    // that range). Used by the visual-selection mode in MainFrame
    // to extend a range from the anchor row to the current cursor.
    // Emits no SELECTION_CHANGED on any port; the caller syncs the
    // preview itself.
    void select_range(long lo, long hi, long primary);

    // Scroll `row` into view if it isn't already.
    void ensure_visible_row(long row);

    // Persist current column widths/visibility into the DB. Called on
    // app close.
    void save_columns();

    // Re-sort app->entries according to the current column header
    // sort state. Called from refresh_items so new query results
    // land in the expected order.
    void apply_sort();

    // Restore construction-time columns and clear sort state. The
    // caller is expected to requery afterwards so app->entries
    // comes back in its natural (date DESC) SQL order.
    void reset_layout();

    // Rescale the font, row height, and column widths to `zoom`
    // times the platform default, then persist the columns.
    void set_zoom(double zoom);

private:
    void on_sort(wxDataViewEvent &);
    // Select `items`, focusing row `primary` (-1: leave focus), as
    // one native operation with SELECTION_CHANGED suppressed.
    void set_selection_quietly(const wxDataViewItemArray &items,
                               long primary);
    void append_column(const wxString &title);
    void build_columns(const std::vector<std::string> &order);

    Elfeed *app_;
    wxObjectDataPtr<EntryListModel> model_;
    std::vector<std::string> default_order_;
    // Font size the control was created with, captured once so each
    // zoom step is computed from it instead of compounding.
    double base_font_size_ = 0;
    double zoom_ = 1.0;
    // set_zoom re-applies the saved sort, which on macOS fires
    // COLUMN_SORTED; the order hasn't changed, so on_sort must not
    // requery then.
    bool zooming_ = false;
};

#endif
