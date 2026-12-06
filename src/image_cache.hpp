#ifndef ELFEED_IMAGE_CACHE_HPP
#define ELFEED_IMAGE_CACHE_HPP

#include <string>
#include <vector>

struct Elfeed;

// Rewrite `html` so every <img src="http(s)://..."> whose payload we
// already have in the cache becomes <img src="data:MIME;base64,...">.
// URLs NOT yet cached get a transparent placeholder (or, after a
// failed fetch, a link to the original) and are queued for
// background fetch; once the fetch lands, the UI thread re-renders
// the entry and the data URI takes over. UI-thread only.
//
// Images that would overflow `max_width` HTML pixels are set to fill
// their container instead (inside a table or list: max_width pixels,
// less `list_indent` per enclosing list level and each enclosing
// table's spacing, padding and border), and linked to the original
// if not already in a link; max_width <= 0 means unknown and fits
// nothing. `fit` reports what the result depends on, so the caller can
// tell which pane resizes would change it.
//
// Under `inline-images no` nothing is fetched or inlined, and the only
// change is to WIDTH and HEIGHT attributes that would make wx scale a
// bitmap into an absurdly large box.
struct ImageFit {
    std::vector<int> widths;  // pane width each shrinkable image needs
    bool pinned = false;      // some image is sized from max_width itself
};
std::string image_cache_inline(Elfeed *app, const std::string &html,
                               int max_width, int list_indent,
                               ImageFit *fit);

// Drain the worker->UI inbox and write any newly-downloaded image
// bytes into the DB cache table. Returns true if at least one new
// image was absorbed or newly failed (so the caller knows to
// re-render the preview).
// UI-thread only.
bool image_cache_process_results(Elfeed *app);

#endif
