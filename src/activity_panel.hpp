#ifndef ELFEED_ACTIVITY_PANEL_HPP
#define ELFEED_ACTIVITY_PANEL_HPP

#include <wx/panel.h>

#include <cstdint>
#include <map>

#include "elfeed.hpp"

// Bottom-dockable AUI pane rendering entry cadence as a
// GitHub-contributions-style heatmap: a single 53-column × 7-row
// grid covering the trailing 53 weeks through today, one cell per
// day, colour scaled from the entry count. Counts come from a DB
// query over all entries, so the view ignores the active filter.
class ActivityPanel : public wxPanel {
public:
    ActivityPanel(wxWindow *parent, Elfeed *app);

    // Re-query the grid's date range, re-bin and repaint. Linear in
    // the number of entries in the window. MainFrame calls it when
    // the pane is shown, after fetch results land and after an
    // import, but not on requery: the filter doesn't affect it.
    void refresh();

private:
    // refresh() without the repaint; also run lazily by on_paint
    // while dirty_ is set.
    void rebuild();

    void on_paint(wxPaintEvent &);
    void on_motion(wxMouseEvent &);
    void on_size(wxSizeEvent &);

    // Unix epoch of local midnight for the given timestamp. Local
    // TZ so cells align to how the user perceives days.
    static int64_t day_start_of(double epoch);

    Elfeed *app_;

    // Local-midnight epoch → entry count. Only days with ≥1 entry
    // are present; the renderer synthesizes empty cells.
    std::map<int64_t, int> counts_;
    // Range of nonzero counts. The color ramp maps
    // log(1+min_count_) → log(1+max_count_) across its full
    // hue sweep, so the quietest nonzero day always lands at the
    // cool end and the busiest at the warm end regardless of
    // absolute count magnitudes.
    int min_count_ = 0;
    int max_count_ = 0;

    // Pre-computed geometry inputs: the local-midnight epoch of
    // each cell in the 53×7 grid, and the month (0-11) of each
    // column's Sunday. Populated by refresh(); paint reads these
    // instead of running mktime/localtime 400+ times per frame.
    // Without this cache, on_paint took enough wall time on slow
    // machines (where mktime involves a tzdata lookup) that any
    // accidental repaint cascade during typing felt like a UI
    // freeze. Paint is now just lookups + rectangle fills.
    int64_t cell_day_[53][7] = {};
    int     col_month_[53]   = {};
    // Set until the first rebuild(), which the constructor skips
    // because the pane is usually hidden.
    bool    dirty_ = true;
};

#endif
