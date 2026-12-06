#include "main_frame.hpp"

#include "activity_panel.hpp"
#include "downloads_panel.hpp"
#include "elfeed_import.hpp"
#include "entry_detail.hpp"
#include "image_cache.hpp"
#include "keys.hpp"
#include "util.hpp"
#include "entry_list.hpp"
#include "events.hpp"
#include "feeds_panel.hpp"
#include "log_panel.hpp"

#ifdef CPPHTTPLIB_MBEDTLS_SUPPORT
#include <mbedtls/build_info.h>
#endif
#include <pugixml.hpp>
#include <sqlite3.h>

#include <wx/app.h>
#include <wx/aui/framemanager.h>
#include <wx/busyinfo.h>
#include <wx/clipbrd.h>
#include <wx/dialog.h>
#include <wx/display.h>
#include <wx/file.h>
#include <wx/filedlg.h>
#include <wx/filename.h>
#include <wx/hyperlink.h>
#include <wx/icon.h>
#include <wx/log.h>
#include <wx/menu.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/textdlg.h>
#include <wx/msgdlg.h>
#include <wx/process.h>
#include <wx/richmsgdlg.h>
#include <wx/srchctrl.h>
#include <wx/sizer.h>
#include <wx/statusbr.h>
#include <wx/utils.h>

#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <set>
#include <string_view>
#include <unordered_map>

enum {
    ID_Fetch = wxID_HIGHEST + 1,
    ID_ImportClassic,
    ID_ReloadConfig,
    ID_EditConfig,
    ID_ShowConfig,
    ID_Subscribe,
    ID_ApplyAutotags,
    ID_ReclaimSpace,
    ID_PurgeUnsubscribed,
    ID_DownloadURL,
    ID_ToggleFeeds,
    ID_TogglePreview,
    ID_ToggleLog,
    ID_ToggleDownloads,
    ID_ToggleActivity,
    ID_ResetLayout,
    ID_ZoomIn,
    ID_ZoomOut,
    ID_ZoomReset,
};

// Zoom steps are 10% of the platform default size. The floor keeps
// text legible; past the ceiling few list rows fit on screen.
static const int kZoomMin = -5;
static const int kZoomMax = 10;

static double zoom_scale(int level)
{
    return 1.0 + level / 10.0;
}

// Fit `r` to the work area of the display it overlaps most: no larger
// than that area and not hanging off it, give or take `slack`. The
// slack leaves alone Windows frames, which legitimately sit a few
// pixels outside the work area (their invisible resize borders), and
// negative coordinates are fine on multi-monitor setups. A saved rect
// from before this check may be far off screen or larger than the
// display. Returns false if `r` overlaps no display's work area.
static bool fit_to_display(wxRect &r, int slack)
{
    wxRect area;
    long best = 0;
    for (unsigned i = 0; i < wxDisplay::GetCount(); i++) {
        wxRect a = wxDisplay(i).GetClientArea();
        wxRect overlap = a.Intersect(r);
        long size = overlap.IsEmpty()
                        ? 0 : (long)overlap.width * overlap.height;
        if (size > best) {
            best = size;
            area = a;
        }
    }
    if (best == 0) return false;
    r.width = std::min(r.width, area.width + 2 * slack);
    r.height = std::min(r.height, area.height + 2 * slack);
    r.x = std::clamp(r.x, area.x - slack,
                     area.x + area.width + slack - r.width);
    r.y = std::clamp(r.y, area.y - slack,
                     area.y + area.height + slack - r.height);
    return true;
}

MainFrame::MainFrame(Elfeed *app)
    : wxFrame(nullptr, wxID_ANY, "Elfeed2",
              wxDefaultPosition, wxDefaultSize)
    , app_(app)
{
    app_->event_sink = this;

    // Restore window geometry from the previous run. Format in the DB:
    // "x y w h maximized" (five ints, space-separated). If anything
    // looks off — unparseable, too small, or no longer on any
    // connected display's work area — fall back to the 1500x900
    // centered default.
    bool restored = false;
    std::string geom = db_load_ui_state(app_, "geometry");
    if (!geom.empty()) {
        int x = 0, y = 0, w = 0, h = 0, maxi = 0;
        bool ok = sscanf(geom.c_str(), "%d %d %d %d %d",
                         &x, &y, &w, &h, &maxi) == 5 &&
                  w >= 400 && h >= 300;
        wxRect saved(x, y, w, h);
        if (ok && fit_to_display(saved, FromDIP(16))) {
            // Moving a window onto a monitor with another DPI makes
            // Windows rescale it, by the old monitor's DPI over the
            // new one's, and the rescaled size would be saved and
            // scaled again next launch. Applying the rect a second
            // time, now that the window is on its monitor, undoes it,
            // as wx's own geometry restore does.
            wxSize dpi = GetDPI();
            SetSize(saved);
            if (GetDPI() != dpi) SetSize(saved);
            // Before Maximize: a hidden frame reports the maximized
            // rect from then on, and that would be saved at close as
            // the size to un-maximize to.
            normal_rect_ = saved;
            if (maxi) Maximize(true);
            restored = true;
        }
    }
    if (!restored) {
        SetClientSize(FromDIP(wxSize(1500, 900)));
        Centre();
        // Centre doesn't shrink a window larger than the work area
        // (13-inch laptops, 1366x768, high scaling) and pushes its
        // top-left, title bar included, off the screen.
        wxRect r = GetRect();
        if (fit_to_display(r, 0)) SetSize(r);
        normal_rect_ = GetRect();
    }

    // Title-bar / taskbar icon. wxICON() expands to:
    //   Windows: wxIcon("elfeed2") which loads the named ICON
    //            resource embedded by elfeed2.rc.
    //   GTK:     wxIcon(elfeed2_xpm) — needs an XPM symbol; we
    //            don't ship one yet, so the macro yields nothing.
    //   macOS:   no-op; the bundle's CFBundleIconFile is the
    //            single source of truth for app iconography.
    // Wrapped in #ifdef so non-Windows builds don't error on the
    // missing XPM symbol.
#ifdef __WXMSW__
    SetIcon(wxICON(elfeed2));
#endif

    // Needed before build_widgets so the panels come up zoomed
    // rather than repainting after the first frame.
    zoom_level_ = std::clamp(
        std::atoi(db_load_ui_state(app_, "zoom").c_str()),
        kZoomMin, kZoomMax);

    build_menus();
    build_widgets();
    bind_events();

    CreateStatusBar(1);
    // No menu item carries a help string, so wx's menu help would only
    // ever write "" into the field. On macOS a menu accelerator (zoom's
    // Cmd+=) highlights its item around the command, and that blank
    // replaced the command's own flash_status message.
    SetStatusBarPane(-1);

    requery();
    update_status();
    update_menu_checks();

    // Tick the status bar every 60s so "last fetch: Nm ago" advances
    // even when the user isn't interacting. Matches the minute-level
    // resolution of the display for the first hour; past that the
    // display changes rarely enough that the interval is invisible.
    status_timer_.SetOwner(this);
    Bind(wxEVT_TIMER,
         [this](wxTimerEvent &) { update_status_background(); },
         status_timer_.GetId());
    status_timer_.Start(60 * 1000);

    // One-shot revert timer for flash_status. Same handler — restoring
    // the regular status text — but a separate ID so it doesn't get
    // confused with the recurring tick above.
    flash_timer_.SetOwner(this);
    Bind(wxEVT_TIMER,
         [this](wxTimerEvent &) { flashing_ = false; update_status(); },
         flash_timer_.GetId());

    // Coalesce log persistence: flush the in-memory log to the DB
    // every 5 seconds rather than on every UI wake. on_close also
    // calls log_drain_to_db so a clean exit catches the last
    // unwritten window.
    log_drain_timer_.SetOwner(this);
    Bind(wxEVT_TIMER,
         [this](wxTimerEvent &) { log_drain_to_db(app_); },
         log_drain_timer_.GetId());
    log_drain_timer_.Start(5 * 1000);

    feed_counts_timer_.SetOwner(this);
    Bind(wxEVT_TIMER,
         [this](wxTimerEvent &) { refresh_feed_counts(); },
         feed_counts_timer_.GetId());

    layout_save_timer_.SetOwner(this);
    // Not while minimized: MSW's IsMaximized is false for a minimized
    // window, so a tick would store a maximized window as normal. The
    // first tick after restore catches up.
    Bind(wxEVT_TIMER,
         [this](wxTimerEvent &) {
             if (!IsIconized()) save_layout_state();
         },
         layout_save_timer_.GetId());
    layout_save_timer_.Start(10 * 1000);

    // One-shot debounce for filter-bar typing. on_filter_text starts
    // it; when the user pauses for ~180 ms, this fires the actual
    // requery with the viewport cap applied (live-typing mode).
    // Enter/Escape/focus-out paths stop the timer and call
    // commit_filter(/*capped=*/false) instead, so leaving the
    // filter bar always produces the full uncapped match set.
    filter_debounce_.SetOwner(this);
    Bind(wxEVT_TIMER,
         [this](wxTimerEvent &) { commit_filter(/*capped=*/true); },
         filter_debounce_.GetId());

    fetch_refresh_timer_.SetOwner(this);
    Bind(wxEVT_TIMER, [this](wxTimerEvent &) { fetch_refresh(); },
         fetch_refresh_timer_.GetId());

    fetch_resume_timer_.SetOwner(this);
    Bind(wxEVT_TIMER,
         [this](wxTimerEvent &) {
             drain_fetch_results();
             update_status_background();
         },
         fetch_resume_timer_.GetId());

    image_relayout_timer_.SetOwner(this);
    Bind(wxEVT_TIMER,
         [this](wxTimerEvent &) {
             if (detail_ && pane_shown("entry_detail")) detail_->relayout();
             else preview_images_stale_ = true;
         },
         image_relayout_timer_.GetId());

    // Focus the entry list so vi-style keys work immediately.
    CallAfter([this] { list_->SetFocus(); });
}

MainFrame::~MainFrame()
{
    app_->event_sink = nullptr;
    // mgr_.UnInit() happens in on_close, but cover the path where
    // the frame is destroyed without a close event (rare).
    mgr_.UnInit();
}

// ---- Building ------------------------------------------------------

void MainFrame::build_menus()
{
    auto *mbar = new wxMenuBar;

    auto *m_elfeed = new wxMenu;
    // F5 is the universal "refresh" key on Windows/Linux, but on macOS
    // F5 is intercepted by the OS for spotlight / function-key remaps.
    // Use Cmd+R on macOS — that's what browsers and Finder use for
    // reload, and what users reach for when they want "update now".
    // (Capital G also works on all platforms; see on_list_key.)
#ifdef __WXOSX__
    m_elfeed->Append(ID_Fetch, "&Fetch All\tCtrl+R");
#else
    m_elfeed->Append(ID_Fetch, "&Fetch All\tF5");
#endif
    m_elfeed->Append(ID_ReloadConfig, "&Reload Config\tCtrl+Shift+R");
    m_elfeed->Append(ID_EditConfig, wxT("&Edit Config…"));
    m_elfeed->Append(ID_ShowConfig, "&Show Config File");
    // &S is Show Config File's, so B for the mnemonic.
    m_elfeed->Append(ID_Subscribe, wxT("Su&bscribe to Feed…"));
    m_elfeed->Append(ID_ApplyAutotags,
                     wxT("&Apply Feed Tags to Old Entries…"));
    // Download &URL... — `U` mnemonic so we don't collide with the
    // `D` that's already in "Reclaim &Disk Space…" below. The
    // menu accelerator is Ctrl+Shift+D; the bare `p` key also
    // triggers this when the entry list has focus
    // (see on_list_key).
    m_elfeed->Append(ID_DownloadURL,
                     wxT("Download &URL…\tCtrl+Shift+D"));
    m_elfeed->AppendSeparator();
    m_elfeed->Append(ID_ImportClassic, wxT("&Import Classic Elfeed Index…"));
    // Drops the image LRU and VACUUMs the DB. Named for what the
    // user gets rather than what SQLite calls it.
    m_elfeed->Append(ID_ReclaimSpace, wxT("Reclaim &Disk Space…"));
    m_elfeed->Append(ID_PurgeUnsubscribed,
                     wxT("&Purge Unsubscribed Feeds…"));
    m_elfeed->AppendSeparator();
    m_elfeed->Append(wxID_EXIT, "&Quit\tCtrl+Q");
    mbar->Append(m_elfeed, "&Elfeed");

    auto *m_view = new wxMenu;
    menu_feeds_id_ =
        m_view->AppendCheckItem(ID_ToggleFeeds,     "&Feeds")->GetId();
    menu_preview_id_ =
        m_view->AppendCheckItem(ID_TogglePreview,   "&Preview")->GetId();
    menu_log_id_ =
        m_view->AppendCheckItem(ID_ToggleLog,       "&Log")->GetId();
    menu_downloads_id_ =
        m_view->AppendCheckItem(ID_ToggleDownloads, "&Downloads")->GetId();
    menu_activity_id_ =
        m_view->AppendCheckItem(ID_ToggleActivity,  "&Activity")->GetId();
    m_view->AppendSeparator();
    m_view->Append(ID_ResetLayout, "&Reset Layout");
    // Ctrl is Cmd on macOS. Ctrl+Shift+= and the keypad +/- also
    // work; see the frame's wxEVT_CHAR_HOOK in bind_events.
    m_view->AppendSeparator();
    m_view->Append(ID_ZoomIn,    "Zoom &In\tCtrl+=");
    m_view->Append(ID_ZoomOut,   "Zoom &Out\tCtrl+-");
    m_view->Append(ID_ZoomReset, "Actual &Size\tCtrl+0");
    mbar->Append(m_view, "&View");

    auto *m_help = new wxMenu;
    m_help->Append(wxID_ABOUT, "&About elfeed2");
    mbar->Append(m_help, "&Help");

    SetMenuBar(mbar);
}

