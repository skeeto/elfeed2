#ifndef ELFEED_MAIN_FRAME_HPP
#define ELFEED_MAIN_FRAME_HPP

#include <wx/aui/framemanager.h>
#include <wx/frame.h>
#include <wx/timer.h>
#include "elfeed.hpp"

class EntryList;
class EntryDetail;
class FeedsPanel;
class LogPanel;
class DownloadsPanel;
class ActivityPanel;
class wxSearchCtrl;
class wxDataViewEvent;
class wxAuiManagerEvent;

class MainFrame : public wxFrame {
public:
    explicit MainFrame(Elfeed *app);
    ~MainFrame() override;

    // Called by FeedsPanel when the user picks a feed. Replaces the
    // filter's `=` terms, and its category `+tag` terms when the
    // panel is grouping, with one for `feed_url`, keeping the rest;
    // an empty `feed_url` just removes them (all feeds).
    void set_filter_to_feed(const std::string &feed_url);
    // The same swap for a FeedsPanel category header: `+tag` in place
    // of the `=` and category terms.
    void set_filter_to_category(const std::string &tag);

    // Show a transient confirmation message in the status bar (e.g.
    // "Copied to clipboard"). Restored to the normal status text
    // after a short delay so the feedback registers but doesn't
    // linger. Panels should reach it through MainFrame::of.
    void flash_status(const wxString &msg);

    // The MainFrame that `w` is inside, or nullptr. For panels, in
    // place of dynamic_cast on wxGetTopLevelParent, which stops at
    // the wxAuiFloatingFrame of a floated pane: that is a top-level
    // window of its own, but its parent chain still reaches here.
    static MainFrame *of(wxWindow *w);

    // Try to dispatch `e` as a single-letter filter preset (from
    // the `preset` config directive). Returns true if matched and
    // applied — caller should not call e.Skip(). Returns false if
    // the key isn't a preset trigger; caller should fall through.
    // Used by panels other than the entry list (FeedsPanel,
    // EntryDetail) so preset keys work even when their focus is
    // elsewhere in the app.
    bool try_preset_key(wxKeyEvent &e);

    // EntryDetail's wxEVT_CHAR_HOOK forwards to this. Handles the
    // reader-mode bindings (q/Escape return to list; n/p step
    // between entries; b/y/d/u act on the selection like in the
    // listing). Unhandled keys fall through to try_preset_key and
    // then e.Skip() so wxHtmlWindow's own navigation (arrow keys
    // for scrolling, etc.) still works.
    void on_detail_key(wxKeyEvent &e);

    // Reload app->entries and every view derived from them after a
    // panel changed tags directly in the DB (FeedsPanel's Mark All
    // as Read), since the in-memory entries are then stale.
    void entries_changed();

private:
    // ---- Building ----
    void build_menus();
    void build_widgets();
    void bind_events();

    // ---- Data plumbing ----
    // `default_limit > 0` caps result rows; used by the debounced
    // typing path to bound live-filter work to one viewport. Other
    // paths (import, Ctrl+L, fetch-arrival, blur) pass 0 for a
    // full-fidelity requery.
    //
    // `keep_view` is for requeries the user didn't ask for (fetch
    // arrivals): the whole selection and visual anchor are carried
    // over, the list isn't scrolled, and a selected entry that left
    // the result set is replaced by its nearest surviving neighbour
    // rather than row 0.
    void requery(int default_limit = 0, bool keep_view = false);
    // Fetch results drained since the last fetch_refresh: requery and
    // refresh the fetch-derived panes once, through
    // fetch_refresh_timer_, rather than per result.
    void fetch_refresh();
    // One bounded slice of fetch_process_results, scheduling
    // fetch_resume_timer_ for the next slice while results remain.
    void drain_fetch_results();
    // Bracket a popup menu or modal dialog whose outcome acts on the
    // current selection. Wakes are dispatched inside their nested
    // event loops, and a fetch_refresh there would retarget the
    // chosen command, so it waits until the outermost end_popup.
    void begin_popup() { popup_depth_++; }
    void end_popup();
    void update_status();
    // update_status for callers that aren't a user action (UI wakes,
    // the minute tick): leaves a live flash_status message alone.
    void update_status_background();
    // Re-count the Feeds panel's Unread column after unread tags
    // change. No-op while the pane is hidden.
    void refresh_feed_counts();
    // The same, after the user pauses: for single-entry edits, which
    // come one per keystroke.
    void refresh_feed_counts_soon();
    void update_menu_checks();

