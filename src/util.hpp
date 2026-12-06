#ifndef ELFEED_UTIL_HPP
#define ELFEED_UTIL_HPP

// Small utilities that hide platform differences: UTF-8-safe filesystem
// ops, local-time formatting, and feed-style date parsing. Callers use
// plain std::string / double so non-UI modules don't pull in wxWidgets
// headers in their own headers; the .cpp uses wxDateTime / wxFileName.

#include <functional>
#include <string>
#include <string_view>

class wxDataViewCtrl;
class wxString;
class wxWindow;

// ---- User agent ----

// The HTTP User-Agent we send for both feed fetches and direct
// downloads. Follows the "+URL" convention used by well-behaved
// readers/bots: identifies as a feed reader and points at the
// project page so webmasters investigating their logs can figure
// out what's hitting them.
std::string elfeed_user_agent();

// ---- Filesystem ----

// Open the file manager (Finder/Explorer/etc.) at `path`. On macOS
// (`open -R`) and Windows (`explorer /select,`) the file is
// highlighted in its containing folder; on other platforms there's
// no standard "reveal" verb so the parent directory is simply
// opened. Returns immediately (async).
void reveal_in_file_manager(const std::string &path);

// Quote one UTF-8 argument for a Windows command line so the CRT's
// splitting gives it back intact. For building the string handed to
// wxExecute's wxString overload: wx's argv flattening doesn't double
// the backslashes before a closing quote, so an argument like
// "--paths=D:\My Videos\" ate every argument after it, and its
// narrow overload decodes UTF-8 as the ANSI code page.
std::string msw_quote_arg(const std::string &arg);

// Create `path` and any missing parent directories. UTF-8 input; safe
// on Windows (routes through wxFileName::Mkdir so non-ASCII paths work).
// Returns true on success or if the directory already exists.
bool make_directory(const std::string &path);

// ---- User directories (UTF-8) ----
// wxApp must have called SetAppName() first so the returned paths
// include the app-specific suffix.

// Per-user data directory for this app (DB and similar app-managed
// state). $XDG_DATA_HOME/<app> on every OS when that variable is
// set; otherwise platform-native:
//   macOS:   ~/Library/Application Support/<app>
//   Windows: %APPDATA%\<app>
//   Linux:   ~/.local/share/<app>
std::string user_data_dir();

// Per-user config directory for this app (hand-edited text config).
// The same XDG-style cascade on every OS, so users can reach it from
// a terminal instead of digging under AppData or Library:
//   $XDG_CONFIG_HOME/<app>, else $HOME/.config/<app>,
//   else (Windows only) %USERPROFILE%\.config\<app>
// On Windows an existing %USERPROFILE% config beats a missing $HOME
// one, so a launch from an MSYS2/Cygwin shell finds the same file.
std::string user_config_dir();

// The user's home directory (e.g. for `~` expansion in config paths).
std::string user_home_dir();

// ---- Text decoding ----

// UTF-8 to wxString that substitutes U+FFFD for invalid bytes, where
// wxString::FromUTF8 would return an empty string. For text that
// comes from feeds or subprocesses unvalidated: titles, log lines.
wxString lossy_utf8(std::string_view s);

// ---- wxDataViewCtrl behaviour ----

// Turn off GtkTreeView's type-ahead search on GTK; a no-op elsewhere.
// Our key handlers skip the printable keys they don't bind, and GTK
// would open its search popup on each, matching against the first
// column. Persists across model Resets.
void dataview_disable_type_ahead(wxDataViewCtrl *ctrl);

// ---- wxDataViewCtrl column persistence ----

// wxDataViewCtrl::ClearColumns, minus a stale sort. On macOS the wx
// data source keeps its sort descriptors, holding raw pointers to the
// deleted columns, across ClearColumns, and every later Reset sorts
// through them.
void dataview_clear_columns(wxDataViewCtrl *ctrl);

// Serialize each column's title, current width, and hidden state into
// a single string. Entries appear in display-position order (which
// reflects any user drag-reordering), so the round-trip through
// dataview_apply_columns + a panel-side rebuild preserves ordering.
std::string dataview_serialize_columns(wxDataViewCtrl *ctrl);

// Whether every wxDataViewCtrl at or under `w` reports a positive
// width for each visible column. wxGTK reports 0 for a column it
// hasn't size-allocated yet (a control rebuilt by zoom or Reset
// Layout, or never shown); other ports always report a width.
bool dataview_columns_allocated(wxWindow *w);

// Apply a previously-serialized column state to `ctrl`. Only widths
// and hidden flags are applied here; panels that want to restore
// display order use dataview_parse_column_order to get titles in
// order and ClearColumns + re-append in that order.
void dataview_apply_columns(wxDataViewCtrl *ctrl, const std::string &saved);

// Parse just the column titles from a serialized cols string, in
// display order. Empty result if `saved` is empty or unparseable.
std::vector<std::string>
dataview_parse_column_order(const std::string &saved);

// Merge a saved column order with the panel's default order. The
// saved order takes precedence for titles the user has seen before;
// any titles only in `default_order` (e.g. columns added in a later
// release) are inserted at the position relative to the surrounding
// saved titles, mirroring where they sit in `default_order`. Titles
// in `saved` that aren't in `default_order` are dropped (no longer
// known to the panel).
std::vector<std::string>
dataview_merge_column_order(const std::vector<std::string> &saved,
                            const std::vector<std::string> &default_order);