// db_load_ui_state returns {} both for a missing key and for a stored
// empty string, and an empty filter is a state the user can choose
// (every entry). Only a never-saved filter should fall back to
// default-filter. Query-only, so it doesn't belong in db.cpp's API.
static bool ui_state_exists(Elfeed *app, const char *key)
{
    if (!app->db) return false;
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(app->db, "SELECT 1 FROM ui_state WHERE key=?",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
    bool found = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return found;
}

// Scale the dock_size fields of a saved AUI perspective so the side
// docks leave the centre column at least `min_centre` of `client`.
// wxAUI installs saved dock sizes as given and lays out the fixed
// docks first, so docks saved on a wide monitor and restored into a
// smaller window squeeze the entry list to zero width, and that
// layout is then saved again. Sizes are scaled proportionally, which
// keeps the user's ratio between Feeds and Preview.
static std::string clamp_dock_sizes(const std::string &persp,
                                    wxSize client, int min_centre)
{
    struct Part { size_t begin, end; int dir, size; };
    std::vector<Part> docks;
    long across = 0, down = 0;  // left+right, top+bottom
    for (size_t b = 0; b < persp.size();) {
        size_t e = persp.find('|', b);
        if (e == std::string::npos) e = persp.size();
        int dir, layer, row, size;
        if (persp.compare(b, 10, "dock_size(") == 0 &&
            std::sscanf(persp.c_str() + b, "dock_size(%d,%d,%d)=%d",
                        &dir, &layer, &row, &size) == 4 && size > 0) {
            if (dir == wxAUI_DOCK_LEFT || dir == wxAUI_DOCK_RIGHT) {
                across += size;
                docks.push_back({b, e, dir, size});
            } else if (dir == wxAUI_DOCK_TOP || dir == wxAUI_DOCK_BOTTOM) {
                down += size;
                docks.push_back({b, e, dir, size});
            }
        }
        b = e + 1;
    }
    // A window too small for the margin still keeps half for itself.
    long wbudget = std::max(client.x - min_centre, client.x / 2);
    long hbudget = std::max(client.y - min_centre, client.y / 2);
    if (across <= wbudget && down <= hbudget) return persp;

    std::string out;
    size_t copied = 0;
    for (const Part &d : docks) {
        bool horiz = d.dir == wxAUI_DOCK_LEFT || d.dir == wxAUI_DOCK_RIGHT;
        long total = horiz ? across : down;
        long budget = horiz ? wbudget : hbudget;
        if (total <= budget) continue;
        int size = (int)std::max(1L, d.size * budget / total);
        size_t eq = persp.find('=', d.begin);
        out.append(persp, copied, eq + 1 - copied);
        out += std::to_string(size);
        copied = d.end;
    }
    out.append(persp, copied, std::string::npos);
    return out;
}

void MainFrame::build_widgets()
{
    auto *outer = new wxPanel(this);
    auto *vsz = new wxBoxSizer(wxVERTICAL);

    // Filter bar stays outside AUI as a fixed top strip. The initial
    // text is the last filter the user had (persisted to the DB on
    // filter blur), falling back to the config's default_filter
    // when none was ever saved.
    std::string initial_filter = db_load_ui_state(app_, "filter");
    if (initial_filter.empty() && !ui_state_exists(app_, "filter"))
        initial_filter = app_->default_filter;
    filter_ = new wxSearchCtrl(outer, wxID_ANY,
                               wxString::FromUTF8(initial_filter),
                               wxDefaultPosition, wxDefaultSize,
                               wxTE_PROCESS_ENTER);
    filter_->ShowSearchButton(false);
    filter_->ShowCancelButton(true);
    app_->current_filter = filter_parse(initial_filter);
    vsz->Add(filter_, 0, wxEXPAND | wxALL, FromDIP(4));

    // AUI manager lives on a host panel that fills the rest.
    auto *aui_host = new wxPanel(outer, wxID_ANY);
    vsz->Add(aui_host, 1, wxEXPAND);

    outer->SetSizer(vsz);

    auto *frame_sz = new wxBoxSizer(wxVERTICAL);
    frame_sz->Add(outer, 1, wxEXPAND);
    SetSizer(frame_sz);

    mgr_.SetManagedWindow(aui_host);

    list_      = new EntryList(aui_host, app_, zoom_scale(zoom_level_));
    detail_    = new EntryDetail(aui_host, app_);
    if (zoom_level_ != 0) detail_->set_zoom(zoom_scale(zoom_level_));
    feeds_     = new FeedsPanel(aui_host, app_,
                                [this](const std::string &url,
                                       const std::string &tag,
                                       bool activated) {
                                    if (!tag.empty())
                                        set_filter_to_category(tag);
                                    else
                                        set_filter_to_feed(url);
                                    // Selecting already filtered, so a
                                    // double-click / Enter means "go
                                    // read": hand the keys to the list.
                                    if (activated) list_->SetFocus();
                                });
    log_       = new LogPanel(aui_host, app_);
    downloads_ = new DownloadsPanel(aui_host, app_);
    activity_  = new ActivityPanel(aui_host, app_);

    // Default layout at the 1500x900 default client size:
    //   Feeds   left   350 px, full height
    //   Preview right  500 px (1/3 of width), full height
    //   Center: entry list on top + Downloads docked beneath, sharing
    //           the middle 650 px column. Downloads is 180 px (1/5
    //           of height); list takes the remaining 720 px (4/5).
    //
    // The panels' default column widths are sized to these panes:
    // Feeds holds Title + Unread + Updated, and the entry list holds
    // all four columns with Tags still in view. Change one side and
    // check the other, or the last column starts out of sight. On
    // macOS NSTableView's cell spacing comes out of the Title columns.
    //
    // Layer matters: feeds and preview at Layer(1) become outer columns
    // that span the full window height, while downloads at Layer(0)
    // sits in the inner ring directly under the central pane and
    // doesn't extend under the side columns. wxAUI's "onion" docking:
    // higher layer = farther from center.
    //
    // wxAUI ignores wxAuiPaneInfo::BestSize for layered side docks;
    // it uses MinSize as the floor and the contained panel's
    // intrinsic best size otherwise. The only knob that reliably
    // pins the initial dock dimensions is MinSize itself, so we set
    // it here to the desired width/height. We then drop these floors
    // back to a tiny size after the first mgr_.Update() (below) so
    // the user can drag panes narrower than the construction
    // defaults — the dock_size is captured in the saved perspective
    // by then and doesn't need MinSize to survive.
    mgr_.AddPane(list_,
                 wxAuiPaneInfo()
                     .Name("entry_list")
                     .CenterPane()
                     .CaptionVisible(false));
    mgr_.AddPane(feeds_,
                 wxAuiPaneInfo()
                     .Name("feeds")
                     .Caption("Feeds")
                     .Left()
                     .Layer(1)
                     .MinSize(FromDIP(wxSize(350, -1)))
                     .Show());
    mgr_.AddPane(detail_,
                 wxAuiPaneInfo()
                     .Name("entry_detail")
                     .Caption("Preview")
                     .Right()
                     .Layer(1)
                     .MinSize(FromDIP(wxSize(500, -1)))
                     .Show());
    mgr_.AddPane(downloads_,
                 wxAuiPaneInfo()
                     .Name("downloads")
                     .Caption("Downloads")
                     .Bottom()
                     .Layer(0)
                     .MinSize(FromDIP(wxSize(-1, 180)))
                     .Show());
    mgr_.AddPane(log_,
                 wxAuiPaneInfo()
                     .Name("log")
                     .Caption("Log")
                     .Bottom()
                     .Layer(0)
                     .MinSize(FromDIP(wxSize(-1, 200)))
                     .Hide());
    mgr_.AddPane(activity_,
                 wxAuiPaneInfo()
                     .Name("activity")
                     .Caption("Activity")
                     .Bottom()
                     .Layer(0)
                     // One 53×7 heatmap grid plus month-label and
                     // day-label strips. ~130 px holds it cleanly
                     // at a reasonable cell size; resize to taste.
                     .MinSize(FromDIP(wxSize(-1, 150)))
                     .Hide());

    // Run an initial Update with just the construction-time defaults
    // so wxAUI computes dock_size entries from the MinSize hints
    // above. Snapshot the resulting perspective for Reset Layout
    // before any saved perspective is applied on top — the snapshot
    // includes the MinSize values, but loosen_pane_min_sizes() will
    // override them after every load (initial and Reset).
    mgr_.Update();
    default_perspective_ = mgr_.SavePerspective();

    std::string saved = db_load_ui_state(app_, "layout");
    if (!saved.empty()) {
        // The AUI host isn't laid out yet, so budget from the frame.
        // A maximized frame may not have its final size until the
        // first layout; the display's work area is close enough.
        wxSize client = GetClientSize();
        if (IsMaximized()) {
            int d = wxDisplay::GetFromWindow(this);
            client = wxDisplay(d == wxNOT_FOUND ? 0 : (unsigned)d)
                         .GetClientArea().GetSize();
        }
        saved = clamp_dock_sizes(saved, client, FromDIP(200));

        // LoadPerspective copies each saved pane over the one built
        // above wholesale, caption and every flag included, and hides
        // panes the string doesn't name. Keep the code's say over
        // what it owns, so a changed caption, flag or new pane takes
        // effect for users with a saved layout: restore the built
        // caption and flags, keeping only the user's show/float/
        // maximize state, docking and sizes from the string.
        wxAuiPaneInfoArray built = mgr_.GetAllPanes();
        mgr_.LoadPerspective(wxString::FromUTF8(saved), false);
        const unsigned user_state =
            wxAuiPaneInfo::optionFloating | wxAuiPaneInfo::optionHidden |
            wxAuiPaneInfo::optionActive | wxAuiPaneInfo::optionMaximized |
            wxAuiPaneInfo::savedHiddenState | wxAuiPaneInfo::actionPane;
        for (size_t i = 0; i < built.GetCount(); i++) {
            const wxAuiPaneInfo &b = built.Item(i);
            wxAuiPaneInfo &pi = mgr_.GetPane(b.name);
            if (!pi.IsOk()) continue;
            std::string key = "|name=" + b.name.utf8_string() + ";";
            if (saved.find(key) == std::string::npos) {
                pi = b;  // same window; gets its default show and dock
                continue;
            }
            pi.caption = b.caption;
            pi.state = (b.state & ~user_state) | (pi.state & user_state);
        }

        // A pane floated on a monitor that has since been unplugged
        // would be created there: wxAUI hands floatx/floaty to the
        // floating frame unchecked, and on Windows nothing pulls it
        // back. Let the OS place it instead. floating_size may be
        // unset, so test with a nominal size.
        wxAuiPaneInfoArray &panes = mgr_.GetAllPanes();
        for (size_t i = 0; i < panes.GetCount(); i++) {
            wxAuiPaneInfo &pi = panes.Item(i);
            if (!pi.IsFloating() || pi.floating_pos == wxDefaultPosition)
                continue;
            wxSize size = pi.floating_size;
            if (size.x <= 0 || size.y <= 0)
                size = FromDIP(wxSize(200, 150));
            wxRect r(pi.floating_pos, size);
            bool visible = false;
            for (unsigned d = 0; d < wxDisplay::GetCount(); d++)
                visible |= wxDisplay(d).GetClientArea().Intersects(r);
            if (!visible) pi.floating_pos = wxDefaultPosition;
        }
    }

    // Drop the MinSize hints so the user can drag any pane narrower
    // than its construction default. Done AFTER LoadPerspective
    // because the perspective string carries MinSize and applying
    // it would put the floors back. Done in Reset Layout too via
    // the same helper.
    loosen_pane_min_sizes();
    mgr_.Update();
}

void MainFrame::loosen_pane_min_sizes()
{
    const wxSize floor = FromDIP(wxSize(40, 40));
    for (const char *name :
         {"feeds", "entry_detail", "downloads", "log", "activity"}) {
        wxAuiPaneInfo &pi = mgr_.GetPane(name);
        if (pi.IsOk()) pi.MinSize(floor);
    }
}

void MainFrame::bind_events()
{
    Bind(wxEVT_ELFEED_WAKE, &MainFrame::on_wake, this);
    Bind(wxEVT_MENU, &MainFrame::on_fetch_all,        this, ID_Fetch);
    Bind(wxEVT_MENU, &MainFrame::on_reload_config,    this, ID_ReloadConfig);
    Bind(wxEVT_MENU, &MainFrame::on_edit_config,      this, ID_EditConfig);
    Bind(wxEVT_MENU, &MainFrame::on_show_config,      this, ID_ShowConfig);
    Bind(wxEVT_MENU, &MainFrame::on_subscribe,        this, ID_Subscribe);
    Bind(wxEVT_MENU, &MainFrame::on_apply_autotags,   this, ID_ApplyAutotags);
    Bind(wxEVT_MENU, &MainFrame::on_import_classic,   this, ID_ImportClassic);
    Bind(wxEVT_MENU, &MainFrame::on_reclaim_space,    this, ID_ReclaimSpace);
    Bind(wxEVT_MENU, &MainFrame::on_purge_unsubscribed, this,
         ID_PurgeUnsubscribed);
    Bind(wxEVT_MENU,
         [this](wxCommandEvent &) { action_download_url(); },
         ID_DownloadURL);
    Bind(wxEVT_MENU, &MainFrame::on_toggle_feeds,     this, ID_ToggleFeeds);
    Bind(wxEVT_MENU, &MainFrame::on_toggle_preview,   this, ID_TogglePreview);
    Bind(wxEVT_MENU, &MainFrame::on_toggle_log,       this, ID_ToggleLog);
    Bind(wxEVT_MENU, &MainFrame::on_toggle_downloads, this, ID_ToggleDownloads);
    Bind(wxEVT_MENU, &MainFrame::on_toggle_activity,  this, ID_ToggleActivity);
    Bind(wxEVT_MENU, &MainFrame::on_reset_layout,     this, ID_ResetLayout);
    Bind(wxEVT_MENU,
         [this](wxCommandEvent &) { set_zoom(zoom_level_ + 1); },
         ID_ZoomIn);
    Bind(wxEVT_MENU,
         [this](wxCommandEvent &) { set_zoom(zoom_level_ - 1); },
         ID_ZoomOut);
    Bind(wxEVT_MENU,
         [this](wxCommandEvent &) { set_zoom(0); },
         ID_ZoomReset);
    // A menu item holds one accelerator, but `+` is shifted on US
    // layouts, so people press Ctrl+Shift+= (or Ctrl++) for zoom in,
    // as browsers accept. Every pane's key handler Skips modified
    // keys it doesn't use, so they arrive here from any focus.
    Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &e) {
        int code = e.GetKeyCode();
        if (e.ControlDown() && !e.AltDown()) {
            if (code == '+' || code == WXK_NUMPAD_ADD ||
                (code == '=' && e.ShiftDown())) {
                set_zoom(zoom_level_ + 1);
                return;
            }
            if (code == WXK_NUMPAD_SUBTRACT) {
                set_zoom(zoom_level_ - 1);
                return;
            }
#ifdef __WXMSW__
            // wxMSW builds the accelerator table from the virtual key
            // of each accelerator's character and drops the Shift that
            // VkKeyScan says the character needs. Where '=' is Shift+0
            // (German, Nordic, Spanish, ...), "Ctrl+=" becomes a second
            // Ctrl+0 ahead of Actual Size, so Ctrl+0 zoomed in and the
            // real Ctrl+= (Ctrl+Shift+0) matched nothing. This hook
            // runs before accelerator translation, so settle both here.
            if (code == '0' && !e.ShiftDown()) {
                set_zoom(0);
                return;
            }
            SHORT eq = VkKeyScanW(L'=');
            if (eq != -1 && (eq >> 8) == 1 && e.ShiftDown() &&
                e.GetRawKeyCode() == (wxUint32)(eq & 0xff)) {
                set_zoom(zoom_level_ + 1);
                return;
            }
#endif
        }
        e.Skip();
    });
    Bind(wxEVT_MENU, &MainFrame::on_about, this, wxID_ABOUT);
    Bind(wxEVT_MENU, &MainFrame::on_quit,  this, wxID_EXIT);
    Bind(wxEVT_CLOSE_WINDOW, &MainFrame::on_close, this);
    // Bind on the manager, not on `this`: wxAuiManagerEvent inherits
    // from wxEvent (not wxCommandEvent) so it doesn't propagate up
    // to the frame. The previous frame-level bind silently never
    // fired, which is why the View menu's check marks lagged the
    // actual pane state after an X-button close.
    mgr_.Bind(wxEVT_AUI_PANE_CLOSE, &MainFrame::on_pane_close, this);
    Bind(wxEVT_MOVE, &MainFrame::on_frame_move_size, this);
    Bind(wxEVT_SIZE, &MainFrame::on_frame_move_size, this);

    filter_->Bind(wxEVT_TEXT, &MainFrame::on_filter_text, this);
    filter_->Bind(wxEVT_SEARCH_CANCEL, [this](wxCommandEvent &) {
        filter_->Clear();
    });
    filter_->Bind(wxEVT_CHAR_HOOK, &MainFrame::on_filter_key, this);
    watch_composition(filter_);
    // GTK's Return, after the input method has had it; see
    // on_filter_key. Not skipped, so wxSearchCtrl doesn't follow it
    // with a wxEVT_SEARCH.
    filter_->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent &) {
        filter_debounce_.Stop();
        list_->SetFocus();
    });
    // Persist the current filter text when the user leaves the filter
    // control (blur), so it's remembered across runs.
    filter_->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent &e) {
        // Leaving the filter bar: drop the live-typing row cap
        // and show the full match set. Stop any pending debounce
        // first (its in-flight commit would have been capped);
        // then commit uncapped. Stop() is a no-op if the timer
        // isn't running, so just always call it.
        filter_debounce_.Stop();
        commit_filter(/*capped=*/false);
        db_save_ui_state(app_, "filter",
                         filter_->GetValue().utf8_string().c_str());
        e.Skip();
    });

    list_->Bind(wxEVT_DATAVIEW_SELECTION_CHANGED,
                &MainFrame::on_list_selected, this);
    list_->Bind(wxEVT_DATAVIEW_ITEM_ACTIVATED,
                &MainFrame::on_list_activated, this);
    list_->Bind(wxEVT_DATAVIEW_ITEM_CONTEXT_MENU,
                &MainFrame::on_list_context_menu, this);
    list_->Bind(wxEVT_CHAR_HOOK, &MainFrame::on_list_key, this);

    // A count belongs to the list or reader it was typed into. Left
    // armed while focus wanders (a click into the filter bar, whose
    // Enter hands focus straight back to the list), it would pin the
    // status bar to "Count: N" and then apply to a motion in an
    // unrelated result set. CHILD_FOCUS reaches the frame for any
    // descendant, unlike KILL_FOCUS on the native list control. Its
    // event object stays the newly focused window as it propagates;
    // FindFocus may still report the old one mid-handoff on Cocoa.
    Bind(wxEVT_CHILD_FOCUS, [this](wxChildFocusEvent &e) {
        e.Skip();  // wxControlContainer tracks the last focused child
        reader_focused_ = false;
        for (wxWindow *w = e.GetWindow(); w; w = w->GetParent())
            if (w == detail_) reader_focused_ = true;
        if (pending_count_ == 0) return;
        for (wxWindow *w = e.GetWindow(); w; w = w->GetParent()) {
            if (w == list_ || w == detail_) return;
        }
        take_count();
    });
}

// ---- Data plumbing -------------------------------------------------

namespace {

// Entry keys saved across a requery, matched against the new rows by
// id through string_views so the pass over a large listing allocates
// nothing per row. The namespace is checked on a hit.
struct SavedKeys {
    std::vector<std::pair<std::string, std::string>> keys;  // ns, id
    std::unordered_multimap<std::string_view, size_t> by_id;

    size_t add(const Entry &e)
    {
        keys.emplace_back(e.namespace_, e.id);
        return keys.size() - 1;
    }
    // After the last add: the views point into `keys`.
    void index()
    {
        by_id.reserve(keys.size());
        for (size_t i = 0; i < keys.size(); i++)
            by_id.emplace(keys[i].second, i);
    }
    template <typename F> void match(const Entry &e, F f) const
    {
        auto [it, end] = by_id.equal_range(e.id);
        for (; it != end; ++it)
            if (keys[it->second].first == e.namespace_) f(it->second);
    }
};

} // namespace