    // Apply `text` to the filter bar, re-run the query, and persist
    // the filter to the DB. Used by preset keys, feed-row selection,
    // and on-blur.
    void apply_filter(const std::string &text);

    // Re-parse whatever's currently in the filter bar and requery.
    // `capped=true` (the debounce-timer path) applies the viewport
    // row cap for live-typing responsiveness; `capped=false` (blur
    // path) runs a full-fidelity query so leaving the filter bar
    // always shows the complete match set.
    void commit_filter(bool capped = false);

    // ---- Selection helpers ----
    void move_selection(long delta);
    void go_to(long row);
    void advance_from(long row);
    // Detail-pane n/p equivalent: move the list's primary row by
    // `delta` and explicitly repaint the detail pane. Used from
    // on_detail_key where focus is on the preview (so the normal
    // selection-changed chain that j/k relies on isn't guaranteed).
    void step_entry(long delta);

    // try_preset_key with the event's command_char already in hand.
    bool apply_preset(int ch);

    // ---- Count prefix ----
    // Vim-style `5j`: digits typed into the list or reader (the
    // character, so Shift+digit on AZERTY and the keypad count too)
    // accumulate in pending_count_. feed_count returns true if `ch`
    // was consumed as a digit; take_count returns the pending count
    // (0 if none) and clears it, so every non-digit key consumes it
    // whether or not it uses it.
    // `ch` is the event's command_char.
    bool feed_count(int ch);
    long take_count();

    // ---- Pane helpers ----
    void toggle_pane(const char *name);
    bool pane_shown(const char *name) const;
    // Reset the four side/bottom panes' MinSize to a small floor so
    // the user can drag any pane narrower than its construction
    // default. Must be called after every LoadPerspective (initial
    // load and Reset Layout), since the perspective string carries
    // MinSize and re-applying it would put the floors back.
    void loosen_pane_min_sizes();
    // Window geometry, AUI perspective and column layouts. write_
    // stores them as they are; save_ commits them from layout_save_
    // timer_ only when something changed, so a crash, kill or a
    // logout that skips on_close loses at most a few seconds.
    void write_layout_state();
    void save_layout_state();

    // ---- Events ----
    void on_wake(wxThreadEvent &);
    void on_frame_move_size(wxEvent &);
    void on_filter_text(wxCommandEvent &);
    void on_fetch_all(wxCommandEvent &);
    void on_reload_config(wxCommandEvent &);
    void on_edit_config(wxCommandEvent &);
    void on_show_config(wxCommandEvent &);
    void on_subscribe(wxCommandEvent &);
    void on_apply_autotags(wxCommandEvent &);
    void on_import_classic(wxCommandEvent &);
    void do_import_classic();  // deferred via CallAfter
    void on_reclaim_space(wxCommandEvent &);
    void on_purge_unsubscribed(wxCommandEvent &);
    void on_toggle_feeds(wxCommandEvent &);
    void on_toggle_preview(wxCommandEvent &);
    void on_toggle_log(wxCommandEvent &);
    void on_toggle_downloads(wxCommandEvent &);
    void on_toggle_activity(wxCommandEvent &);
    void on_reset_layout(wxCommandEvent &);
    // Clamp `level` (10% steps from the platform default), apply it
    // to the entry list and preview, persist it, and flash the size.
    void set_zoom(int level);
    void on_about(wxCommandEvent &);
    void on_quit(wxCommandEvent &);
    void on_close(wxCloseEvent &);
    void on_list_selected(wxDataViewEvent &);
    void on_list_activated(wxDataViewEvent &);
    // Drive a preview-pane refresh from whatever's currently the
    // primary row. Bound to wxEVT_DATAVIEW_SELECTION_CHANGED via
    // on_list_selected, but also called explicitly from
    // move_selection / go_to because programmatic Select() doesn't
    // fire that event on Windows or Linux (only on macOS).
    void sync_preview();
    // Show `e` in the preview through preview_entry_, a copy the frame
    // owns. EntryDetail keeps the pointer for later re-renders (image
    // arrivals, resize, theme change), and app_->entries is refilled
    // by every requery and re-sorted in place by a column click, so a
    // pointer into it would dangle or alias another entry. The copy is
    // replaced only when the entry changes, keeping the authors and
    // enclosures show_entry loaded. Returns true if that happened,
    // i.e. the pane rendered afresh.
    bool show_preview(const Entry *e);
    // Pass on a tag change to an entry, if it is the one previewed.
    void preview_tags_changed(const Entry &e);
    void on_list_context_menu(wxDataViewEvent &);
    void on_list_key(wxKeyEvent &);
    void on_filter_key(wxKeyEvent &);
    void on_pane_close(wxAuiManagerEvent &);