// Pop up a context menu listing each column with a checkbox for its
// visibility. Toggling an item flips the column's hidden state and
// invokes `on_change` (typically used to persist the new state).
void dataview_show_column_menu(wxDataViewCtrl *ctrl,
                               const std::function<void()> &on_change);

// ---- wxDataViewCtrl sort persistence ----

// Current sort state, by model column index. col = -1 means no
// column is marked as the sort key (insertion / natural order).
struct DataViewSort {
    int  col = -1;
    bool ascending = true;
};

// Snapshot / restore the active sort key. Virtual list models don't
// sort themselves; the panel is expected to watch
// wxEVT_DATAVIEW_COLUMN_SORTED, read this state, re-order its
// backing vector, and call Reset() on its model.
DataViewSort dataview_current_sort(wxDataViewCtrl *ctrl);
std::string  dataview_serialize_sort(wxDataViewCtrl *ctrl);
void         dataview_apply_sort(wxDataViewCtrl *ctrl,
                                 const std::string &saved);

// ---- Time formatting (local time) ----

// True for a positive epoch before year 10000, the range every stored
// or formatted date must lie in. False for NaN and infinities, which a
// corrupt REAL column or an imported float like 1e999 can hold.
bool epoch_in_range(double epoch);

// Format `epoch` (Unix seconds, UTC) as local-time strings. Returns an
// empty string for input outside epoch_in_range().
std::string format_date(double epoch);          // "YYYY-MM-DD"
std::string format_datetime(double epoch);      // "YYYY-MM-DD HH:MM:SS"
std::string format_date_compact(double epoch);  // "YYYYMMDD"

// Human-friendly relative time: "just now", "5m ago", "3h ago",
// "2d ago", "4w ago", or a full date for anything older than a
// month. Returns "never" for a 0 / negative `epoch`.
std::string format_relative_time(double epoch);

// ---- Filename building ----

// Sanitize one path segment:
//   - 0x41-0x5A  (A-Z): lowercased
//   - 0x30-0x39, 0x61-0x7A  (0-9, a-z): kept as-is
//   - >= 0x80: passed through verbatim (UTF-8 bytes keep their shape)
//   - other 0-127: a run of such bytes becomes a single '_'
// Leading and trailing '_' are trimmed.
std::string sanitize_filename(const std::string &s);

// Map an HTTP Content-Type to a file extension (no leading dot). On
// miss, tries to pluck one from `url_fallback` (trailing .xxx, up to
// 5 ASCII alnum chars, before any '?' or '#'). On still-miss, "bin".
// Caller-provided type is lowercased before lookup; MIME parameters
// (";charset=...") are stripped.
std::string mime_to_extension(const std::string &mime_type,
                              const std::string &url_fallback = {});

// Given directory, base filename (no extension), and extension (no
// dot), return a full path that does not collide with an existing
// file. On collision, appends " (N)" before the dot, starting at 1,
// up to 999. The returned path may not yet exist; the caller opens
// it. Races between concurrent downloads are not handled — but our
// single-in-flight model means this isn't an issue in practice.
std::string disambiguate_path(const std::string &dir,
                              const std::string &base,
                              const std::string &ext);

// ---- URL handling ----

// Convert an IRI (RFC 3987 — URL containing UTF-8 multibyte
// characters, e.g. a Reddit /r/foo/comments/.../модифицированный)
// into a RFC 3986 URI by percent-encoding every byte ≥ 0x80.
// ASCII bytes (including the URL-reserved set: %, /, ?, #, &, etc.)
// pass through unchanged, which keeps the URL structure intact and
// makes the operation idempotent on already-encoded input.
//
// wxLaunchDefaultBrowser on macOS routes through NSURL / `open`,
// which insist on ASCII-only URIs. Most browsers do the IRI-to-URI
// dance themselves when you paste a URL, but the platform-launch
// APIs we hand them are stricter.
std::string iri_to_uri(const std::string &iri);

// Turn a feed-supplied link into a URI safe to hand to the OS: trims
// surrounding whitespace, applies iri_to_uri, requires an http(s)
// scheme (or mailto when `allow_mailto`), and percent-encodes the
// ASCII a URL can't legally hold raw. Returns false to refuse. The
// launchers treat their argument as "URL or local file", so anything
// else could open a local program, a UNC path, or an arbitrary
// protocol handler; scheme-less input is refused here rather than
// letting wx probe it as a file path.
bool web_uri(const std::string &link, std::string &out, bool allow_mailto);

// Open a feed-supplied link in the default browser through web_uri
// (mailto allowed). Returns false, launching nothing, if refused.
bool open_in_browser(const std::string &link);

// ---- Feed date parsing ----

// Parse an ISO 8601 / RFC 3339 date or datetime, honoring a Z or
// +hh[:mm] offset. Fields without a timezone are treated as UTC.
// Returns UTC epoch seconds, or 0 on parse failure or out-of-range
// fields.
double parse_iso8601(const std::string &s);

// Parse an RFC 822 / RFC 2822 date (used by RSS), honoring the
// timezone suffix, tolerant of the usual variants (full day and month
// names, +hh:mm, common zone names; a missing or unknown zone is
// UTC). Returns UTC epoch seconds, or 0 on parse failure or
// out-of-range fields. Thread-safe: no locale or local time involved.
double parse_rfc822(const std::string &s);

#endif