void MainFrame::requery(int default_limit, bool keep_view)
{
    // Row indices are about to change; the old anchor no longer
    // points to the same entry. A user-driven requery exits visual
    // mode silently — the user's selection will be re-homed by the
    // ns/id lookup below. keep_view re-homes the anchor instead.
    long old_anchor = visual_anchor_;
    visual_anchor_ = -1;

    std::string sel_ns, sel_id;
    long primary = list_->primary();
    bool have_primary =
        primary >= 0 && (size_t)primary < app_->entries.size();
    if (have_primary) {
        sel_ns = app_->entries[(size_t)primary].namespace_;
        sel_id = app_->entries[(size_t)primary].id;
    }

    // For keep_view: the selection beyond the primary row, the visual
    // anchor, and the rows around the primary, nearest first,
    // alternating below and above. The neighbours stand in for a
    // primary entry that drops out (marked read under +unread): the
    // entry after it is where the cursor would have gone anyway. A
    // bounded window, since a long run of rows all leaving at once
    // is the unusual case and row 0 is an acceptable answer there.
    SavedKeys saved;
    size_t nsel = 0;
    size_t anchor_key = (size_t)-1;
    size_t neighbours_begin = 0;
    if (keep_view) {
        std::vector<long> sel = list_->selection();
        if (sel.size() > 1) {
            for (long i : sel)
                if (i >= 0 && (size_t)i < app_->entries.size())
                    saved.add(app_->entries[(size_t)i]);
            nsel = saved.keys.size();
        }
        if (old_anchor >= 0 && (size_t)old_anchor < app_->entries.size())
            anchor_key = saved.add(app_->entries[(size_t)old_anchor]);
        neighbours_begin = saved.keys.size();
        if (have_primary) {
            long n = (long)app_->entries.size();
            for (long d = 1; d <= 64; d++) {
                if (primary + d < n)
                    saved.add(app_->entries[(size_t)(primary + d)]);
                if (primary - d >= 0)
                    saved.add(app_->entries[(size_t)(primary - d)]);
            }
        }
        saved.index();
    }

    // Caller decides whether to apply a default row cap. Live-
    // typing passes the viewport size; everything else (blur,
    // Ctrl+L, import, fetch arrival, preset keys) passes 0 for
    // the full match set.
    //
    // The cap is correctness-preserving only when SQL streams in
    // display order. SQL orders by date, so the cap stays valid
    // when the listing is sorted on the Date column (either
    // direction) or has no explicit sort key (col < 0; the
    // panel's natural order is then date desc, matching SQL's
    // default). For Title/Feed/Tags sort, the panel re-sorts the
    // returned set in C++, and a date-streamed cap would have
    // taken the wrong subset of rows — lift the cap so the
    // resort sees every match.
    //
    // An explicit #N, though, means the newest N in every sort, as in
    // classic Elfeed: streaming ascending under it would return the
    // oldest N, and which N showed would depend on whether a requery
    // had happened since the header click. Stream date DESC there and
    // let refresh_items' apply_sort put them in display order.
    DataViewSort s = dataview_current_sort(list_);
    bool sql_ascending =
        s.col == 0 && s.ascending && app_->current_filter.limit == 0;
    bool stream_matches_display = (s.col == 0 || s.col < 0);
    int effective_default = stream_matches_display ? default_limit : 0;
    db_query_entries(app_, app_->current_filter, app_->entries,
                     effective_default, sql_ascending);
    list_->refresh_items();
    // Note: activity_ is filter-independent, driven by the DB
    // directly, so a requery (which runs on every filter keystroke)
    // should not trigger it. Activity refresh happens in
    // fetch_refresh, on pane-show, and after import.

    long new_primary = -1;
    if (!sel_ns.empty()) {
        for (size_t i = 0; i < app_->entries.size(); i++) {
            auto &e = app_->entries[i];
            if (e.namespace_ == sel_ns && e.id == sel_id) {
                new_primary = (long)i;
                break;
            }
        }
    }

    if (!keep_view) {
        if (new_primary < 0 && !app_->entries.empty()) new_primary = 0;
        if (new_primary >= 0) {
            list_->select_only(new_primary);
            list_->ensure_visible_row(new_primary);
        }
    } else {
        std::vector<long> new_sel;
        long new_anchor = -1;
        long nearest = -1;
        size_t nearest_key = (size_t)-1;
        if (!saved.keys.empty()) {
            for (size_t i = 0; i < app_->entries.size(); i++) {
                saved.match(app_->entries[i], [&](size_t k) {
                    if (k < nsel) new_sel.push_back((long)i);
                    if (k == anchor_key) new_anchor = (long)i;
                    if (k >= neighbours_begin && k < nearest_key) {
                        nearest_key = k;
                        nearest = (long)i;
                    }
                });
            }
        }
        std::sort(new_sel.begin(), new_sel.end());
        new_sel.erase(std::unique(new_sel.begin(), new_sel.end()),
                      new_sel.end());
        if (new_primary < 0) {
            if (!new_sel.empty())    new_primary = new_sel.front();
            else if (nearest >= 0)   new_primary = nearest;
            else if (!app_->entries.empty()) new_primary = 0;
        }
        restoring_selection_ = true;
        if (new_sel.size() > 1) {
            auto *model =
                static_cast<wxDataViewVirtualListModel *>(list_->GetModel());
            wxDataViewItemArray items;
            items.reserve(new_sel.size());
            for (long r : new_sel)
                items.push_back(model->GetItem((unsigned)r));
            list_->SetSelections(items);
            if (new_primary >= 0)
                list_->SetCurrentItem(model->GetItem((unsigned)new_primary));
            visual_anchor_ = new_anchor;
        } else if (new_primary >= 0) {
            list_->select_only(new_primary);
            // A one-row visual range is just its anchor.
            if (new_anchor == new_primary) visual_anchor_ = new_anchor;
        }
        restoring_selection_ = false;
    }

    // Rendering the preview is only useful when the pane is
    // visible — otherwise db_entry_load_details + HTML build +
    // image-cache inline all run for nothing. When the pane is
    // re-opened, toggle_pane calls show_entry(current primary)
    // so the pane catches up with whatever's selected.
    if (pane_shown("entry_detail")) {
        if (new_primary >= 0 && (size_t)new_primary < app_->entries.size())
            show_preview(&app_->entries[(size_t)new_primary]);
        else
            show_preview(nullptr);
    }
}

MainFrame *MainFrame::of(wxWindow *w)
{
    for (; w; w = w->GetParent())
        if (auto *frame = dynamic_cast<MainFrame *>(w)) return frame;
    return nullptr;
}

void MainFrame::flash_status(const wxString &msg)
{
    // Restart the timer on each call so consecutive flashes (e.g.
    // user copies several entries in quick succession) each get
    // their full visibility window before reverting.
    SetStatusText(msg);
    flashing_ = true;
    flash_timer_.StartOnce(2000);
}

void MainFrame::update_status_background()
{
    // Workers wake the UI constantly during a fetch or download, and
    // a download from a fast server wakes it within milliseconds of
    // 'd', so an unconditional refresh here erased "Downloading ..."
    // before it ever painted. The flash timer restores the regular
    // text when it expires.
    if (!flashing_) update_status();
}

void MainFrame::update_status()
{
    // A pending count owns the status bar until it's consumed, so a
    // fetch wake or the minute tick can't hide what the next motion
    // is about to do. take_count calls back here to restore.
    if (pending_count_ > 0) {
        SetStatusText(wxString::Format("Count: %ld", pending_count_));
        return;
    }
    if (!sticky_status_.empty()) {
        SetStatusText(sticky_status_);
        return;
    }
    int unread = 0;
    for (auto &e : app_->entries) {
        if (std::find(e.tags.begin(), e.tags.end(), "unread")
            != e.tags.end())
            unread++;
    }
    int active = app_->fetches_active.load();
    int total = app_->fetches_total.load();

    // Build the status line by concatenation rather than as a single
    // wxString::Format call. Embedding non-ASCII glyphs (… and ·)
    // inside the format literal routes through wx's format-string
    // machinery, which does a narrow/wide conversion dance inside
    // Format and has hit a null-format-pointer crash on Linux at
    // wxFormatConverterBase<char>::Convert. Keeping every format
    // string ASCII-only (so only %d conversions run through Format)
    // and splicing the glyphs in via wxString += wxT(...) sidesteps
    // it — the wide literals never touch the narrow-format path.
    // \u2026 = …, \u00b7 = ·.
    wxString msg;
    if (active > 0) {
        msg = wxString::Format("Fetching %d/%d", active, total);
        msg += wxT(" \u2026  ");
        msg += wxString::Format("%d unread of %d",
                                unread, (int)app_->entries.size());
        msg += wxT("  \u00b7  ");
        msg += wxString::Format("%d feeds", (int)app_->feeds.size());
    } else {
        // Append "last fetch" so the user can tell at a glance how
        // stale the view is. We don't poll automatically — this is
        // the nudge that tells them when it's time to fetch.
        wxString last = wxString::FromUTF8(
            format_relative_time(app_->last_fetch));
        msg = wxString::Format("%d unread of %d",
                               unread, (int)app_->entries.size());
        msg += wxT("  \u00b7  ");
        msg += wxString::Format("%d feeds", (int)app_->feeds.size());
        msg += wxT("  \u00b7  last fetch: ");
        msg += last;
    }
    SetStatusText(msg);
}

bool MainFrame::pane_shown(const char *name) const
{
    // GetPane is logically const here, but the wxAUI API isn't const-correct.
    auto &info = const_cast<wxAuiManager &>(mgr_).GetPane(name);
    return info.IsOk() && info.IsShown();
}

void MainFrame::update_menu_checks()
{
    auto *mbar = GetMenuBar();
    if (!mbar) return;
    mbar->Check(menu_feeds_id_,     pane_shown("feeds"));
    mbar->Check(menu_preview_id_,   pane_shown("entry_detail"));
    mbar->Check(menu_log_id_,       pane_shown("log"));
    mbar->Check(menu_downloads_id_, pane_shown("downloads"));
    mbar->Check(menu_activity_id_,  pane_shown("activity"));
}

void MainFrame::toggle_pane(const char *name)
{
    auto &info = mgr_.GetPane(name);
    if (!info.IsOk()) return;
    info.Show(!info.IsShown());
    mgr_.Update();
    update_menu_checks();
    if (info.IsShown()) {
        if (std::string(name) == "log" && log_) log_->refresh();
        else if (std::string(name) == "downloads" && downloads_)
            downloads_->refresh();
        else if (std::string(name) == "feeds" && feeds_)
            feeds_->refresh();
        else if (std::string(name) == "activity" && activity_)
            activity_->refresh();
        else if (std::string(name) == "entry_detail" && detail_) {
            // Preview-pane render sites elsewhere are gated on
            // pane_shown so they're no-ops while hidden; the pane
            // reopening is the trigger to catch up with whatever's
            // currently selected.
            long p = list_ ? list_->primary() : -1;
            if (p >= 0 && (size_t)p < app_->entries.size())
                show_preview(&app_->entries[(size_t)p]);
            else
                show_preview(nullptr);
            if (preview_images_stale_) detail_->relayout();
            preview_images_stale_ = false;
        }
    }
}

void MainFrame::apply_filter(const std::string &text)
{
    filter_->ChangeValue(wxString::FromUTF8(text));
    app_->current_filter = filter_parse(text);
    requery();
    update_status();
    if (feeds_) feeds_->sync_selection();
    // The filter didn't get focus (we're driving it programmatically),
    // so the KILL_FOCUS handler won't fire — persist explicitly here.
    db_save_ui_state(app_, "filter", text.c_str());
}

void MainFrame::set_filter_to_feed(const std::string &feed_url)
{
    // Swap only the feed term: narrowing "@6-months-ago +unread" to
    // one feed should still mean recent unread entries of that feed,
    // not its whole history. Multiple = terms OR together, so the old
    // ones must go rather than accumulate. An empty result is left
    // empty, i.e. every entry: that is literally what the user's
    // filter minus its feed restriction asks for. A category term
    // goes too: the feed is the narrower pick, and keeping +news
    // while picking a feed from another category would match nothing.
    std::string token =
        feed_url.empty() ? "" : "==" + filter_feed_term(feed_url);
    std::string cur = filter_->GetValue().utf8_string();
    std::string text = filter_replace_scope(
        cur, feeds_ ? feeds_->categories() : std::vector<std::string>{},
        token);
    // A double-click selects and then activates the same row; the
    // second pass would requery for nothing.
    if (text == cur) return;
    apply_filter(text);
}

void MainFrame::set_filter_to_category(const std::string &tag)
{
    std::string cur = filter_->GetValue().utf8_string();
    std::string text = filter_replace_scope(
        cur, feeds_ ? feeds_->categories() : std::vector<std::string>{},
        "+" + tag);
    if (text == cur) return;
    apply_filter(text);
}

// ---- Event handlers ------------------------------------------------

void MainFrame::on_wake(wxThreadEvent &)
{
    // While a backlog is waiting on fetch_resume_timer_, leave it to
    // the timer. Draining logs a line per result, and each line
    // queues another wake, which wx would dispatch before any native
    // input: draining here too would chain slice after slice and
    // defeat the time budget.
    if (!fetch_resume_timer_.IsRunning())
        drain_fetch_results();
    // Drain the inline-image inbox: worker threads push downloaded
    // bytes, we write them to the cache table, and if any of them is
    // waiting in the shown entry, re-render the preview pane so the
    // new data: URIs replace the placeholders. Each render decodes
    // every image on the page, so re-rendering for other entries'
    // stragglers made image-heavy entries quadratic. The timer is not
    // restarted while pending, so a steady trickle of arrivals still
    // renders a few times a second rather than never. With the pane
    // hidden, toggle_pane re-renders on reopen.
    std::vector<std::string> landed;
    image_cache_process_results(app_, &landed);
    if (detail_ && std::any_of(landed.begin(), landed.end(),
                               [this](const std::string &url) {
                                   return detail_->waits_on(url);
                               })) {
        if (!pane_shown("entry_detail"))
            preview_images_stale_ = true;
        else if (!image_relayout_timer_.IsRunning())
            image_relayout_timer_.StartOnce(150);
    }
    // Note: log persistence is intentionally NOT drained here.
    // on_wake fires very often (per fetch result, per image
    // download, per download tick) and a synchronous SQLite
    // commit per wake would freeze the UI on a fetch storm. A
    // dedicated 5-second timer handles drain instead; on_close
    // does a final drain so a clean exit doesn't lose entries.
    update_status_background();
    download_tick(app_);
    if (pane_shown("log")       && log_)       log_->refresh();
    if (pane_shown("downloads") && downloads_) downloads_->refresh();
}

void MainFrame::drain_fetch_results()
{
    // True when a drained result changed something visible (entries
    // stored or rewritten, a feed title or redirect target) and at
    // the end of a batch; 304s and errors alone don't count. The
    // refresh costs a full listing query plus the Feeds panel's
    // grouped queries, too much to run per result, so results only
    // mark it due; the timer is not restarted while pending, so
    // arrivals still show up steadily during a long fetch.
    if (fetch_process_results(app_)) {
        fetch_dirty_ = true;
        if (!fetch_refresh_timer_.IsRunning())
            fetch_refresh_timer_.StartOnce(500);
    }
    if (fetch_results_pending(app_) && !fetch_resume_timer_.IsRunning())
        fetch_resume_timer_.StartOnce(1);
}

void MainFrame::fetch_refresh()
{
    if (!fetch_dirty_ || popup_depth_ > 0) return;  // see end_popup
    // A backlog means the UI thread is already behind; a requery now
    // would only slow the drain. Refresh once it has caught up.
    if (fetch_results_pending(app_)) {
        fetch_refresh_timer_.StartOnce(500);
        return;
    }
    // While the user reads in the preview, the entry they opened was
    // just marked read, and under a +unread filter the requery would
    // drop it and swap the article out from under them. Hold the
    // refresh until focus leaves the reader. FindFocus is null while
    // another app is active (a link opened in the browser, Alt-Tab),
    // and focus returns to the same window on reactivation, so then
    // the last child focus the frame saw decides.
    wxWindow *focus = wxWindow::FindFocus();
    bool reading = !focus && reader_focused_;
    for (wxWindow *w = focus; w; w = w->GetParent())
        if (w == detail_) reading = true;
    if (reading) {
        fetch_refresh_timer_.StartOnce(500);
        return;
    }
    fetch_dirty_ = false;
    requery(0, /*keep_view=*/true);
    // Feed titles may have been filled in. Hidden panes catch up in
    // toggle_pane.
    if (pane_shown("feeds") && feeds_) feeds_->refresh();
    // Activity's DB query is the only one of the bottom panes that
    // touches real storage, so it waits for a fetch refresh, which
    // means new or changed entries, rather than running on every
    // wake.
    if (pane_shown("activity") && activity_) activity_->refresh();
    update_status_background();
}

void MainFrame::end_popup()
{
    if (--popup_depth_ == 0 && fetch_dirty_
        && !fetch_refresh_timer_.IsRunning())
        fetch_refresh_timer_.StartOnce(500);
}

void MainFrame::on_filter_text(wxCommandEvent &)
{
    // Restart the debounce window on every edit. See commit_filter.
    filter_debounce_.StartOnce(180);
}

void MainFrame::commit_filter(bool capped)
{
    std::string text = filter_->GetValue().utf8_string();
    app_->current_filter = filter_parse(text);
    requery(capped ? list_->desired_row_count() : 0);
    update_status();
    if (feeds_) feeds_->sync_selection();
}

void MainFrame::on_fetch_all(wxCommandEvent &)
{
    fetch_all(app_);
    update_status();
}

void MainFrame::on_reload_config(wxCommandEvent &)
{
    // Re-parse the config file and rebuild subscription-derived state
    // in place — same effect as quit+relaunch, minus the UI state
    // (window geometry, AUI layout, current filter) which stays put.
    // Feed metadata (etag, last_modified, last_update) survives
    // because config_reload re-hydrates it from the DB.
    elfeed_log(app_, LOG_INFO, "reloading config from %s",
               app_->config_path.c_str());
    config_reload(app_);
    sticky_status_.clear();

    // The subscription list, feed titles, and autotags may all have
    // changed. Refresh the feeds panel, re-run the query so the entry
    // list picks up new `feed_title` values (used by = / ~ filters),
    // and update the status bar entry count.
    if (feeds_) feeds_->refresh();
    requery();
    update_status();
}