    // ---- Actions ----
    // Remove (unread=false) or add `unread` on the given rows in one
    // DB transaction, and repaint their rows and the preview subtitle.
    void set_unread(const std::vector<long> &rows, bool unread);
    // A tag write failed after the in-memory tags were already
    // changed: requery so memory matches the DB again, and say so.
    void tags_not_saved();
    void action_mark_read();
    void action_mark_unread();
    // Prompt for whitespace-separated tags and add them to (or with
    // add=false, remove them from) every selected entry. The + / -
    // keys, after the classic Elfeed bindings of the same name.
    void action_edit_tags(bool add);
    void action_open_in_browser();
    void action_copy_link();
    void action_download();
    // Prompt for a URL (pre-filled from clipboard when URL-shaped)
    // and enqueue it in the Downloads panel. Routes URLs with a
    // known media/document extension to the HTTP-direct path with a
    // generated filename; otherwise hands off to yt-dlp just like
    // the no-enclosure entry-download path.
    void action_download_url();

    Elfeed *app_;
    wxSearchCtrl *filter_ = nullptr;
    wxAuiManager mgr_;
    EntryList *list_ = nullptr;
    EntryDetail *detail_ = nullptr;
    FeedsPanel *feeds_ = nullptr;
    LogPanel *log_ = nullptr;
    DownloadsPanel *downloads_ = nullptr;
    ActivityPanel *activity_ = nullptr;

    // See show_preview. preview_shown_ is false while the pane shows
    // no entry.
    Entry preview_entry_;
    bool preview_shown_ = false;
    // Images landed while the preview was hidden. Reopening it on the
    // same entry hits show_entry's same-entry guard, so it must
    // re-render explicitly to pick them up.
    bool preview_images_stale_ = false;
    wxTimer fetch_refresh_timer_;
    bool fetch_dirty_ = false;
    // Resumes draining a fetch-result backlog. A timer rather than a
    // queued event or CallAfter: wx dispatches every pending event
    // before returning to native input, so those would not yield.
    wxTimer fetch_resume_timer_;
    int popup_depth_ = 0;
    // Whether the frame's last child focus went into the reader. See
    // fetch_refresh.
    bool reader_focused_ = false;
    // Set while we change the selection programmatically (requery's
    // restore, j/k/g/G, zoom), during which macOS fires
    // SELECTION_CHANGED for each Select; the caller renders the final
    // primary row itself, and on_list_selected must not take the echo
    // for a user click that ends visual mode.
    bool restoring_selection_ = false;

    // Coalesces preview re-renders for image arrivals. Each image is
    // fetched on its own thread with its own wake, and every render
    // decodes every cached image again, so one render per arrival is
    // quadratic in the entry's image count.
    wxTimer image_relayout_timer_;

