#ifndef ELFEED_ENTRY_DETAIL_HPP
#define ELFEED_ENTRY_DETAIL_HPP

#include <wx/panel.h>
#include <wx/timer.h>
#include "elfeed.hpp"
#include "image_cache.hpp"

class wxStaticText;
class wxHtmlWindow;
class wxMouseEvent;

// Right/bottom pane showing the focused entry: small header strip
// (title, feed · date · authors, link) followed by a wxHtmlWindow
// rendering the body content. All three header rows use
// wxST_ELLIPSIZE_* styles so the pane can be resized narrower than
// the full label width — important when a title or URL is long.
class EntryDetail : public wxPanel {
public:
    EntryDetail(wxWindow *parent, Elfeed *app);

    // Show the given entry. Pass nullptr to clear. The pointer is
    // cached so relayout() can re-render after images land from the
    // background cache. Callers must keep the pointed-to Entry alive
    // (typically app->entries[row]) until show_entry is called again.
    //
    // Content, authors and enclosures are loaded from the DB here on
    // demand — db_query_entries deliberately skips them during live
    // listing queries (they're not needed for the grid, and the
    // bodies and extra sub-queries multiplied typing latency). We
    // populate them right on the pointed-to Entry as a side effect.
    void show_entry(Entry *entry);

    // Re-render the currently-shown entry. Called after new image
    // bytes arrive in the cache so wxHtmlWindow picks them up. Scroll
    // position is preserved so the user's reading spot doesn't jump.
    void relayout();

    // True if the last render showed `url` as a placeholder or a
    // failure link, so a fetch result for it calls for relayout().
    // Late arrivals for an entry already left, or for an image this
    // one shows from the cache, would re-render for nothing.
    bool waits_on(const std::string &url) const;

    // Rebuild the subtitle's tag list after the caller changed e's
    // tags, if e is the entry on display. show_entry would skip it
    // as the same entry, and a full render would be wasted work.
    // Runs even while the pane is hidden: toggle_pane re-shows the
    // same entry, which hits that guard, so a stale "unread" would
    // otherwise survive into the reopened pane.
    void refresh_tags(const Entry &e);

    // Give keyboard focus to the HTML body (the only tabstop child).
    // Used by MainFrame when Enter is pressed in the listing to drop
    // the user into reader mode.
    void focus_body();

    // Scroll the HTML body by `lines` lines (negative = up). Called
    // from MainFrame::on_detail_key for j/k in reader mode — the
    // html window doesn't bind letter keys to scrolling, so we
    // have to drive it explicitly.
    void scroll_lines(int lines);

    // Scale the header labels and the HTML body to `zoom` times
    // their default sizes (1.0 is 100%). Keeps the reading position
    // at the same fraction of the document.
    void set_zoom(double zoom);

private:
    void on_link_click(wxMouseEvent &);
    // Open a link from the pane via open_in_browser, flashing a status
    // message instead when it is not a web link.
    void launch_link(const std::string &href);
    void render();  // rebuild HTML from current_ and push to body_
    void set_subtitle(const Entry &e);
    int fit_width() const;  // widest image body_ shows unshrunk
    int list_indent() const;  // HTML pixels each list level indents

    Elfeed *app_;
    wxStaticText *title_ = nullptr;
    wxStaticText *subtitle_ = nullptr;
    // Feed, date and authors, kept so refresh_tags can redo only the
    // tag list: the entry it gets may be a requery's fresh copy
    // that never had its authors loaded.
    std::string   subtitle_head_;
    wxStaticText *link_ = nullptr;
    std::string   link_url_;   // click target for link_
    wxHtmlWindow *body_ = nullptr;
    Entry        *current_ = nullptr;
    // Unzoomed sizes, captured at construction so zoom steps don't
    // compound on the current fonts.
    double        title_size_ = 0;
    double        text_size_ = 0;
    // Point size of body_'s normal HTML font, as set_zoom sets it.
    int           html_font_size_ = 0;
    // Identity of the entry last shown, copied rather than read
    // through current_, which may dangle or alias another entry
    // after app->entries is refilled.
    bool          shown_ = false;
    std::string   shown_ns_;
    std::string   shown_id_;
    // Which images the last render shrank to the pane depends on its
    // width then. A resize re-renders, debounced by fit_timer_, only
    // if the new width puts any of fit_.widths on the other side, or
    // changes at all when fit_.pinned.
    int      fit_width_ = 0;
    ImageFit fit_;
    wxTimer  fit_timer_;
};

#endif