void MainFrame::on_edit_config(wxCommandEvent &)
{
    wxString p = wxString::FromUTF8(app_->config_path);

    // Missing when --config names a path not yet created, or the
    // user deleted the seeded one. Re-seed rather than hand the
    // editor a nonexistent path, which some editors refuse outright.
    if (!wxFileName::FileExists(p)) {
        wxFileName::Mkdir(wxFileName(p).GetPath(), wxS_DIR_DEFAULT,
                          wxPATH_MKDIR_FULL);
        if (!config_write_sample(app_->config_path)) {
            flash_status(wxString::Format("Could not create %s", p));
            return;
        }
    }

    // The file is plain "config" with no extension, so the usual
    // open-with-default-app route has nothing to dispatch on: macOS
    // and Windows both pick something odd or prompt. Ask for a text
    // editor explicitly where the platform can. argv forms sidestep
    // shell quoting of the path entirely.
    bool ok;
#if defined(__WXMAC__)
    // `open -t` is the user's default text editor (TextEdit unless
    // they've changed the public.plain-text handler).
    wxScopedCharBuffer path8 = p.utf8_str();
    const char *argv[] = {"/usr/bin/open", "-t", path8.data(), nullptr};
    ok = wxExecute(argv, wxEXEC_ASYNC) != 0;
#elif defined(__WXMSW__)
    // An extensionless file has no "edit" verb association, so
    // ShellExecute would only fail its way to Notepad anyway. Spell
    // out System32: CreateProcess resolves a bare name against the
    // exe's directory and then the current directory first, so a
    // notepad.exe planted in either would run instead.
    wchar_t sysdir[MAX_PATH];
    UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
    wxString notepad = n > 0 && n < MAX_PATH
                           ? wxString(sysdir, n) + L"\\notepad.exe"
                           : wxString(L"notepad.exe");
    const wchar_t *argv[] = {notepad.wc_str(), p.wc_str(), nullptr};
    ok = wxExecute(argv, wxEXEC_ASYNC) != 0;
#else
    // xdg-open sniffs content, so text/plain lands in an editor.
    ok = wxLaunchDefaultApplication(p);
#endif
    if (!ok) {
        flash_status(wxString::Format("Could not open %s", p));
        return;
    }
    // Not flash_status: its 2 s timer runs out while focus is in the
    // editor, and this hint is the only pointer to Reload Config.
#ifdef __WXOSX__
    sticky_status_ = "Editing config; Reload Config (Cmd+Shift+R) to apply";
#else
    sticky_status_ = "Editing config; Reload Config (Ctrl+Shift+R) to apply";
#endif
    // A flash still pending would otherwise hold off background
    // updates for its remainder; the sticky text replaces it now.
    flash_timer_.Stop();
    flashing_ = false;
    update_status();
}

void MainFrame::on_show_config(wxCommandEvent &)
{
    if (!wxFileName::FileExists(wxString::FromUTF8(app_->config_path))) {
        flash_status("Config file does not exist yet; use Edit Config");
        return;
    }
    reveal_in_file_manager(app_->config_path);
}

// Why `url` can't be subscribed as typed, or nullptr if it can. The
// URL becomes a line of a line-oriented config file, so anything the
// parser would split or reinterpret must be refused: whitespace ends
// the token and a newline would start a new directive. Non-ASCII is
// refused too, so the file holds the percent-encoded form a request
// line needs; pasted URLs are percent-encoded already.
static const char *subscribe_url_error(const std::string &url)
{
    for (unsigned char c : url)
        if (c <= ' ' || c >= 0x7f)
            return "The URL must not contain spaces, control characters, "
                   "or non-ASCII characters (percent-encode them).";
    std::string scheme = url.substr(0, url.find("://"));
    for (auto &c : scheme) c = (char)std::tolower((unsigned char)c);
    if (url.find("://") == std::string::npos ||
        (scheme != "http" && scheme != "https"))
        return "The URL must start with http:// or https://.";
    return nullptr;
}

void MainFrame::on_subscribe(wxCommandEvent &)
{
    // Unlike Download URL, only prefill a URL we'd accept: a wrong
    // guess here becomes a config line if the user just hits Enter.
    wxString initial;
    if (wxTheClipboard->Open()) {
        if (wxTheClipboard->IsSupported(wxDF_UNICODETEXT) ||
            wxTheClipboard->IsSupported(wxDF_TEXT)) {
            wxTextDataObject data;
            if (wxTheClipboard->GetData(data)) {
                wxString cb = data.GetText();
                cb.Trim(true).Trim(false);
                if (!subscribe_url_error(cb.utf8_string())) initial = cb;
            }
        }
        wxTheClipboard->Close();
    }

    wxTextEntryDialog dlg(
        this,
        wxT("Feed URL to append to the config file:"),
        wxT("Subscribe to Feed"),
        initial,
        wxOK | wxCANCEL);
    dlg.SetSize(FromDIP(wxSize(560, -1)));
    dlg.CentreOnParent();
    if (dlg.ShowModal() != wxID_OK) return;

    wxString wurl = dlg.GetValue();
    wurl.Trim(true).Trim(false);
    if (wurl.empty()) return;
    std::string url = wurl.utf8_string();
    if (const char *err = subscribe_url_error(url)) {
        wxMessageBox(err, wxT("Subscribe to Feed"),
                     wxOK | wxICON_WARNING, this);
        return;
    }
    // httplib only parses lower-case schemes; "HTTPS://host" would be
    // taken as a bare hostname and never fetch on POSIX. Lower case is
    // the canonical form anyway, which also makes the duplicate check
    // below catch "HTTPS://x" against an existing "https://x".
    for (size_t i = 0, n = url.find("://"); i < n; i++)
        url[i] = (char)std::tolower((unsigned char)url[i]);
    wurl = wxString::FromUTF8(url);

    // canonical_url too: subscribing to the address an existing feed
    // now redirects to would fetch the same entries twice, under a
    // second namespace when the hosts differ.
    for (auto &f : app_->feeds) {
        if (f.url == url || f.canonical_url == url) {
            flash_status(wxString::Format(
                "Already subscribed to %s", wxString::FromUTF8(f.url)));
            return;
        }
    }

    wxString p = wxString::FromUTF8(app_->config_path);
    if (!wxFileName::FileExists(p)) {
        wxFileName::Mkdir(wxFileName(p).GetPath(), wxS_DIR_DEFAULT,
                          wxPATH_MKDIR_FULL);
        if (!config_write_sample(app_->config_path)) {
            wxMessageBox(wxString::Format("Could not create %s", p),
                         wxT("Subscribe to Feed"),
                         wxOK | wxICON_ERROR, this);
            return;
        }
    }

    // Append only, never rewrite: the file is hand-maintained, and a
    // read-modify-write would race the user's editor and could lose
    // their formatting or unsaved-elsewhere edits. A URL line opens a
    // fresh stanza in config_load, so whatever stanza ends the file
    // keeps its directives. The new line must not be glued onto a
    // final line lacking its newline, and it copies the file's CRLF
    // convention so Notepad users don't end up with mixed endings.
    //
    // config_load reads through wxConvAuto, so a file Notepad saved as
    // UTF-16 or UTF-32 loads fine via its BOM. Bytes appended in UTF-8
    // there would decode as garbage, or with an odd byte count fail
    // the whole conversion and silently load zero lines. Match the
    // BOM's code unit width and byte order instead; the URL and the
    // separators are ASCII, so each byte is one code unit.
    bool appended;
    {
        wxLogNull no_log;  // wxFile reports failures as popups otherwise
        std::string prefix;
        std::string eol = "\n";
        wxFile in(p, wxFile::read);
        wxFileOffset len = in.IsOpened() ? in.Length() : 0;
        int unit = 1;
        bool big_endian = false;
        if (len >= 2) {
            unsigned char bom[4] = {1, 1, 1, 1};
            in.Read(bom, len >= 4 ? 4 : 2);
            if (bom[0] == 0xff && bom[1] == 0xfe && len >= 4 &&
                bom[2] == 0 && bom[3] == 0) {
                unit = 4;
            } else if (bom[0] == 0 && bom[1] == 0 && bom[2] == 0xfe &&
                       bom[3] == 0xff) {
                unit = 4;
                big_endian = true;
            } else if (bom[0] == 0xff && bom[1] == 0xfe) {
                unit = 2;
            } else if (bom[0] == 0xfe && bom[1] == 0xff) {
                unit = 2;
                big_endian = true;
            }
        }
        // Content beyond the BOM, in code units.
        wxFileOffset units = len / unit - (unit > 1 ? 1 : 0);
        if (units > 0) {
            unsigned tail[2] = {0, 0};
            int n = units >= 2 ? 2 : 1;
            unsigned char raw[8];
            in.Seek(-(wxFileOffset)(n * unit), wxFromEnd);
            if (in.Read(raw, (size_t)(n * unit)) == (ssize_t)(n * unit)) {
                for (int i = 0; i < n; i++) {
                    unsigned v = 0;
                    for (int b = 0; b < unit; b++) {
                        int k = big_endian ? b : unit - 1 - b;
                        v = v << 8 | raw[i * unit + k];
                    }
                    tail[2 - n + i] = v;
                }
                if (tail[0] == '\r' && tail[1] == '\n') eol = "\r\n";
                if (tail[1] != '\n') prefix = eol;
            }
            prefix += eol;  // blank separator line for readability
        }
        in.Close();
        std::string ascii = prefix + url + eol;
        std::string text;
        for (char c : ascii)
            for (int b = 0; b < unit; b++)
                text += (big_endian ? b == unit - 1 : b == 0) ? c : '\0';
        wxFile out(p, wxFile::write_append);
        appended = out.IsOpened() &&
                   out.Write(text.data(), text.size()) == text.size() &&
                   out.Close();
    }
    if (!appended) {
        wxMessageBox(wxString::Format("Could not append to %s", p),
                     wxT("Subscribe to Feed"), wxOK | wxICON_ERROR, this);
        return;
    }

    wxCommandEvent reload;
    on_reload_config(reload);

    bool found = false;
    for (auto &f : app_->feeds) found = found || f.url == url;
    if (!found) {
        // Written but not parsed back, e.g. the file is unreadable
        // or an encoding problem made wxTextFile drop it.
        wxMessageBox(wxString::Format(
                         "Appended %s to %s, but the reloaded config "
                         "does not list it.", wurl, p),
                     wxT("Subscribe to Feed"), wxOK | wxICON_WARNING, this);
        return;
    }

    // fetch_all rather than a single-feed fetch: there is no per-feed
    // entry point, and a partial batch would stamp last_fetch as if
    // every feed had been checked. Unchanged feeds cost a conditional
    // request each. A batch already in flight was queued before this
    // feed existed, so it waits for the next fetch.
    if (!app_->fetch_running.load()) {
        fetch_all(app_);
        update_status();
        flash_status(wxString::Format("Subscribed to %s", wurl));
    } else {
        flash_status(wxString::Format(
            "Subscribed to %s; it will be fetched on the next Fetch All",
            wurl));
    }
}

void MainFrame::on_apply_autotags(wxCommandEvent &)
{
    // An explicit command rather than part of Reload Config: applying
    // on every reload would put back tags the user deliberately
    // removed with `-`.
    //
    // Each pass joins every configured feed's entries, which takes a
    // noticeable moment on a large DB, so show the busy cursor.
    int64_t n;
    {
        wxBusyCursor busy;
        n = db_apply_autotags(app_, true);
    }
    if (n < 0) {
        flash_status("Apply Feed Tags failed; see Log");
        return;
    }
    if (n == 0) {
        flash_status("All entries already have their feeds' tags");
        return;
    }
    // Confirm because there's no undo: the added tags are
    // indistinguishable from ones the entries had all along.
    wxString msg = wxString::Format(
        "Add feed tags to %lld old %s?", (long long)n,
        n == 1 ? "entry" : "entries");
    if (wxMessageBox(msg, wxT("Apply Feed Tags to Old Entries"),
                     wxYES_NO | wxICON_QUESTION, this) != wxYES)
        return;

    // Recounted rather than reusing n: a fetch drained while the
    // dialog was up may have added or tagged entries.
    {
        wxBusyCursor busy;
        n = db_apply_autotags(app_, false);
    }
    if (n < 0) {
        // Rolled back, so the entries in memory still match the DB.
        flash_status("Apply Feed Tags failed; see Log");
        return;
    }
    // requery re-renders the preview, so its tag subtitle picks up
    // the new tags, and feed counts cover an autotag of `unread`.
    entries_changed();
    flash_status(wxString::Format(
        "Tagged %lld %s", (long long)n, n == 1 ? "entry" : "entries"));
}

void MainFrame::on_import_classic(wxCommandEvent &)
{
    // Defer the dialog until the menu event has fully unwound. On
    // macOS, opening a modal file dialog directly from inside a menu
    // command handler sometimes fails to show because the menu bar
    // dropdown is still closing; CallAfter runs the dialog at the
    // next idle tick, after the menu is fully dismissed.
    CallAfter([this] { do_import_classic(); });
}

void MainFrame::do_import_classic()
{
    // Only suggest ~/.elfeed as the default dir when it actually
    // exists — macOS's NSOpenPanel ignores (or errors on) a missing
    // default path. Fall back to the user's home directory otherwise.
    wxString default_dir = wxString::FromUTF8(user_home_dir() + "/.elfeed");
    if (!wxDirExists(default_dir))
        default_dir = wxString::FromUTF8(user_home_dir());

    wxFileDialog dlg(this,
                     "Select Classic Elfeed index file",
                     default_dir,
                     wxEmptyString,
                     "All files (*)|*",
                     wxFD_OPEN | wxFD_FILE_MUST_EXIST);
    if (dlg.ShowModal() != wxID_OK) return;

    std::string path = dlg.GetPath().utf8_string();
    ImportStats stats;
    {
        wxBusyInfo busy(wxT("Importing Classic Elfeed index…"), this);
        wxYield();  // give wxBusyInfo a chance to paint
        stats = import_classic_elfeed(app_, path);
    }

    if (!stats.error.empty()) {
        wxMessageBox(wxString::FromUTF8("Import failed: " + stats.error),
                     "Import Error", wxOK | wxICON_ERROR, this);
        return;
    }

    // Refresh the UI to show imported content. Reload the title map
    // first so imported feeds (which won't be in app->feeds) still
    // resolve to nice titles in the entry list / detail panel.
    db_load_feed_titles(app_);
    requery();
    if (feeds_) feeds_->refresh();
    // Import just dumped a year (or more) of entries into the DB —
    // the heatmap shape changes completely, so refresh if visible.
    if (pane_shown("activity") && activity_) activity_->refresh();
    update_status();

    // entries_imported counts entries that were already here, so say
    // how many of them only had tags merged; a re-import would
    // otherwise look like it added the whole index again.
    wxString msg = wxString::Format("Imported %d feeds and %d entries.",
                                    stats.feeds_imported,
                                    stats.entries_imported);
    if (stats.entries_existing > 0)
        msg += wxString::Format(
            "\n(%d were already in the database; their tags were merged.)",
            stats.entries_existing);
    if (stats.entries_skipped > 0)
        msg += wxString::Format(
            "\n(Skipped %d malformed or feedless entries.)",
            stats.entries_skipped);
    wxMessageBox(msg, "Import Complete", wxOK | wxICON_INFORMATION, this);
}

void MainFrame::on_reclaim_space(wxCommandEvent &)
{
    // Flush any coalesced-but-not-yet-written log entries first so
    // VACUUM's write lock doesn't fight the periodic drain timer.
    log_drain_to_db(app_);

    int64_t saved;
    {
        // VACUUM takes seconds on a mid-sized DB — show a modal
        // busy indicator so the user knows we're working, not
        // hung. Scope limits the indicator to the call.
        wxBusyInfo busy(wxT("Reclaiming disk space…"), this);
        // wxBusyInfo never runs the event loop, and on Wayland its
        // window gets no buffer until the loop handles the configure
        // and frame-clock paint, so without a yield VACUUM blocks
        // with nothing on screen. UI-category events only, with the
        // other windows disabled, so no input, menu command or on_wake
        // (a pending wx event) runs re-entrantly here. Timers are
        // GLib/CFRunLoop sources that GTK and macOS dispatch
        // unfiltered, so ours may fire, which is safe because no
        // transaction is open yet and each runs to completion.
        wxTheApp->SafeYieldFor(nullptr, wxEVT_CATEGORY_UI);
        saved = db_reclaim_space(app_);
    }

    if (saved > 0) {
        flash_status(wxString::Format(
            "Freed %s of disk space",
            wxFileName::GetHumanReadableSize(wxULongLong(saved))));
    } else if (saved < 0) {
        // Typically VACUUM's SQLITE_FULL on the very disk the user
        // is trying to free; db_reclaim_space logs the reason.
        flash_status(wxT("Could not compact the database; see the Log"));
    } else {
        flash_status(wxT("Database already compact"));
    }
}