    int menu_feeds_id_ = 0;
    int menu_preview_id_ = 0;
    int menu_log_id_ = 0;
    int menu_downloads_id_ = 0;
    int menu_activity_id_ = 0;

    // -1 when not in visual-selection mode. Otherwise the row that
    // was focused when the user pressed `v`: subsequent j/k/g/G
    // keep extending the list selection between this anchor and the
    // new cursor position. Cleared by Escape, by any row-acting
    // action (mark read/unread/open/copy/download), by requery
    // (which invalidates row indices), and by any selection change
    // we didn't make ourselves: mouse clicks, native paging keys,
    // Ctrl+A, a context-menu reselect.
    long visual_anchor_ = -1;

    // Count prefix typed so far, 0 when none. Shared by the list
    // and reader handlers since only one has focus at a time.
    long pending_count_ = 0;

    // True while a reader-mode key is being handled. advance_from
    // then marks the entry it lands on read: it goes straight into
    // the reader, same as n/p, so r/u/b/d there shouldn't leave the
    // next entry unread while n would have marked it.
    bool in_reader_key_ = false;

    // Text zoom of the entry list and preview, in 10% steps from the
    // platform default. Persisted in ui_state as "zoom".
    int zoom_level_ = 0;

    // Snapshot of the AUI perspective right after build_widgets has
    // applied the construction-time defaults but before any saved
    // perspective is loaded. Reset-layout restores this exact state.
    wxString default_perspective_;

    // Last known non-maximized / non-iconized window rect. Updated on
    // every move/resize; saved at close time so "quit while maximized,
    // relaunch, un-maximize" restores the previous floating window.
    wxRect normal_rect_;

    // Ticks the "last fetch: Nm ago" counter in the status bar when
    // nothing else is driving update_status. 60 seconds matches the
    // minute-level display resolution; past an hour the display
    // changes rarely enough that the interval is invisible.
    wxTimer status_timer_;

    // One-shot timer for flash_status: restores the regular status
    // text a couple seconds after a transient confirmation was shown.
    wxTimer flash_timer_;
    // A flash is on screen. Cleared by flash_timer_'s handler rather
    // than read from IsRunning(), whose state inside and after a
    // one-shot's notification isn't something to lean on.
    bool flashing_ = false;
    // tags_not_saved has a requery queued.
    bool tags_requery_pending_ = false;
    // on_close has run; Destroy() defers the delete, so queued
    // CallAfters can still arrive.
    bool closed_ = false;
    // Shown by update_status in place of the regular line, so a wake
    // or the minute tick can't erase it the way they would a plain
    // SetStatusText. Set by Edit Config; cleared by Reload Config or
    // the next key in the entry list, by which point the user is back
    // and has seen it. Flashes still show over it and revert to it.
    wxString sticky_status_;

    // Coalesces log_drain_to_db calls. Without it, every UI wake
    // (and there are many during a fetch storm) does its own
    // fsync-on-commit transaction. Firing every 5s keeps disk I/O
    // bounded; final drain happens at on_close so we don't lose
    // recent entries on a clean exit.
    wxTimer log_drain_timer_;

    // Periodic save_layout_state. No portable event reports a column
    // width drag, so polling and comparing is the reliable trigger.
    wxTimer layout_save_timer_;

    // Debounces the filter bar's text-changed event so requery's
    // DB scan (potentially thousands of rows × 3 sub-queries for
    // tag/author/enclosure on a large imported DB) doesn't fire
    // per keystroke. Starts on every edit; the real commit runs
    // only when the user pauses typing for ~180 ms. Enter / Escape
    // / focus-out flush the pending commit immediately.
    wxTimer filter_debounce_;

    // Debounces refresh_feed_counts_soon. The recount scans every
    // unread entry, a tenth of a second or more with a large backlog,
    // so running it per r or n keystroke made a held key lag.
    wxTimer feed_counts_timer_;
};

#endif