void MainFrame::on_purge_unsubscribed(wxCommandEvent &)
{
    // Unsubscribing never deletes anything, so the history of every
    // feed ever read stays in the DB. Only feeds absent from the
    // config are safe targets: nothing will fetch them again, whereas
    // deleting entries a live feed still serves would bring them
    // back as new and unread on the next fetch.
    //
    // A missing or unreadable config at startup leaves no feeds at
    // all (a mistyped --config beside the real --db), and compared
    // against nothing, every entry in the database is unsubscribed.
    if (app_->feeds.empty()) {
        flash_status("No feeds in the config; nothing to compare against");
        return;
    }
    PurgeCounts n;
    bool ok;
    int64_t moved;
    {
        wxBusyCursor busy;
        // A fetch since startup may have moved entries to a feed's new
        // URL, which is what lets the rest of its history follow. Done
        // now, the old URL is empty, and the user isn't asked to
        // delete the history of a feed they still read.
        moved = db_reattach_redirected(app_);
        ok = db_purge_unsubscribed(app_, true, n);
    }
    if (moved > 0) {
        // Whatever the user answers below, the listing and the unread
        // counts must show the entries under their new feed.
        entries_changed();
    }
    if (!ok) {
        flash_status("Purge failed; see Log");
        return;
    }
    if (n.entries == 0 && n.feeds == 0) {
        flash_status("Every feed in the database is in the config");
        return;
    }

    wxString msg = wxString::Format(
        "Delete %lld %s and %lld %s no longer in the config?",
        (long long)n.entries, n.entries == 1 ? "entry" : "entries",
        (long long)n.feeds, n.feeds == 1 ? "feed" : "feeds");
    // A tag the user added, starred above all, is the one thing in
    // the doomed entries they can't get back from anywhere. Tags a
    // dead feed's config or a classic import left look the same to
    // the DB, so the most common are named for the user to judge.
    if (n.tagged > 0) {
        msg += wxString::Format(
            "\n\n%lld of them %s tags besides unread and the config's: ",
            (long long)n.tagged, n.tagged == 1 ? "has" : "have");
        const size_t shown = 5;
        for (size_t i = 0; i < n.tags.size() && i < shown; i++) {
            if (i) msg += ", ";
            msg += wxString::FromUTF8(n.tags[i]);
        }
        if (n.tags.size() > shown)
            msg += wxString::Format(wxT(" … and %lld more"),
                                    (long long)(n.tags.size() - shown));
    }
    // A feed the user still reads can hide behind an old URL that
    // nothing ties to the new one: a feed that moved without a
    // redirect, and whose new URL shares no entries with it. Naming
    // the largest lets the user spot that before it is gone. Only a
    // few, since a classic import can bring hundreds and the message
    // box doesn't scroll.
    if (!n.by_feed.empty()) {
        const size_t shown = 8;
        msg += wxT("\n\nLargest:");
        for (size_t i = 0; i < n.by_feed.size() && i < shown; i++) {
            auto &[url, count] = n.by_feed[i];
            auto t = app_->feed_titles.find(url);
            msg += wxString::Format(wxT("\n%lld — "), (long long)count);
            msg += wxString::FromUTF8(
                t != app_->feed_titles.end() ? t->second : url);
        }
        if (n.by_feed.size() > shown)
            msg += wxString::Format(wxT("\n… and %lld more"),
                                    (long long)(n.by_feed.size() - shown));
    }
    msg += wxT("\n\nThis cannot be undone.");
    wxRichMessageDialog dlg(this, msg, wxT("Purge Unsubscribed Feeds"),
                            wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
    dlg.SetYesNoLabels(wxT("Purge"), wxT("Cancel"));
    // Deleting rows only parks their pages on SQLite's freelist for
    // later inserts; the file shrinks only through the VACUUM that
    // Reclaim Disk Space runs, which is why the user is purging.
    dlg.ShowCheckBox(wxT("Reclaim disk space afterwards"), true);
    if (dlg.ShowModal() != wxID_YES)
        return;
    bool reclaim = dlg.IsCheckBoxChecked();

    // Drained first for the same reason as on_reclaim_space.
    log_drain_to_db(app_);
    int64_t saved = 0;
    {
        // Deleting a hundred thousand entries and their index
        // documents takes seconds, and VACUUM more. See
        // on_reclaim_space for why the yield is safe.
        wxBusyInfo busy(wxT("Purging unsubscribed feeds…"), this);
        wxTheApp->SafeYieldFor(nullptr, wxEVT_CATEGORY_UI);
        // Recounted rather than reusing n: a fetch drained while the
        // dialog was up may have moved entries.
        ok = db_purge_unsubscribed(app_, false, n);
        if (ok && reclaim)
            saved = db_reclaim_space(app_);
    }
    if (!ok) {
        // Rolled back, so the entries in memory still match the DB.
        flash_status("Purge failed; see Log");
        return;
    }
    elfeed_log(app_, LOG_INFO,
               "Purged %lld entries and %lld feeds no longer in the config",
               (long long)n.entries, (long long)n.feeds);

    // The listing may hold purged entries, and the preview may show
    // one; requery drops both.
    db_load_feed_titles(app_);
    entries_changed();

    wxString status = wxString::Format(
        "Purged %lld %s from %lld %s", (long long)n.entries,
        n.entries == 1 ? "entry" : "entries", (long long)n.feeds,
        n.feeds == 1 ? "feed" : "feeds");
    if (saved > 0)
        status += wxString::Format(
            ", freed %s",
            wxFileName::GetHumanReadableSize(wxULongLong(saved)));
    else if (saved < 0)
        status += wxT("; could not compact the database, see the Log");
    flash_status(status);
}

void MainFrame::on_toggle_feeds(wxCommandEvent &)     { toggle_pane("feeds"); }
void MainFrame::on_toggle_preview(wxCommandEvent &)   { toggle_pane("entry_detail"); }
void MainFrame::on_toggle_log(wxCommandEvent &)       { toggle_pane("log"); }
void MainFrame::on_toggle_downloads(wxCommandEvent &) { toggle_pane("downloads"); }
void MainFrame::on_toggle_activity(wxCommandEvent &)  { toggle_pane("activity"); }

void MainFrame::on_reset_layout(wxCommandEvent &)
{
    // Reset every "layout" concern: AUI perspective, per-panel
    // column widths/visibility, per-panel sort state. Current
    // working state (filter, selection, window geometry) is
    // deliberately preserved — those aren't layout per se.
    if (!default_perspective_.empty()) {
        mgr_.LoadPerspective(default_perspective_, false);
        // The snapshotted perspective carries the original MinSize
        // values; loosen them again so resizing stays free after a
        // reset. (Same reason loosen_pane_min_sizes runs after
        // every LoadPerspective on startup.)
        loosen_pane_min_sizes();
        mgr_.Update();
        db_save_ui_state(app_, "layout",
                         default_perspective_.utf8_string().c_str());
    }
    // Each panel reset rebuilds its columns with ClearColumns, which
    // on macOS replaces the native view: the window loses its first
    // responder and the entry list its selection, as in set_zoom.
    // Put the primary row back before requery, which re-homes it by
    // entry id; afterwards the old row index means nothing.
    wxWindow *focus = wxWindow::FindFocus();
    long cur = list_ ? list_->primary() : -1;
    if (feeds_)     feeds_->reset_layout();
    if (log_)       log_->reset_layout();
    if (downloads_) downloads_->reset_layout();
    if (list_) {
        restoring_selection_ = true;
        list_->reset_layout();
        if (cur >= 0 && list_->primary() != cur)
            list_->select_only(cur);
        restoring_selection_ = false;
        // Re-run the query so entries come back in SQL order (date
        // DESC) rather than whatever the previous sort produced.
        requery();
        update_status();
    }
    // The default perspective can show a preview pane the user had
    // closed. requery brought it to the current entry, but if that is
    // the entry it showed before, images that landed while it was
    // hidden need a render of their own, as in toggle_pane.
    if (preview_images_stale_ && detail_ && pane_shown("entry_detail")) {
        detail_->relayout();
        preview_images_stale_ = false;
    }
    if (focus && wxWindow::FindFocus() != focus) focus->SetFocus();
    update_menu_checks();
}

void MainFrame::set_zoom(int level)
{
    level = std::clamp(level, kZoomMin, kZoomMax);
    if (level != zoom_level_) {
        zoom_level_ = level;
        double scale = zoom_scale(level);
        // On macOS the entry list's column rebuild leaves no window
        // focused, so after Cmd+= every key but a menu accelerator
        // went nowhere, j/k included, until the user clicked.
        wxWindow *focus = wxWindow::FindFocus();
        // The rebuild reselects the same rows; on macOS that echoes
        // as a selection change, which would end visual mode.
        restoring_selection_ = true;
        list_->set_zoom(scale);
        restoring_selection_ = false;
        detail_->set_zoom(scale);
        if (focus && wxWindow::FindFocus() != focus) focus->SetFocus();
        db_save_ui_state(app_, "zoom", std::to_string(level).c_str());
    }
    // Flash even at a clamp, so a press that changes nothing still
    // says why.
    flash_status(wxString::Format("Zoom %d%%", 100 + level * 10));
}

void MainFrame::on_about(wxCommandEvent &)
{
    // Custom dialog instead of wxAboutBox. The generic wxAboutDialog
    // wraps the license in a wxCollapsiblePane whose expansion path
    // does top->SetClientSize(sizer->ComputeFittingClientSize(top)),
    // and the static text inside that pane is created with a Wrap()
    // hint of wxGetDisplaySize().x / 3. On a wide macOS display
    // that's ~1700px and the dialog blows up to that size on expand.
    // Owning the layout here sidesteps both issues.
    wxDialog dlg(this, wxID_ANY, "About Elfeed2",
                 wxDefaultPosition, wxDefaultSize,
                 wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);

    auto *outer = new wxBoxSizer(wxVERTICAL);
    int pad = dlg.FromDIP(10);

    // Heading: Elfeed2 (large, bold) + version (subdued).
    auto *name = new wxStaticText(&dlg, wxID_ANY, "Elfeed2");
    {
        wxFont f = name->GetFont();
        f.SetPointSize(f.GetPointSize() + 6);
        f.MakeBold();
        name->SetFont(f);
    }
    outer->Add(name, 0, wxALIGN_CENTRE | wxTOP, pad);

    auto *ver = new wxStaticText(&dlg, wxID_ANY,
                                 wxString("Version " ELFEED_VERSION));
    outer->Add(ver, 0, wxALIGN_CENTRE | wxTOP, dlg.FromDIP(2));

    auto *desc = new wxStaticText(&dlg, wxID_ANY,
        wxT("A standalone feed reader, successor to Emacs Elfeed."));
    outer->Add(desc, 0, wxALIGN_CENTRE | wxTOP, pad);

    // Clickable project URL.
    auto *link = new wxHyperlinkCtrl(&dlg, wxID_ANY,
        "github.com/skeeto/elfeed2",
        "https://github.com/skeeto/elfeed2");
    outer->Add(link, 0, wxALIGN_CENTRE | wxTOP, pad);

    auto *copyright = new wxStaticText(&dlg, wxID_ANY,
        wxT("Public Domain (Unlicense)"));
    outer->Add(copyright, 0, wxALIGN_CENTRE | wxTOP, dlg.FromDIP(4));

    // An OpenSSL build is a DEPS=LOCAL build linking the distro's
    // libraries, so nothing in the list is bundled there.
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    auto *deps_label = new wxStaticText(&dlg, wxID_ANY,
                                        wxT("Components:"));
#else
    auto *deps_label = new wxStaticText(&dlg, wxID_ANY,
                                        wxT("Bundled components:"));
#endif
    outer->Add(deps_label, 0, wxLEFT | wxRIGHT | wxTOP, pad);

    // wxTextCtrl multi-line so the deps list scrolls inside the
    // dialog instead of pushing the dialog's outer size to fit.
    // Read-only; users can still select / copy. Versions come from
    // the headers (and SQLite's runtime) where they're exposed, so a
    // DEPS=LOCAL build reports what it actually uses; the remaining
    // literals track the FetchContent pins in cmake/Fetch*.cmake.
    // Windows talks HTTP through WinHTTP and links neither
    // cpp-httplib nor a TLS library.
    wxString deps_text;
    auto dep = [&](const wxString &name, const char *license) {
        deps_text += wxString::Format("  %-24s%s\n", name, license);
    };
    dep(wxString::Format("wxWidgets %d.%d.%d", wxMAJOR_VERSION,
                         wxMINOR_VERSION, wxRELEASE_NUMBER),
        "wxWindows Library Licence");
#if defined(CPPHTTPLIB_MBEDTLS_SUPPORT)
    dep("cpp-httplib 0.43.0", "MIT");
    dep(wxString("mbedTLS ") + MBEDTLS_VERSION_STRING,
        "Apache License 2.0");
#elif defined(CPPHTTPLIB_OPENSSL_SUPPORT)
    dep("cpp-httplib", "MIT");
    dep("OpenSSL", "Apache License 2.0");
#endif
    dep(wxString::Format("pugixml %d.%d", PUGIXML_VERSION / 1000,
                         PUGIXML_VERSION % 1000 / 10),
        "MIT");
    dep(wxString("SQLite ") + sqlite3_libversion(), "Public Domain");
    auto *deps = new wxTextCtrl(&dlg, wxID_ANY, deps_text,
        wxDefaultPosition, dlg.FromDIP(wxSize(420, 120)),
        wxTE_MULTILINE | wxTE_READONLY | wxTE_DONTWRAP);
    // Monospace face so the columns of name + license align.
    {
        wxFont mono(wxFontInfo(deps->GetFont().GetPointSize())
                        .Family(wxFONTFAMILY_TELETYPE));
        deps->SetFont(mono);
    }
    outer->Add(deps, 1, wxEXPAND | wxLEFT | wxRIGHT, pad);

    auto *btns = dlg.CreateButtonSizer(wxOK);
    outer->Add(btns, 0, wxEXPAND | wxALL, pad);

    dlg.SetSizerAndFit(outer);
    dlg.SetMinSize(dlg.GetSize());
    dlg.CentreOnParent();
    dlg.ShowModal();
}

void MainFrame::on_quit(wxCommandEvent &)
{
    Close(false);
}

void MainFrame::on_frame_move_size(wxEvent &e)
{
    // Track the last non-maximized / non-iconized rect so we can
    // persist it at close time. Also allow wx to process the event
    // normally (Skip()) — this is just a sniffer.
    if (!IsMaximized() && !IsIconized())
        normal_rect_ = wxRect(GetPosition(), GetSize());
    e.Skip();
}

void MainFrame::write_layout_state()
{
    // Save the AUI perspective (covers pane positions).
    wxString persp = mgr_.SavePerspective();
    db_save_ui_state(app_, "layout", persp.utf8_string().c_str());

    // Save the outer-frame geometry. When maximized we still record
    // the last non-maximized rect (tracked by on_frame_move_size) so
    // un-maximize next run gives the user the same window they had.
    bool maxi = IsMaximized();
    char buf[64];
    snprintf(buf, sizeof(buf), "%d %d %d %d %d",
             normal_rect_.x, normal_rect_.y,
             normal_rect_.width, normal_rect_.height,
             maxi ? 1 : 0);
    db_save_ui_state(app_, "geometry", buf);
}

// The ui_state rows save_layout_state may write, as one comparable
// string.
static std::string layout_snapshot(sqlite3 *db)
{
    std::string out;
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db,
                           "SELECT key, value FROM ui_state"
                           " WHERE key IN ('layout', 'geometry')"
                           " OR key LIKE 'cols.%' ORDER BY key",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        for (int i = 0; i < 2; i++) {
            auto *t = (const char *)sqlite3_column_text(stmt, i);
            out += t ? t : "";
            out += '\0';
        }
    }
    sqlite3_finalize(stmt);
    return out;
}

void MainFrame::save_layout_state()
{
    sqlite3 *db = app_->db;
    // A modal loop (an import's wxYield, a dialog) can run this timer
    // while the UI thread has a transaction open; joining it would
    // end someone else's work. The next tick catches up.
    if (!db || !sqlite3_get_autocommit(db)) return;

    // Write everything in a transaction, compare, and roll back when
    // nothing changed: the upserts would otherwise commit (and fsync)
    // every tick. Hidden panes' columns can't have been dragged, and
    // on GTK a never-shown column reports width 0, so leave those to
    // on_close.
    //
    // A visible column reading width 0 is a GTK column rebuilt (zoom,
    // Reset Layout) and not yet allocated, never a user's choice, so
    // skip the tick. Ask the controls rather than the saved strings:
    // those store a stretched last column as 0 ("default") on purpose.
    bool feeds_on = feeds_ && pane_shown("feeds");
    bool log_on = log_ && pane_shown("log");
    bool downloads_on = downloads_ && pane_shown("downloads");
    if (!dataview_columns_allocated(list_) ||
        (feeds_on && !dataview_columns_allocated(feeds_)) ||
        (log_on && !dataview_columns_allocated(log_)) ||
        (downloads_on && !dataview_columns_allocated(downloads_)))
        return;

    std::string before = layout_snapshot(db);
    if (sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK)
        return;
    if (list_) list_->save_columns();
    if (feeds_on) feeds_->save_columns();
    if (log_on) log_->save_columns();
    if (downloads_on) downloads_->save_columns();
    write_layout_state();
    bool changed = layout_snapshot(db) != before;
    sqlite3_exec(db, changed ? "COMMIT" : "ROLLBACK", nullptr, nullptr,
                 nullptr);
}

void MainFrame::on_close(wxCloseEvent &)
{
    // Persist per-panel column widths/visibility before the panels die.
    if (list_)      list_->save_columns();
    if (feeds_)     feeds_->save_columns();
    if (log_)       log_->save_columns();
    if (downloads_) downloads_->save_columns();

    // Filter text: the KILL_FOCUS handler covers typed edits, but if
    // the filter still has focus at quit-time the blur doesn't fire.
    if (filter_) {
        db_save_ui_state(app_, "filter",
                         filter_->GetValue().utf8_string().c_str());
    }

    write_layout_state();

    // Final log drain so any unsaved entries from this session
    // make it to the DB. The 5-second drain timer can lag the
    // last few seconds of activity by definition.
    log_drain_to_db(app_);

    // Destroy() defers the deletion, and these would otherwise run
    // requeries and renders on a frame that is going away.
    image_relayout_timer_.Stop();
    fetch_refresh_timer_.Stop();
    fetch_resume_timer_.Stop();
    layout_save_timer_.Stop();
    feed_counts_timer_.Stop();
    closed_ = true;

    mgr_.UnInit();
    Destroy();
}

void MainFrame::on_pane_close(wxAuiManagerEvent &e)
{
    // wxAUI is closing a pane via its X button. The pane's IsShown()
    // flag doesn't reliably flip until after this event returns AND
    // wxAUI's internal Update() runs, so polling it (even via
    // CallAfter) can read stale state. Instead, read GetPane() to
    // learn which pane is closing and uncheck its menu directly —
    // we know the state unconditionally at this point.
    wxAuiPaneInfo *pane = e.GetPane();
    auto *mbar = GetMenuBar();
    if (pane && mbar) {
        wxString name = pane->name;
        if      (name == "feeds")        mbar->Check(menu_feeds_id_,     false);
        else if (name == "entry_detail") mbar->Check(menu_preview_id_,   false);
        else if (name == "log")          mbar->Check(menu_log_id_,       false);
        else if (name == "downloads")    mbar->Check(menu_downloads_id_, false);
        else if (name == "activity")     mbar->Check(menu_activity_id_,  false);
    }
    e.Skip();
}

void MainFrame::on_list_selected(wxDataViewEvent &)
{
    if (restoring_selection_) return;
    // A click, Shift+click or native paging key collapsed or replaced
    // the visual range on screen. Leaving the anchor set would make
    // the next j/k select everything from that old anchor, so the
    // mode ends here. Our own range updates set restoring_selection_
    // so macOS's echo of each programmatic Select doesn't count.
    visual_anchor_ = -1;
    // wxDataViewCtrl's SELECTION_CHANGED event fires natively when
    // the user clicks a row or moves with arrow keys — also (by
    // accident, really) when programmatic Select() runs on macOS.
    // It does NOT fire for programmatic Select() on Windows or
    // Linux, so move_selection / go_to call sync_preview()
    // themselves to cover j/k and friends. EntryDetail::show_entry
    // guards against the resulting same-entry double-call.
    sync_preview();
}

void MainFrame::sync_preview()
{
    // Only render when the preview pane is actually visible.
    // Navigating entries with the pane hidden (the "headline
    // scan" pattern) otherwise ran a full DB detail-load + HTML
    // build + image-cache pass on every j/k, none of which the
    // user could see. When the pane opens, toggle_pane does a
    // one-shot show_entry on the current selection.
    if (!pane_shown("entry_detail")) return;
    long p = list_->primary();
    if (p >= 0 && (size_t)p < app_->entries.size())
        show_preview(&app_->entries[(size_t)p]);
}

bool MainFrame::show_preview(const Entry *e)
{
    // A fresh render reads the image cache as it is now, so nothing
    // that landed while the pane was hidden is left to catch up on.
    if (!e) {
        preview_shown_ = false;
        preview_images_stale_ = false;
        detail_->show_entry(nullptr);
        return false;
    }
    bool same = preview_shown_ && preview_entry_.namespace_ == e->namespace_
                && preview_entry_.id == e->id;
    if (same) {
        // show_entry returns early for the entry already on display,
        // so a requery that changed its tags (Mark All as Read, Apply
        // Feed Tags) must repaint the subtitle itself.
        if (preview_entry_.tags != e->tags) {
            preview_entry_.tags = e->tags;
            detail_->refresh_tags(preview_entry_);
        }
        return false;
    }
    preview_entry_ = *e;
    preview_shown_ = true;
    preview_images_stale_ = false;
    detail_->show_entry(&preview_entry_);
    return true;
}

void MainFrame::preview_tags_changed(const Entry &e)
{
    if (!preview_shown_ || preview_entry_.namespace_ != e.namespace_
        || preview_entry_.id != e.id)
        return;
    preview_entry_.tags = e.tags;
    if (detail_) detail_->refresh_tags(preview_entry_);
}

static bool strip_unread(Entry &e, Elfeed *app);

void MainFrame::on_list_activated(wxDataViewEvent &event)
{
    // wxEVT_DATAVIEW_ITEM_ACTIVATED fires on Enter or double-click.
    // Both gestures mean "commit to reading this one", so like
    // classic Elfeed's RET it marks the entry read, while plain
    // selection (j/k, arrows, single click) still leaves it alone.
    // Only the activated row, even inside a multi-selection, and the
    // cursor stays put, unlike r: the user is about to read it.
    long row = list_->row_of(event.GetItem());
    if (row >= 0 && (size_t)row < app_->entries.size()) {
        Entry &e = app_->entries[(size_t)row];
        if (!strip_unread(e, app_)) tags_not_saved();
        list_->refresh_row(row);
        preview_tags_changed(e);
        update_status();
        refresh_feed_counts_soon();
    }

    // Move keyboard focus into the preview pane so the reader-mode
    // bindings (q/Escape, n/p, b/y/d/u) take over. With the pane
    // hidden there is nothing to read in, and an invisible reader
    // would swallow j/k, so focus stays in the listing.
    if (detail_ && pane_shown("entry_detail")) detail_->focus_body();
}

void MainFrame::on_list_context_menu(wxDataViewEvent &event)
{
    // Right-click on empty space (no row): nothing to act on.
    wxDataViewItem item = event.GetItem();
    if (!item.IsOk()) return;

    // If the user right-clicks a row outside the current selection,
    // make that the selection — same pattern FeedsPanel uses.
    // Otherwise the menu would dispatch against whatever the user
    // had selected before, which is rarely what they meant. Also
    // refresh the preview pane: programmatic Select doesn't fire
    // wxEVT_DATAVIEW_SELECTION_CHANGED, so on_list_selected won't
    // run for us.
    if (!list_->IsSelected(item)) {
        visual_anchor_ = -1;
        list_->UnselectAll();
        list_->Select(item);
        list_->SetCurrentItem(item);
        long p = list_->primary();
        if (p >= 0 && (size_t)p < app_->entries.size()
            && pane_shown("entry_detail"))
            show_preview(&app_->entries[(size_t)p]);
    }

    enum {
        ID_Browser = wxID_HIGHEST + 1,
        ID_CopyLink,
        ID_MarkRead,
        ID_MarkUnread,
        ID_Download,
        ID_FilterFeed,
        ID_AddTag,
        ID_RemoveTag,
    };

    // \tKey makes wxWidgets right-align the shortcut hint native-
    // style — same convention the main menu uses for "Quit\tCtrl+Q"
    // and the feeds-panel context menu uses for the copy actions.
    // Bare letters (b, y, r, u, d) are display-only here; the
    // actual keystrokes go through on_list_key.
    wxMenu menu;
    menu.Append(ID_Browser,    "Open in &Browser\tb");
    menu.Append(ID_CopyLink,   "&Copy Link\ty");
    menu.AppendSeparator();
    menu.Append(ID_MarkRead,   "Mark as &Read\tr");
    menu.Append(ID_MarkUnread, "Mark as &Unread\tu");
    menu.Append(ID_AddTag,     wxT("Add &Tag…\t+"));
    menu.Append(ID_RemoveTag,  wxT("Re&move Tag…\t-"));
    // Offered unconditionally: entries without an enclosure go to
    // yt-dlp, so "Enclosure" would undersell what 'd' does.
    menu.Append(ID_Download,   "&Download\td");
    menu.AppendSeparator();
    menu.Append(ID_FilterFeed, "&Filter to This Feed");

    begin_popup();
    int choice = list_->GetPopupMenuSelectionFromUser(menu);
    switch (choice) {
    case ID_Browser:    action_open_in_browser(); break;
    case ID_CopyLink:   action_copy_link();       break;
    case ID_MarkRead:   action_mark_read();       break;
    case ID_MarkUnread: action_mark_unread();     break;
    case ID_AddTag:     action_edit_tags(true);   break;
    case ID_RemoveTag:  action_edit_tags(false);  break;
    case ID_Download:   action_download();        break;
    case ID_FilterFeed: {
        // Use the primary (focused) entry's feed, even if multiple
        // rows are selected — the menu was launched from one of
        // those rows, so its source feed is the natural pick.
        long p = list_->primary();
        if (p >= 0 && (size_t)p < app_->entries.size()) {
            set_filter_to_feed(app_->entries[(size_t)p].feed_url);
        }
        break;
    }
    }
    end_popup();
}

// Bare modifier presses arrive through wxEVT_CHAR_HOOK on Windows
// and GTK. They must not consume a pending count, or the Shift
// pressed on the way to `5G` would cancel the 5.
static bool is_modifier_key(int code)
{
    return code == WXK_SHIFT || code == WXK_ALT ||
           code == WXK_CONTROL || code == WXK_RAW_CONTROL ||
           code == WXK_COMMAND || code == WXK_WINDOWS_LEFT ||
           code == WXK_WINDOWS_RIGHT || code == WXK_CAPITAL;
}

bool MainFrame::feed_count(int ch)
{
    if (ch < '0' || ch > '9') return false;
    // A leading 0 isn't a count in vi either; leave it to fall
    // through like any other key.
    if (ch == '0' && pending_count_ == 0) return false;
    // A `preset 5 ...` binding wins over counting, matching how
    // presets beat every other built-in. apply_preset then
    // handles the key at its usual place in the caller.
    if (app_->presets.count((char)ch)) return false;
    const long max_count = 9999;
    pending_count_ = std::min(pending_count_ * 10 + (ch - '0'),
                              max_count);
    // A flash revert would otherwise land mid-count; update_status
    // shows the count itself. The timer's handler is what clears
    // flashing_, so clear it here, or background status updates stay
    // off until some later flash expires.
    flash_timer_.Stop();
    flashing_ = false;
    update_status();
    return true;
}

long MainFrame::take_count()
{
    long n = pending_count_;
    if (n > 0) {
        pending_count_ = 0;
        update_status();
    }
    return n;
}

void MainFrame::on_list_key(wxKeyEvent &e)
{
    int code = e.GetKeyCode();
    bool plain = !e.HasAnyModifiers();
    if (is_modifier_key(code)) { e.Skip(); return; }
    if (!sticky_status_.empty()) {
        sticky_status_.clear();
        update_status();
    }
    // Printable commands go by the character typed, so they follow
    // the layout (see keys.hpp); Ctrl chords and named keys stay on
    // the key code. ch is 0 whenever Ctrl/Cmd/Alt is held.
    int ch = command_char(e);
    if (feed_count(ch)) return;
    long count = take_count();
    long step = std::max(count, 1L);
    // Ctrl+A / Cmd+A: select every entry. ControlDown maps to Cmd
    // on macOS (the OS-native shortcut for Select All), while
    // RawControlDown is the physical Ctrl key on every platform —
    // bind both so cross-platform muscle memory works.
    if (code == 'A' && (e.RawControlDown() || e.ControlDown()) &&
        !e.AltDown()) {
        visual_anchor_ = -1;
        list_->SelectAll();
        return;
    }
    // Ctrl+L: re-apply the current filter. Same mental model as
    // vi/terminal Ctrl+L (redraw screen) — handy after toggling
    // the `unread` tag on a row under a `+unread` filter, since
    // the row stays visible until the next requery. Physical Ctrl
    // only (RawControlDown); on macOS we deliberately don't bind
    // Cmd+L, which browsers use for address-bar focus and users
    // may have elsewhere-muscle-memory for.
    if (code == 'L' && e.RawControlDown() &&
        !e.AltDown() && !e.MetaDown()) {
        requery();
        update_status();  // the row count just changed
        return;
    }
    // Escape: two-stage reset. If visual-selection mode is on, the
    // first press exits it (leaves the range selected, in case the
    // user still wants to act on it). The next press, with no
    // anchor active, collapses the multi-selection back to just
    // the focused row — the "Clear selection" affordance. A pending
    // count is a stage ahead of both: Escape only cancels the count,
    // as in vi, so a mistyped digit can't cost the visual range.
    if (code == WXK_ESCAPE && plain) {
        if (count > 0) return;  // take_count already cancelled it
        if (visual_anchor_ >= 0) {
            visual_anchor_ = -1;
            flash_status("Visual selection off");
        } else {
            long p = list_->primary();
            if (p >= 0) list_->select_only(p);
        }
        return;
    }
    // User `preset` bindings beat our built-ins. Rationale: once
    // a user's config puts `preset r some-filter` in their file,
    // that has to win, or adding a future built-in on `r` would
    // silently stomp their rebind. Presets only take printable
    // characters typed without Ctrl/Cmd/Alt, so the Ctrl+L and
    // Escape handlers above still get through untouched.
    if (apply_preset(ch)) return;
    // Whatever types them: Shift+= on US, a + key on German, the
    // keypad anywhere.
    if (ch == '+' || ch == '-') {
        action_edit_tags(ch == '+');
        return;
    }
    // Arrow keys while visual-selection mode is active: route
    // through move_selection so the anchor extends, same as j/k.
    // Outside visual mode let the wxDataViewCtrl native handler
    // run — its single-row move + autoscroll behavior is what
    // users expect when they're not building a range.
    if (visual_anchor_ >= 0 && plain) {
        if (code == WXK_DOWN) { move_selection(+1); return; }
        if (code == WXK_UP)   { move_selection(-1); return; }
    }
    switch (ch) {
    case 'j': move_selection(+step); return;
    case 'k': move_selection(-step); return;
    case 'g':
    case 'G': {
        // With a count both g and G jump to that 1-based row, like
        // vi's `5G` and `5gg` (our g stands in for vi's gg).
        long n = (long)app_->entries.size();
        if (count > 0)     go_to(std::min(count, n) - 1);
        else if (ch == 'G') go_to(n - 1);
        else               go_to(0);
        return;
    }
    case 'u': action_mark_unread();      return;
    case 'r': action_mark_read();        return;
    case 'b': action_open_in_browser();  return;
    case 'y': action_copy_link();        return;
    case 'p': action_download_url();     return;
    // Lowercase d: download the selected entries (per-entry path
    // chosen in action_download). Capital D (Shift+D): toggle the
    // Downloads panel so the user can watch progress. Pairs with
    // 'd' mnemonically. ch is 0 under Ctrl, so Ctrl+Shift+D still
    // reaches the Download URL accelerator: on Windows and GTK this
    // hook runs first.
    case 'D': toggle_pane("downloads"); return;
    case 'd': action_download();        return;
    // Lowercase l: toggle the Log panel. Vim's `l` (move one
    // character right) has no analog in our row-oriented list, so
    // the key is free. Capital L is reserved for future use.
    case 'l': toggle_pane("log"); return;
    case 'f': fetch_all(app_); update_status(); return;
    case 'v':
        // Visual-selection mode. Entering anchors at the focused
        // row so subsequent j/k/g/G extend the selection as a
        // contiguous range; exiting (v again, Escape, or any row
        // action) clears the anchor. Starts fresh on entry — any
        // prior multi-selection collapses to just the anchor row.
        if (visual_anchor_ >= 0) {
            visual_anchor_ = -1;
            flash_status("Visual selection off");
        } else {
            long p = list_->primary();
            if (p >= 0) {
                list_->select_only(p);
                visual_anchor_ = p;
                flash_status("Visual selection");
            }
        }
        return;
    case 's':
    case '/':
        filter_->SetFocus();
        filter_->SetInsertionPointEnd();
        return;
    }

    e.Skip();
}

bool MainFrame::try_preset_key(wxKeyEvent &e)
{
    return apply_preset(command_char(e));
}

bool MainFrame::apply_preset(int ch)
{
    // User-defined filter presets bound to single keys via the
    // `preset` config directive. command_char gives 0 when Ctrl,
    // Cmd or Alt is held, keeping those for native shortcuts
    // (Ctrl+W, Cmd+Q, and Ctrl+C in the Feeds panel). Shift picks
    // the case of letters, so `preset H` and `preset h` are
    // independently bindable, and the symbol on other keys:
    // Shift+1 on US is `preset !`, never `preset 1`.
    if (!ch) return false;
    auto it = app_->presets.find((char)ch);
    if (it == app_->presets.end()) return false;
    apply_filter(it->second);
    return true;
}

void MainFrame::on_detail_key(wxKeyEvent &e)
{
    // Reader-mode bindings, active while the preview pane has focus.
    // Plain single letters only — wxHtmlWindow's built-in scrolling
    // (arrow keys, Page Up/Down, Home/End) still works because we
    // Skip() for anything we don't recognize.
    int code = e.GetKeyCode();
    bool plain = !e.HasAnyModifiers();
    if (is_modifier_key(code)) { e.Skip(); return; }
    int ch = command_char(e);  // see on_list_key
    if (feed_count(ch)) return;
    long count = take_count();
    long step = std::max(count, 1L);
    // User presets beat reader-mode built-ins too — see the
    // on_list_key comment. Escape types no command character, so
    // "Escape exits reader mode" is still always available.
    if (apply_preset(ch)) return;
    struct ReaderKey {
        bool &flag;
        ~ReaderKey() { flag = false; }
    } reader_key{in_reader_key_ = true};
    if (ch == '+' || ch == '-') {
        action_edit_tags(ch == '+');
        return;
    }
    if (code == WXK_ESCAPE && plain) {
        // Same as the listing: Escape first cancels a count.
        if (count > 0) return;
        list_->SetFocus();
        return;
    }
    switch (ch) {
    case 'q':
        // Return focus to the listing. The detail pane stays
        // visible; it's just no longer the keyboard target.
        list_->SetFocus();
        return;
    case 'n': step_entry(+step);        return;
    case 'p': step_entry(-step);        return;
    case 'b': action_open_in_browser(); return;
    case 'y': action_copy_link();       return;
    case 'd': action_download();        return;
    case 'u': action_mark_unread();     return;
    case 'r': action_mark_read();       return;
    case 'j':
        // j/k scroll the body by a line. n/p are the "navigate
        // between entries" keys in reader mode, so j/k are free
        // to mean what they do in any vi-ish pager: move the
        // viewport, not the entry.
        if (detail_) detail_->scroll_lines((int)+step);
        return;
    case 'k':
        if (detail_) detail_->scroll_lines((int)-step);
        return;
    }
    e.Skip();
}

void MainFrame::on_filter_key(wxKeyEvent &e)
{
    int code = e.GetKeyCode();
    bool submit = code == WXK_ESCAPE || code == WXK_RETURN ||
                  code == WXK_NUMPAD_ENTER;
    // On macOS and GTK this hook runs before the input method sees
    // the key, so taking Return or Escape here stole the one that
    // accepts or cancels a CJK conversion. wxMSW sends no CHAR_HOOK
    // during composition.
    if (submit && text_composing(filter_)) {
        e.Skip();
        return;
    }
#ifdef __WXGTK__
    // On GTK a Return the IME doesn't consume comes back as
    // wxEVT_TEXT_ENTER (bound in bind_events), so it never needs
    // taking here. macOS's native search field turns Return into
    // wxEVT_SEARCH, or into wxEVT_SEARCH_CANCEL when empty, never
    // TEXT_ENTER, so there it is taken here.
    if (code == WXK_RETURN) {
        e.Skip();
        return;
    }
#endif
    if (submit) {
        // Stop any pending debounced edit; the KILL_FOCUS handler
        // fires as we set focus away and does the final uncapped
        // commit, so we don't do one here. (Doing it here would
        // be a capped commit immediately followed by an uncapped
        // one from KILL_FOCUS — wasteful.)
        filter_debounce_.Stop();
        list_->SetFocus();
        return;
    }

    // Ctrl+W: delete previous whitespace-delimited word. Shell/readline
    // style — treats `+unread` and `@6-months-ago` as single words,
    // unlike the platform-native Alt+Backspace which breaks at non-alnum
    // punctuation. RawControlDown() is the physical Ctrl key; on macOS
    // ControlDown() is Cmd, which we must not shadow (Cmd+W = close).
    if (code == 'W' && e.RawControlDown() &&
        !e.AltDown() && !e.MetaDown()) {
        long from = 0, to = 0;
        filter_->GetSelection(&from, &to);
        if (from != to) {
            filter_->Remove(from, to);
            filter_->SetInsertionPoint(from);
            return;
        }
        // Scan in the units the control's positions use. wxOSX
        // reports NSRange offsets, in UTF-16 units, while its wxString
        // indexes code points, so each emoji before the caret would
        // shift the scan (and read past the string's end). MSW's
        // wxString is UTF-16 like its control, and GTK counts
        // characters on both sides.
        std::vector<bool> blank;
        for (wxUniChar c : filter_->GetValue()) {
            bool b = c == ' ' || c == '\t';
            blank.push_back(b);
#ifdef __WXOSX__
            if (c.GetValue() > 0xffff) blank.push_back(b);
#endif
        }
        long pos = std::clamp(filter_->GetInsertionPoint(), 0L,
                              (long)blank.size());
        long left = pos;
        while (left > 0 && blank[(size_t)left - 1])
            left--;
        while (left > 0 && !blank[(size_t)left - 1])
            left--;
        if (left < pos) {
            filter_->Remove(left, pos);
            filter_->SetInsertionPoint(left);
        }
        return;
    }

    e.Skip();
}

// ---- Selection helpers ---------------------------------------------

void MainFrame::move_selection(long delta)
{
    long n = (long)app_->entries.size();
    if (n == 0) return;
    long p = list_->primary();
    long target;
    if (p < 0) {
        // No row is focused yet (just finished a requery, or the
        // list never had focus). j/k should "wake up" the list by
        // landing on the top row — that's the convention every
        // other list widget follows, and it keeps the keys useful
        // after a filter change that cleared the selection.
        target = 0;
    } else {
        // Clamp rather than refuse so `100j` near the bottom still
        // lands on the last row, like vi.
        target = std::clamp(p + delta, 0L, n - 1);
        if (target == p) return;
    }
    restoring_selection_ = true;
    if (visual_anchor_ >= 0) {
        long lo = std::min(visual_anchor_, target);
        long hi = std::max(visual_anchor_, target);
        list_->select_range(lo, hi, target);
    } else {
        list_->select_only(target);
    }
    restoring_selection_ = false;
    list_->ensure_visible_row(target);
    sync_preview();
}

void MainFrame::go_to(long row)
{
    long n = (long)app_->entries.size();
    if (row < 0 || row >= n) return;
    restoring_selection_ = true;
    if (visual_anchor_ >= 0) {
        long lo = std::min(visual_anchor_, row);
        long hi = std::max(visual_anchor_, row);
        list_->select_range(lo, hi, row);
    } else {
        list_->select_only(row);
    }
    restoring_selection_ = false;
    list_->ensure_visible_row(row);
    sync_preview();
}

void MainFrame::advance_from(long row)
{
    long n = (long)app_->entries.size();
    long next = row + 1;
    if (next >= n) next = n - 1;
    if (next < 0) return;
    list_->select_only(next);
    list_->ensure_visible_row(next);
    if (!pane_shown("entry_detail")) return;
    // From the reader the next entry is now what the user is
    // reading, so it's marked read like an n step (see step_entry).
    // Callers update the status bar and feed counts afterward.
    // As in step_entry, select_only may already have shown it.
    Entry &e = app_->entries[(size_t)next];
    show_preview(&e);
    if (in_reader_key_ && next != row) {
        if (!strip_unread(e, app_)) tags_not_saved();
        list_->refresh_row(next);
        preview_tags_changed(e);
    }
}

void MainFrame::step_entry(long delta)
{
    long p = list_->primary();
    long n = (long)app_->entries.size();
    if (p < 0) return;
    long target = std::clamp(p + delta, 0L, n - 1);
    if (target == p) return;
    // Use select_only (not select_range) — stepping in the detail
    // pane shouldn't silently extend a visual range; if the user
    // wants that workflow they can do it from the list.
    visual_anchor_ = -1;
    list_->select_only(target);
    list_->ensure_visible_row(target);
    // Stepping in reader mode puts the new entry in front of the
    // user to read, same as activating it from the list, so it's
    // marked read (classic Elfeed's show-next does too). Entries
    // jumped over by a count prefix were never shown. On macOS
    // select_only already showed the entry, unread, through
    // SELECTION_CHANGED, and show_entry skips a re-show of the same
    // entry, so the subtitle needs refresh_tags.
    Entry &e = app_->entries[(size_t)target];
    if (!strip_unread(e, app_)) tags_not_saved();
    list_->refresh_row(target);
    show_preview(&e);
    preview_tags_changed(e);
    update_status();
    refresh_feed_counts_soon();
}

// ---- Actions -------------------------------------------------------

// Returns false if the DB write failed, leaving `e` out of step with
// it; the caller then owes a tags_not_saved.
static bool strip_unread(Entry &e, Elfeed *app)
{
    auto it = std::find(e.tags.begin(), e.tags.end(), "unread");
    if (it == e.tags.end()) return true;
    e.tags.erase(it);
    return db_untag(app, e.namespace_, e.id, "unread");
}

void MainFrame::tags_not_saved()
{
    // Deferred to after the current command: its callers still hold
    // row indices and Entry references into app->entries, which a
    // requery refills, and they finish with update_status, which
    // would overwrite the flash. The requery shows the entries as
    // the DB has them, so a failed mark-read doesn't look read.
    if (tags_requery_pending_) return;
    tags_requery_pending_ = true;
    CallAfter([this] {
        tags_requery_pending_ = false;
        // Pending calls still run between on_close and the deferred
        // delete, when the panels are past their last save.
        if (closed_) return;
        entries_changed();
        flash_status("Saving tags failed; see Log");
    });
}

void MainFrame::entries_changed()
{
    // requery also re-renders the preview, so its tag subtitle
    // drops a stale "unread" along with the list's bold rows.
    requery();
    update_status();
    refresh_feed_counts();
}

void MainFrame::refresh_feed_counts()
{
    // The Unread column is a grouped DB query, so skip it while the
    // pane is hidden; toggle_pane refreshes it on the next show.
    feed_counts_timer_.Stop();
    if (pane_shown("feeds") && feeds_) feeds_->refresh_counts();
}

void MainFrame::refresh_feed_counts_soon()
{
    // Restarted on every call, so a held key recounts once, on
    // release. Short enough that a single r still updates the
    // column before the eye gets there.
    if (pane_shown("feeds") && feeds_) feed_counts_timer_.StartOnce(250);
}

void MainFrame::set_unread(const std::vector<long> &rows, bool unread)
{
    // One transaction rather than strip_unread's per-row commit: a
    // Ctrl+A selection of thousands of rows otherwise costs a commit
    // each, an fsync each where SQLite's synchronous is FULL.
    std::vector<const Entry *> changed;
    for (long i : rows) {
        if (i < 0 || (size_t)i >= app_->entries.size()) continue;
        Entry &e = app_->entries[(size_t)i];
        auto it = std::find(e.tags.begin(), e.tags.end(), "unread");
        if (unread && it == e.tags.end()) {
            e.tags.push_back("unread");
            std::sort(e.tags.begin(), e.tags.end());
        } else if (!unread && it != e.tags.end()) {
            e.tags.erase(it);
        } else {
            continue;
        }
        changed.push_back(&e);
        list_->refresh_row(i);
    }
    if (!db_tag_entries(app_, changed, {"unread"}, unread))
        tags_not_saved();
    // The preview may show one of these rows and stay on it: a multi-
    // row selection doesn't advance, and the last row advances onto
    // itself.
    for (const Entry *e : changed) preview_tags_changed(*e);
}

void MainFrame::action_mark_read()
{
    auto sel = list_->selection();
    if (sel.empty()) return;
    set_unread(sel, false);
    if (sel.size() == 1) advance_from(sel[0]);
    visual_anchor_ = -1;
    update_status();
    refresh_feed_counts_soon();
}

void MainFrame::action_mark_unread()
{
    auto sel = list_->selection();
    if (sel.empty()) return;
    set_unread(sel, true);
    if (sel.size() == 1) advance_from(sel[0]);
    visual_anchor_ = -1;
    update_status();
    refresh_feed_counts_soon();
}

// Not std::isspace: wx sets LC_CTYPE to UTF-8 on macOS, where
// isspace(0xA0) is true, and 0xA0 is a continuation byte of many UTF-8
// characters (à is C3 A0), which would be cut in half.
static bool is_ascii_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v'
        || c == '\f';
}

// A dialog's text as UTF-8, with no-break spaces as plain spaces: one
// typed by accident (Option+Space on macOS) between two tags would
// otherwise join them into one tag with an invisible character in it.
static std::string dialog_text(const wxTextEntryDialog &dlg)
{
    wxString v = dlg.GetValue();
    v.Replace(wxString(wxUniChar(0xA0)), " ");
    return v.utf8_string();
}

void MainFrame::action_edit_tags(bool add)
{
    std::vector<long> rows;
    for (long i : list_->selection())
        if (i >= 0 && (size_t)i < app_->entries.size()) rows.push_back(i);
    if (rows.empty()) return;
    // ShowModal runs a nested event loop, where a fetch refresh would
    // requery and could drop the selected entries from the listing
    // before the tags are applied, so it waits until we're done.
    // Other requeries can't be started from inside the dialog, but
    // identify the selection by key anyway and re-resolve the rows
    // after it closes.
    begin_popup();
    struct PopupEnd {
        MainFrame *frame;
        ~PopupEnd() { frame->end_popup(); }
    } popup_end{this};
    std::set<std::pair<std::string, std::string>> keys;
    for (long i : rows) {
        const Entry &e = app_->entries[(size_t)i];
        keys.emplace(e.namespace_, e.id);
    }

    // Completion offers every tag in the DB when adding. When
    // removing, only the selection's own tags are worth offering, and
    // the prompt lists them, since the listing shows tags only as
    // colors.
    std::vector<std::string> known;
    if (add) {
        db_all_tags(app_, known);
    } else {
        for (long i : rows)
            for (auto &t : app_->entries[(size_t)i].tags)
                known.push_back(t);
        std::sort(known.begin(), known.end());
        known.erase(std::unique(known.begin(), known.end()), known.end());
        if (known.empty()) {
            flash_status("No tags to remove");
            return;
        }
    }
    wxString prompt = add ? "Tags to add, separated by spaces:"
                          : "Tags to remove, separated by spaces:";
    wxArrayString choices;
    // wxTextEntryDialog never wraps its message and sizes itself to
    // the longest line, so break the list by hand and cap it; a
    // Ctrl+A selection could otherwise push the dialog off screen.
    // Autocomplete still offers the tags left out.
    std::string listed;
    size_t line = 0, shown = 0;
    for (auto &t : known) {
        choices.Add(wxString::FromUTF8(t));
        if (shown == 40) continue;
        if (line && line + 1 + t.size() > 60) {
            listed += "\n";
            line = 0;
        } else if (line) {
            listed += " ";
            line++;
        }
        listed += t;
        line += t.size();
        shown++;
    }
    if (shown < known.size())
        listed += "\n(and " + std::to_string(known.size() - shown) +
                  " more)";
    if (!add) prompt += "\n\nCurrent tags:\n" + wxString::FromUTF8(listed);

    wxTextEntryDialog dlg(this, prompt, add ? "Add Tag" : "Remove Tag",
                          wxEmptyString, wxOK | wxCANCEL);
    dlg.SetSize(FromDIP(wxSize(400, -1)));
    dlg.CentreOnParent();
    // The dialog's text control is its only wxTextCtrl child; wx
    // offers no accessor for it.
    for (wxWindow *w : dlg.GetChildren())
        if (auto *tc = wxDynamicCast(w, wxTextCtrl))
            tc->AutoComplete(choices);
    if (dlg.ShowModal() != wxID_OK) return;

    std::vector<std::string> tags;
    std::string in = dialog_text(dlg);
    for (size_t i = 0; i < in.size();) {
        while (i < in.size() && is_ascii_space(in[i])) i++;
        size_t start = i;
        while (i < in.size() && !is_ascii_space(in[i])) i++;
        if (i > start) tags.push_back(in.substr(start, i - start));
    }
    std::sort(tags.begin(), tags.end());
    tags.erase(std::unique(tags.begin(), tags.end()), tags.end());
    if (tags.empty()) return;

    rows.clear();
    for (size_t i = 0; i < app_->entries.size(); i++) {
        const Entry &e = app_->entries[i];
        if (keys.count({e.namespace_, e.id})) rows.push_back((long)i);
    }

    // In-memory tags decide what to write, as in strip_unread, so the
    // DB sees only entries that actually change.
    std::vector<const Entry *> changed;
    for (long i : rows) {
        Entry &e = app_->entries[(size_t)i];
        bool any = false;
        for (auto &t : tags) {
            auto it = std::find(e.tags.begin(), e.tags.end(), t);
            if (add && it == e.tags.end()) {
                e.tags.push_back(t);
                any = true;
            } else if (!add && it != e.tags.end()) {
                e.tags.erase(it);
                any = true;
            }
        }
        if (!any) continue;
        std::sort(e.tags.begin(), e.tags.end());
        changed.push_back(&e);
        // Tag colors may have changed along with unread's bold.
        list_->refresh_row(i);
    }
    if (!db_tag_entries(app_, changed, tags, add)) {
        // Skip the success flash below, which would claim the tags
        // were written until the queued one replaces it.
        tags_not_saved();
        return;
    }

    visual_anchor_ = -1;
    update_status();
    // Any tag, not just unread: the category headers count unread
    // entries per tag, so tagging an unread entry "news" moves them.
    if (!changed.empty()) refresh_feed_counts_soon();
    // Not gated on the pane: refresh_tags must also run while hidden.
    for (const Entry *e : changed) preview_tags_changed(*e);

    std::string names;
    for (auto &t : tags) {
        if (!names.empty()) names += " ";
        names += t;
    }
    size_t n = changed.size();
    std::string msg = std::string(add ? "Added " : "Removed ") + names +
                      (add ? " to " : " from ") + std::to_string(n) +
                      (n == 1 ? " entry" : " entries");
    flash_status(wxString::FromUTF8(msg));
}

namespace {

// On POSIX wxExecute can't see an execvp failure, which is the usual
// one here (a GUI app launched from Finder or a desktop menu has a
// sparse PATH): the forked child just exits 255. Watching the exit
// status is the only way that failure reaches the user.
class HandlerProcess : public wxProcess {
public:
    HandlerProcess(Elfeed *app, const wxString &name)
        : app_(app), name_(name) {}

    void OnTerminate(int /*pid*/, int status) override
    {
        if (status != 0) {
            wxString msg;
#ifndef __WXMSW__
            // wx's forked child exits 255 when execvp fails, which
            // wx 3.2 hands over through a signed char as -1. A program
            // could exit 255 itself, hence "probably".
            if (status == -1 || status == 255)
                msg = wxString::Format(
                    "Could not run %s (probably not found; use a full path "
                    "or setenv PATH)", name_);
            else
#endif
                msg = wxString::Format("%s exited with status %d",
                                       name_, status);
            elfeed_log(app_, LOG_ERROR, "handler: %s",
                       msg.utf8_string().c_str());
            auto *frame = dynamic_cast<MainFrame *>(wxTheApp->GetTopWindow());
            if (frame) frame->flash_status(msg);
        }
        delete this;
    }

private:
    Elfeed *app_;
    wxString name_;
};

const Elfeed::Handler *find_handler(const Elfeed *app, const Entry &e)
{
    for (auto &h : app->handlers)
        if (std::find(e.tags.begin(), e.tags.end(), h.tag) != e.tags.end())
            return &h;
    return nullptr;
}

// The link comes from the feed. http(s) only, so it can never begin
// with '-' and be read as an option, nor aim the program at a local
// file. web_uri also percent-encodes the ASCII a URL can't legally
// contain raw, so the link reaches a Windows command line with no
// quote or space to escape. Batch files, where cmd.exe re-parses even
// legal URL characters like `&`, are refused at config load.
bool handler_uri(const std::string &link, std::string &out)
{
    return web_uri(link, out, false);
}

// Launch `h` for `link`. On success `msg` is the program's display
// name; on failure it's the error, already logged.
bool run_handler(Elfeed *app, const Elfeed::Handler &h,
                 const std::string &link, wxString &msg)
{
    wxString name = wxFileName(wxString::FromUTF8(h.argv[0])).GetName();
    if (name.empty()) name = wxString::FromUTF8(h.argv[0]);

    std::string uri;
    if (!handler_uri(link, uri)) {
        elfeed_log(app, LOG_ERROR, "handler %s: refusing non-http link %s",
                   name.utf8_string().c_str(), link.c_str());
        msg = wxString::Format("Not passing non-http link to %s", name);
        return false;
    }

    // Substitute after splitting, so the link lands inside exactly
    // one element. With no {} the link goes last, which is what
    // nearly every player and downloader expects, so the common
    // `handler video mpv` needs no placeholder.
    std::vector<std::string> args;
    bool placed = false;
    for (auto &a : h.argv) {
        std::string s = a;
        for (size_t p = 0; (p = s.find("{}", p)) != std::string::npos;) {
            s.replace(p, 2, uri);
            p += uri.size();
            placed = true;
        }
        args.push_back(std::move(s));
    }
    if (!placed) args.push_back(uri);

    // On Windows, quote the command line ourselves: wx's argv
    // flattening lets an argument like `C:\My Shots\` swallow the
    // link after it, and its narrow overload goes through the ANSI
    // code page, which would mangle a non-ASCII program path.
#ifdef __WXMSW__
    std::string cmdline;
    for (auto &s : args) {
        if (!cmdline.empty()) cmdline += ' ';
        cmdline += msw_quote_arg(s);
    }
#else
    std::vector<const char *> argv;
    for (auto &s : args) argv.push_back(s.c_str());
    argv.push_back(nullptr);
#endif

    // No wxEXEC_HIDE_CONSOLE: on Windows it sets SW_HIDE in the
    // STARTUPINFO, which a GUI program like mpv applies to its own
    // first window. No wxEXEC_MAKE_GROUP_LEADER either, since that
    // makes a console child ignore Ctrl+C on Windows.
    auto *proc = new HandlerProcess(app, name);
    long pid;
    {
        // wx reports a failed CreateProcess with a modal error box;
        // the status bar and log say it instead.
        wxLogNull quiet;
#ifdef __WXMSW__
        pid = wxExecute(wxString::FromUTF8(cmdline), wxEXEC_ASYNC, proc);
#else
        pid = wxExecute(argv.data(), wxEXEC_ASYNC, proc);
#endif
    }
    if (pid <= 0) {
        delete proc;
        elfeed_log(app, LOG_ERROR, "handler: could not run %s",
                   h.argv[0].c_str());
        msg = wxString::Format("Could not run %s", name);
        return false;
    }
    msg = name;
    return true;
}

} // namespace

void MainFrame::action_open_in_browser()
{
    auto sel = list_->selection();
    if (sel.empty()) return;
    int handled = 0;
    wxString opened_with, error;
    for (long i : sel) {
        if (i < 0 || (size_t)i >= app_->entries.size()) continue;
        Entry &e = app_->entries[(size_t)i];
        const Elfeed::Handler *h = find_handler(app_, e);
        if (!e.link.empty() && !h) {
            if (!open_in_browser(e.link))
                error = wxString::FromUTF8("Not a web link: " + e.link);
        } else if (!e.link.empty()) {
            // No fallback to the browser when a handler fails: the
            // user asked for the program, and a quiet browser tab
            // would hide that the handler is broken.
            wxString msg;
            if (run_handler(app_, *h, e.link, msg)) {
                handled++;
                opened_with = msg;
            } else {
                error = msg;
            }
        }
    }
    // Opening in the browser counts as reading it — match 'r'.
    set_unread(sel, false);
    if (sel.size() == 1) advance_from(sel[0]);
    visual_anchor_ = -1;
    update_status();
    refresh_feed_counts_soon();
    // After update_status, which would otherwise overwrite the flash.
    if (!error.empty())
        flash_status(error);
    else if (handled == 1)
        flash_status("Opened with " + opened_with);
    else if (handled > 1)
        flash_status(wxString::Format("Opened %d entries with handlers",
                                      handled));
}

void MainFrame::action_copy_link()
{
    auto sel = list_->selection();
    std::vector<std::string> urls;
    for (long i : sel) {
        if (i < 0 || (size_t)i >= app_->entries.size()) continue;
        const std::string &link = app_->entries[(size_t)i].link;
        if (!link.empty()) urls.push_back(link);
    }
    if (urls.empty()) return;

    std::string joined;
    for (auto &u : urls) {
        if (!joined.empty()) joined += '\n';
        joined += u;
    }
    if (wxTheClipboard->Open()) {
        wxTheClipboard->SetData(
            new wxTextDataObject(wxString::FromUTF8(joined)));
        wxTheClipboard->Close();
    }
    // Confirm the copy in the status bar — silent yank is hard to
    // tell apart from a misfire. For a single URL show the URL
    // itself so the user can sanity-check it; for many show a count.
    if (urls.size() == 1)
        flash_status(wxString::FromUTF8("Copied: " + urls[0]));
    else
        flash_status(wxString::Format("Copied %zu URLs to clipboard",
                                      urls.size()));
    visual_anchor_ = -1;
}

// Where a direct download of `base`.`ext` into `dir` goes. Names past
// 255 bytes (Linux) or UTF-16 units (APFS, NTFS) can't be created, and
// a long entry title gets there easily, sooner in CJK at three bytes a
// character; the download would then fail on every retry. 200 bytes,
// cut on a character boundary, leaves room for " (NNN)" and the
// extension. Windows also limits the whole path to MAX_PATH, as the
// manifest doesn't declare longPathAware. The budget counts the
// ".part" suffix the direct-download worker writes to until the file
// is complete, or a name that fits would still fail to open.
//
// disambiguate_path only sees files on disk, but a queued download's
// file doesn't exist until its turn comes, so items queued together
// (same day, feed and title, or no title) all got one path and
// overwrote each other. Paths the queue holds count as taken too,
// compared ignoring ASCII case as macOS and Windows file systems do.
static std::string download_path(const Elfeed *app, const std::string &dir,
                                 std::string base, const std::string &ext)
{
    size_t budget = 200;
#ifdef __WXMSW__
    // In UTF-16 units, which a UTF-8 byte count never undercounts.
    size_t fixed = wxString::FromUTF8(dir).length() + 1 +
                   std::string(" (999).").size() + ext.size() +
                   std::string(".part").size();
    budget = std::min(budget, fixed + 16 < 259 ? 259 - fixed : 16);
#endif
    if (base.size() > budget) {
        size_t n = budget;
        while (n > 0 && ((unsigned char)base[n] & 0xC0) == 0x80) n--;
        base.resize(n);
        // Windows drops trailing dots and spaces from a name.
        while (!base.empty() && (base.back() == ' ' || base.back() == '.'))
            base.pop_back();
    }

    auto lower = [](std::string s) {
        for (auto &c : s)
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        return s;
    };
    std::set<std::string> queued;
    for (auto &d : app->downloads)
        if (!d.output_path.empty()) queued.insert(lower(d.output_path));
    auto compose = [&](int n) {
        std::string s = dir;
        if (!s.empty() && s.back() != '/') s += '/';
        s += base;
        if (n > 0) s += " (" + std::to_string(n) + ")";
        if (!ext.empty()) { s += '.'; s += ext; }
        return s;
    };
    for (int n = 0; n < 1000; n++) {
        std::string path = compose(n);
        if (!queued.count(lower(path)) &&
            !wxFileName::FileExists(wxString::FromUTF8(path)))
            return path;
    }
    // Give up and overwrite, as disambiguate_path does.
    return compose(0);
}

// Extension of the URL's path, or "bin" when it has none. Only the
// path counts: mime_to_extension's fallback scans the whole string,
// so a bare "https://evil.com" or "www.example.zip" would yield the
// host's TLD.
static std::string url_path_extension(const std::string &url)
{
    size_t scheme_end = url.find("://");
    size_t host_start = scheme_end == std::string::npos ? 0
                                                        : scheme_end + 3;
    size_t path_start = url.find_first_of("/?#", host_start);
    if (path_start == std::string::npos || url[path_start] != '/')
        return "bin";
    return mime_to_extension("", url.substr(path_start));
}

// Media and document types worth fetching directly over HTTP when
// a pasted URL ends in one; anything else goes to yt-dlp.
static bool is_direct_download_ext(const std::string &ext)
{
    static const char *known[] = {
        "mp3", "m4a", "aac", "ogg", "opus", "flac", "wav", "webm",
        "mp4", "mpeg", "mov", "mkv",
        "pdf", "zip", "epub",
        "jpg", "jpeg", "png", "gif", "webp",
    };
    for (const char *k : known)
        if (ext == k) return true;
    return false;
}

// Extension for an enclosure whose MIME type mime_to_extension
// doesn't know. The rest of the name is ours, but this part comes
// from the feed, and the app's own downloads carry no quarantine
// mark or Zone.Identifier: an ".exe" or ".scr" enclosure would open
// without the warning a browser download gets. Keep the URL's
// extension only for media and documents a podcast plausibly ships.
static std::string enclosure_extension(const Enclosure &enc)
{
    std::string ext = mime_to_extension(enc.type, "");
    if (ext != "bin") return ext;
    ext = url_path_extension(enc.url);
    if (is_direct_download_ext(ext)) return ext;
    static const char *also[] = {
        "m4b", "m4v", "mka", "oga", "ogv", "spx", "wma", "aif", "aiff",
        "avi", "wmv", "flv", "3gp", "mpg", "ts",
        "mobi", "azw3", "cbz", "cbr", "txt", "srt", "vtt",
        "tar", "gz", "svg",
    };
    for (const char *k : also)
        if (ext == k) return ext;
    return "bin";
}

void MainFrame::action_download()
{
    auto sel = list_->selection();
    // The Downloads pane is often hidden, so without a status message
    // 'd' looks like it only marks the entry read (discussion #1).
    // Track enough to say what actually happened.
    int queued = 0;
    std::vector<long> acted;
    wxString what;
    for (long i : sel) {
        if (i < 0 || (size_t)i >= app_->entries.size()) continue;
        Entry &e = app_->entries[(size_t)i];
        // Listing query defers enclosure loading; pull it now so
        // the enclosure-vs-yt-dlp branch below makes the right
        // call for this entry.
        db_entry_load_details(app_, e);

        if (!e.enclosures.empty()) {
            // Enclosure present (e.g. podcast): download the first one
            // directly via our HTTP stack with a filename we control.
            const Enclosure &enc = e.enclosures.front();
            // feed_titles honours the config's `title` override and
            // covers imported or unsubscribed feeds, which app_->feeds
            // (config feeds, publisher titles) does not.
            std::string ft;
            auto ftit = app_->feed_titles.find(e.feed_url);
            if (ftit != app_->feed_titles.end())
                ft = sanitize_filename(ftit->second);
            std::string base = format_date_compact(e.date);
            std::string et = sanitize_filename(e.title);
            if (!ft.empty()) base += "-" + ft;
            if (!et.empty()) base += "-" + et;
            std::string ext = enclosure_extension(enc);
            std::string dir = app_->download_dir.empty()
                                  ? user_home_dir() + "/Downloads"
                                  : app_->download_dir;
            make_directory(dir);
            std::string path = download_path(app_, dir, base, ext);
            download_enqueue_http(app_, enc.url, e.title, path);
            size_t slash = path.find_last_of("/\\");
            what = "Downloading ";
            what += wxString::FromUTF8(slash == std::string::npos
                                           ? path
                                           : path.substr(slash + 1));
        } else {
            // RSS and RDF items may have no link at all, and yt-dlp
            // given "" just fails on every retry.
            if (e.link.empty()) continue;
            // No enclosure — hand off to yt-dlp as before.
            download_enqueue(app_, e.link, e.title, /*is_video=*/true);
            what = "Sent to yt-dlp: ";
            what += wxString::FromUTF8(e.title.empty() ? e.link : e.title);
        }
        queued++;
        acted.push_back(i);
    }
    if (queued == 0) {
        if (!sel.empty()) flash_status("Nothing to download");
        return;
    }
    set_unread(acted, false);
    download_tick(app_);
    if (pane_shown("downloads") && downloads_) downloads_->refresh();
    if (sel.size() == 1) advance_from(sel[0]);
    visual_anchor_ = -1;
    update_status();
    refresh_feed_counts_soon();
    // After update_status, which would otherwise overwrite the flash.
    if (queued == 1)
        flash_status(what);
    else if (queued > 1)
        flash_status(wxString::Format("Queued %d downloads", queued));
}

namespace {

// Does the URL's path end in a media / document extension we can
// download directly via HTTP, bypassing yt-dlp? Only http(s): the
// HTTP backends speak nothing else, while yt-dlp may.
bool url_is_direct_download(const std::string &url)
{
    size_t n = url.find("://");
    std::string scheme = n == std::string::npos ? "" : url.substr(0, n);
    for (auto &c : scheme) c = (char)std::tolower((unsigned char)c);
    if (scheme != "http" && scheme != "https") return false;
    return is_direct_download_ext(url_path_extension(url));
}

// Extract (host, basename-without-extension) from a URL for the
// HTTP-direct filename rule. No entry title or feed title is
// available for an ad-hoc download, so we fall back to the URL's
// own hostname + trailing path segment — a best-effort label
// that's still stable across disambiguate_path collisions.
void url_host_and_basename(const std::string &url,
                           std::string &host, std::string &base)
{
    host.clear();
    base.clear();
    size_t scheme_end = url.find("://");
    size_t host_start = (scheme_end == std::string::npos)
                            ? 0
                            : scheme_end + 3;
    size_t path_start = url.find('/', host_start);
    host = (path_start == std::string::npos)
               ? url.substr(host_start)
               : url.substr(host_start, path_start - host_start);
    // Strip userinfo@ and :port
    if (auto at = host.find('@'); at != std::string::npos)
        host = host.substr(at + 1);
    if (auto col = host.find(':'); col != std::string::npos)
        host = host.substr(0, col);

    if (path_start != std::string::npos) {
        size_t path_end = url.find_first_of("?#", path_start);
        if (path_end == std::string::npos) path_end = url.size();
        std::string path = url.substr(path_start, path_end - path_start);
        size_t last_slash = path.rfind('/');
        std::string fname = (last_slash == std::string::npos)
                                ? path
                                : path.substr(last_slash + 1);
        size_t dot = fname.rfind('.');
        base = (dot == std::string::npos) ? fname
                                          : fname.substr(0, dot);
    }
}

} // namespace

void MainFrame::action_download_url()
{
    // Pre-fill the dialog from the clipboard when it looks URL-ish.
    // The heuristic is deliberately loose — any scheme (`foo://`)
    // or a `www.` prefix counts — because the cost of a bad guess
    // is a one-keystroke deletion in the dialog, and the win is
    // the common copy-from-browser flow reduces to two keystrokes
    // total (`p`, Enter).
    // Try CLIPBOARD first (the Ctrl+C / Cmd+C buffer — what
    // browsers populate on copy, universally). If that doesn't
    // surface a URL, fall back to PRIMARY (the X11 / Wayland
    // highlight-to-select selection) so `select URL in terminal,
    // switch, p` works without a separate Ctrl+C step. wx's
    // UsePrimarySelection toggle is a no-op on macOS and
    // Windows, so those platforms simply evaluate the CLIPBOARD
    // branch and exit — no redundant second read.
    wxString initial;
    auto read_clipboard_url = [](wxString &out) {
        if (!wxTheClipboard->IsSupported(wxDF_UNICODETEXT) &&
            !wxTheClipboard->IsSupported(wxDF_TEXT)) {
            return;
        }
        // Check both text formats: browsers on macOS and modern
        // Windows put URLs on the clipboard as wxDF_UNICODETEXT
        // (UTF-16 on Windows, UTF-8 on Unix-ish); wxDF_TEXT is
        // the legacy ANSI format. Either is fine for
        // wxTextDataObject, which normalizes both into a wxString.
        wxTextDataObject data;
        if (!wxTheClipboard->GetData(data)) return;
        wxString cb = data.GetText();
        cb.Trim(true).Trim(false);
        if (cb.Contains(wxT("://")) || cb.StartsWith(wxT("www.")))
            out = cb;
    };
    if (wxTheClipboard->Open()) {
        read_clipboard_url(initial);
        if (initial.empty()) {
            // Round-trip through PRIMARY. UsePrimarySelection is
            // sticky on the global wxTheClipboard, so the final
            // call restores the Ctrl+C/V default for anything
            // else in the app (e.g. action_copy_link) that runs
            // later.
            wxTheClipboard->UsePrimarySelection(true);
            read_clipboard_url(initial);
            wxTheClipboard->UsePrimarySelection(false);
        }
        wxTheClipboard->Close();
    }

    wxTextEntryDialog dlg(
        this,
        wxT("URL to download. Direct media URLs (.mp3, .mp4, .pdf, …) "
            "are fetched via HTTP; anything else goes through yt-dlp."),
        wxT("Download URL"),
        initial,
        wxOK | wxCANCEL);
    // Default dialog is too narrow for real-world URLs; size-hint
    // a wider field. The text control is the dialog's own child;
    // resizing the dialog lets it grow too.
    dlg.SetSize(FromDIP(wxSize(560, -1)));
    dlg.CentreOnParent();
    if (dlg.ShowModal() != wxID_OK) return;

    std::string url = dialog_text(dlg);
    while (!url.empty() && is_ascii_space(url.front()))
        url.erase(0, 1);
    while (!url.empty() && is_ascii_space(url.back()))
        url.pop_back();
    if (url.empty()) return;
    // The clipboard prefill accepts "www." text, and people type bare
    // hosts. yt-dlp copes with those but the HTTP backends require a
    // scheme, so without this the route, and whether the download
    // works at all, would hinge on the extension. Only text shaped
    // like host[:port][/path] gets one: yt-dlp also takes inputs with
    // no "://" that must pass through, like "ytsearch5:cats" and bare
    // video IDs.
    if (url.find("://") == std::string::npos) {
        std::string host = url.substr(0, url.find('/'));
        size_t colon = host.rfind(':');
        bool port_ok = colon == std::string::npos ||
            (colon + 1 < host.size() &&
             host.find_first_not_of("0123456789", colon + 1)
                 == std::string::npos);
        if (port_ok && host.substr(0, colon).find('.') != std::string::npos)
            url = "https://" + url;
    }

    if (url_is_direct_download(url)) {
        std::string host, basename;
        url_host_and_basename(url, host, basename);
        // Filename: YYYYMMDD-host-basename.ext. Mirrors the
        // enclosure-download rule (date first for stable chrono
        // sort in the user's Downloads folder), with host + URL
        // basename in place of feed/entry titles we don't have.
        std::string base = format_date_compact((double)::time(nullptr));
        if (!host.empty())     base += "-" + sanitize_filename(host);
        if (!basename.empty()) base += "-" + sanitize_filename(basename);
        std::string ext = url_path_extension(url);
        std::string dir = app_->download_dir.empty()
                              ? user_home_dir() + "/Downloads"
                              : app_->download_dir;
        make_directory(dir);
        std::string path = download_path(app_, dir, base, ext);
        // Title is the URL: nothing better is known, and the
        // Downloads panel's Name column shows the title as-is.
        download_enqueue_http(app_, url, url, path);
    } else {
        // Title = URL for the same reason. The Name column keeps
        // showing it; yt-dlp's output file name is never parsed.
        download_enqueue(app_, url, url, /*is_video=*/true);
    }

    download_tick(app_);
    if (pane_shown("downloads") && downloads_) downloads_->refresh();
    // update_status first: it ignores flashing_, so run the other
    // way round it replaced the confirmation before it painted.
    update_status();
    flash_status("Download queued");
}
