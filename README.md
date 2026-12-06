# Elfeed2 : the Elfeed feed reader experience without Emacs

Standalone feed reader, successor to [Elfeed][elfeed]. The goal: replicate
the Elfeed experience without Emacs. Built with C++20, wxWidgets, SQLite3,
pugixml, cpp-httplib, and mbedTLS.

![](assets/screenshot.png)

The import feature (Elfeed > Import Classic Elfeed Index) loads your classic
Elfeed database into the Elfeed2 database so you can continue seamlessly. Like
the original Elfeed, the set of feeds to fetch is not stored in the database
but sourced from a hand-written configuration file. On the first run without a
configuration, Elfeed2 installs a sample configuration to get you started.
Update it with your favorite text editor: Elfeed > Edit Config opens it in
your text editor, Show Config File reveals it in the file manager, and Reload
Config applies your changes without restarting. Subscribe to Feed appends a
feed URL to the end of the configuration, reloads it, and fetches.

[Input and ideas are welcome][discussion] as the UI takes shape.

## Build

Requires CMake 3.25+ and a C++20 compiler. By default all dependencies
are fetched automatically (pinned versions, hermetic build):

    $ cmake -B build
    $ cmake --build build

Distribution packagers use system-installed dependencies (wxWidgets 3.2,
SQLite3, pugixml, OpenSSL, cpp-httplib) with `-DDEPS=LOCAL`. On Linux
the build also needs pkg-config and the GTK 3 development headers,
since keyboard handling calls GTK directly:

    $ cmake -B build -DDEPS=LOCAL
    $ cmake --build build
    $ cmake --install build --prefix /usr

On Linux the install step places the binary in `bin/`, a desktop entry
in `share/applications/`, and the icon in the hicolor theme under
`share/icons/`.

`DEPS=LOCAL` builds use OpenSSL for TLS (universally available wherever
cpp-httplib is packaged); the bundled `DEPS=FETCH` build uses a pinned
mbedTLS to keep the self-contained binary smaller and avoid an OpenSSL
runtime dependency. On Debian or Ubuntu install these dependencies:

    $ apt install libcpp-httplib-dev libgtk-3-dev libpugixml-dev libsqlite3-dev libwxgtk3.2-dev

To cross-compile a self-contained Windows binary on Linux or macOS using
Mingw-w64:

    $ cmake -B build -DCMAKE_TOOLCHAIN_FILE=cmake/Toolchain-Mingw64.cmake
    $ cmake --build build

On Windows, HTTP goes through WinHTTP, which needs Windows 8.1 or later
to work fully. On older versions a feed gzipped without being asked
fails with an error saying so, the user's proxy settings are ignored
in favor of the machine-wide WinHTTP proxy, and Windows 7 and 8.0 don't
offer TLS 1.2 by default, which most servers now require.

## Configuration and command line

    $ elfeed2 [-h] [-d|--db PATH] [-c|--config PATH]

By default, the database lives at the platform's user data directory:

* macOS: `~/Library/Application Support/elfeed2/elfeed.db`
* Windows: `%APPDATA%\elfeed2\elfeed.db`
* Linux: `~/.local/share/elfeed2/elfeed.db`

If `XDG_DATA_HOME` is set, the database is at
`$XDG_DATA_HOME/elfeed2/elfeed.db` instead, on all systems.

On all systems, configuration is at:

    $XDG_CONFIG_HOME/elfeed2/config
    ~/.config/elfeed2/config

Override either with `--db` and `--config`. Useful for running a test or
scratch instance alongside your real one — the single-instance guard is
per-DB, so multiple instances against different databases don't conflict.

The configuration is a line-oriented format similar to `ssh_config`.
Directives are `keyword value` and blank lines are cosmetic. A comment
is a `#` followed by whitespace or the end of the line, at the start of
a line or after whitespace, so `#`-prefixed values like `#f9f` aren't
mistaken for comments. A line such as `#https://...`, with no space
after the `#`, is not a comment: Elfeed2 ignores it (and the body of a
feed commented out that way) and logs a warning.

**Nothing in the configuration is entered into the database.** The
database only contains run-time data, such as fetched feed data and UI
state.

### Global settings

    download-dir          ~/Downloads      # ~ expands to your home
    yt-dlp-program        yt-dlp
    yt-dlp-arg            --no-warnings    # repeatable
    yt-dlp-arg            --embed-metadata
    default-filter        @6-months-ago +unread
    max-connections       16
    fetch-timeout         30               # seconds, per network wait
    max-download-failures 5                # then mark "failed" until Retry
    log-retention-days    90               # DB log history kept across runs

`fetch-timeout` bounds each wait on a feed's server: connecting, and
each read or write. A fetch still going after ten times that, across
any redirects, is abandoned, so a server trickling bytes can't hold a
connection slot forever.

`ca-file PATH` names a PEM bundle of the certificate authorities
trusted for HTTPS (feeds, images, direct downloads), replacing the
system bundle Elfeed2 otherwise finds on its own: `/etc/ssl/cert.pem`
on macOS (not the Keychain, so a root added there is not trusted until
it is in such a file) or the distribution's bundle on Linux. Use it for
a private CA or a TLS-inspecting proxy; include the public roots too if
other feeds still need them. `~` expands, a reload re-reads the file
(so a newly added root or a file created later takes effect), and if
the file is missing the system bundle is used and the log says so.
Windows ignores it, since WinHTTP uses the Windows certificate store,
where such roots belong. Subprocesses such as yt-dlp and curl don't
read it; see `setenv` below.

    ca-file ~/certs/corp-and-public.pem

### Feeds

A line whose first token contains `://` opens a new feed stanza. Lines
after it apply to that stanza until the next URL line. `title` overrides
the feed's self-declared title; `tag` adds autotags (one or more per line,
repeatable).

    https://nullprogram.com/feed/
      title null program
      tag   blog programming

    https://example.com/comic/feed/
      tag comic webcomic

Indentation is cosmetic, and the parser doesn't require it.

A feed's first tag is its category: the Feeds panel lists feeds in
sections under a bold header per category (`blog` and `comic` above),
sorted by name, with untagged feeds last under *(untagged)*, a label
with no filter of its own. A header's Unread count is the unread
entries carrying its tag, and its context menu offers Mark All as Read
for them. Uncheck "Group by Category" in the panel's context menu for a
flat list; a config without tags is always flat.

An entry belongs to the feed that first fetched it, and stays with it
while that feed is in the config. When you replace a feed's URL, an
entry the new URL also serves moves over on its next fetch, and the
rest of the old URL's history follows at the next launch or Reload
Config, given evidence that the two are one feed: the old URL
redirected to the new one (the Log's "consider updating config"), the
new one served an entry stored under the old, or both name the same
YouTube channel, as when a channel or `user=` feed gives way to that
channel's uploads playlist.

Removing a feed from the config deletes nothing: its entries stay in
the database, searchable and listed by filters as before. Elfeed >
Purge Unsubscribed Feeds deletes them, along with the feed records,
for every feed the config no longer names, after a confirmation that
gives the counts, the largest of those feeds, and the tags other than
`unread` and the config's that would go with them. There is no undo.
It first moves history to replacing URLs as above, and spares entries
stored under the URL a configured feed redirects to, but a replaced
URL with no evidence tying it to the new one is purged, so check the
list for a feed you still read. A tag such as `star` on an entry that
a configured feed also has under the same link carries over to that
copy. With no feeds in the config at all, it refuses. Deleting alone
doesn't shrink the file; the confirmation's "Reclaim disk space
afterwards", on by default, runs Reclaim Disk Space too, which also
empties the preview image cache.

Known limitations, both inherited from how classic Elfeed identifies
entries (the feed URL's host plus the entry's own id):

* Two subscribed feeds on one host that share entries, such as a
  YouTube channel and one of its playlists, share one copy of each.
  Whichever feed fetched it first owns it, so the other feed's Unread
  count and `==` filter leave it out and its `tag` lines never apply.
* Classic Elfeed lower-cases that host and Elfeed2 does not, so after
  an import, a feed whose URL has upper-case letters in its host
  fetches its current entries again as new, unread copies.

### Tag rules

`tag-title REGEX TAG` and `tag-link REGEX TAG` add `TAG` to a new entry
whose title or link matches `REGEX`. Write the tag as `-TAG` to remove it
instead: `-unread` marks matching entries as read on arrival. Rules inside
a feed stanza apply to that feed; rules before the first stanza apply to
every feed. Matching is case-insensitive, and patterns are Perl-style
regular expressions. The final token is the tag, so a pattern may contain
spaces, but not a `#` set off by whitespace, which starts a comment.

    tag-title \bsponsored\b junk

    https://www.youtube.com/feeds/videos.xml?channel_id=UCbtwi4wK1YXd9AyV_4UcE6g
      tag-link  /shorts/ -unread
      tag-title ^live: live

Rules run in order after `tag`, global rules first, and only when an entry
is first seen: changing a rule doesn't retag entries already fetched.

Autotags are first-sight too, so a newly added `tag` line leaves older
entries untouched. Elfeed > Apply Feed Tags to Old Entries adds each
feed's current autotags to all of its stored entries. It doesn't re-run
tag rules, so it restores any autotag you removed by hand or that a
`-TAG` rule stripped.

### Aliases (macros)

An `alias NAME TEMPLATE` directive defines a shortcut. Using the alias
name in place of a URL expands `{}` in the template with the rest of the
line:

    alias youtube https://www.youtube.com/feeds/videos.xml?channel_id={}
    alias reddit  https://old.reddit.com/r/{}/.rss

    youtube UCq8ZAAsI89IoJ-fn1gYpO3g
      title            Kurzgesagt After Dark
      tag              youtube history

    reddit C_Programming
      tag programming

### Per-tag colors

A `color TAG #RRGGBB` (or `#RGB` shorthand) directive tints entries in the
listing whose tag list includes `TAG`. The first directive matching an
entry wins, so order them by priority.

    color youtube #ff99ff
    color news    #88c0d0
    color hn      #d08770

Foreground only (not background), applied on top of the default styling
including bold for unread entries.

### Handlers

A `handler TAG PROGRAM ARGS...` directive makes `b` (and Open in
Browser) run `PROGRAM` instead of the browser for entries tagged `TAG`.
`{}` in an argument stands for the entry's link; with no `{}` the link
is appended as the last argument. The first directive matching an entry
wins, so order them by priority. Combined with a tag rule, this sends
links matching a pattern to a program:

    tag-link youtube\.com video
    handler  video mpv {}

The program is run directly, not through a shell, so shell syntax like
pipes or `$VAR` doesn't apply, and the link arrives as one argument.
That protection is lost if the program is itself a shell or command
interpreter, such as `cmd /c start`, `powershell -Command` or `sh -c`:
it re-parses the link, and a link containing `&` or `;` can run a
command of the feed's choosing. Double quotes group a path containing
spaces:

    handler video "C:\Program Files\mpv\mpv.exe" --fs {}

On Windows a handler is refused if its program is `cmd`, `powershell`
or `pwsh`, or a `.bat` or `.cmd` file, which Windows runs through
`cmd.exe`; `yt-dlp-program` is checked the same way. That list can't
name every interpreter (`wscript`, `wsl`, `sh -c` elsewhere), so don't
point a handler at any program that treats its arguments as a script.
A GUI app launched from Finder or a desktop menu may have a sparse
`PATH`, so if the program isn't found, give its full path or extend
`PATH` with `setenv` (below).

Only `http` and `https` links are passed to a handler. Entries are
marked read as with the browser. If the program can't be started, the
status bar and log say so; Elfeed2 does not fall back to the browser.

### Environment

A `setenv NAME VALUE` directive sets a process-wide environment
variable at config-load time. Subprocesses (yt-dlp, ffmpeg, curl)
inherit it. `$NAME` and `${NAME}` in `VALUE` expand against the
current environment, so prepend / append idioms read naturally:

    setenv PATH /opt/local/bin:$PATH
    setenv REQUESTS_CA_BUNDLE /Users/me/extra-cas.pem
    setenv HTTP_PROXY http://proxy.example.com:8080

On macOS the Homebrew bin matching the host architecture
(`/opt/homebrew/bin` on Apple Silicon, `/usr/local/bin` on Intel)
is prepended to `PATH` automatically at startup, so Spotlight-
launched instances find tools the same way a Terminal launch does.
Use `setenv` for additional locations or non-default Homebrew
prefixes.

A reload starts from the environment Elfeed2 was launched with: each
variable a `setenv` line touched is restored first, so removing a line
undoes it, and `setenv PATH /x:$PATH` doesn't prepend again on every
reload.

### Filter presets

A `preset KEY FILTER` directive binds a single key to a filter string.
While the entry list, feeds, or preview pane has focus, pressing that
key jumps the filter bar (and the listing) to that filter. User presets
take precedence over built-in keys, so a rebind replaces the built-in
of the same letter.

The key is the character typed, whatever the keyboard layout, so
`preset !` fires on Shift+1 on a US keyboard and on the `!` key on a
French one. Letters are case-sensitive and follow Shift, not Caps
Lock. Keys typed with AltGr (or Option on macOS) work too, but keys
held with Ctrl, Cmd or Alt never trigger a preset, and the key must
be an ASCII character.

    preset h @1-month +unread
    preset t @1-month +youtube
    preset T @1-month -youtube

## Usage

### Filter syntax

The filter bar controls which entries are displayed. Press **s** or
**/** to edit the filter, and **Enter** or **Escape** to submit it and
return to the list. Tokens are space-separated:

| Prefix | Meaning                            | Example               |
|--------|------------------------------------|-----------------------|
| `+`    | Must have tag                      | `+unread`             |
| `-`    | Must not have tag                  | `-junk`               |
| `@`    | Age limit                          | `@6-months-ago`       |
| `@`    | Age range                          | `@1-year-ago--1-week` |
| `#`    | Limit result count                 | `#50`                 |
| `=`    | Feed URL or title contains         | `=example.com`        |
| `==`   | Exactly this feed                  | `==example.com/feed/` |
| `~`    | Feed URL or title must not contain | `~spam.example`       |
| `!`    | Must not match                     | `!sponsor`            |
| (bare) | Must match                         | `linux`               |

`=` and `~` ignore case and match substrings, not regular
expressions, since feed URLs are full of regex metacharacters. `==`
names one feed by its URL, exactly, with the `scheme://` optional;
`=` and `==` terms OR together. A bare term that is a plain word
(letters, digits and `_`) matches a whole word in the entry's title,
link or content, where content means the text a reader sees, not its
HTML: `class` doesn't match every `<p class="...">`, and `cafe` finds
`Caf&eacute;`. (The first launch after upgrading from a version that
indexed the HTML rebuilds the search index once, with a progress
dialog; Elfeed > Reclaim Disk Space then returns the space the old
index used.) Any other bare term is a case-insensitive regular
expression over the title and link. A `!` term hides entries whose
title or link it matches, ignoring case: a substring for a plain word
(`!sponsor` also hides "Sponsored"), a regular expression otherwise.
It never looks at the content. A regular expression sees only the
first 512 bytes of the title and of the link, so a pattern like
`\w+ing` can't stall the list on a feed with enormous titles.

Age units: `year`/`y`, `month`/`mo`/`M`, `week`/`w`, `day`/`d`,
`hour`/`h`, `min`/`m`, `sec`/`s`. Suffixes like `-ago` and `-old` are
ignored. Either age may instead be a date, `YYYY-MM-DD`, meaning local
midnight: `@2024-01-01` is everything since New Year's Day 2024, and
`@2024-01-01--2024-07-01` the first half of that year.

Selecting a feed in the Feeds panel (click or arrow keys), or the
entry context menu's "Filter to This Feed", replaces the `=` and `==`
terms with a `==` term, so `@6-months-ago +unread` becomes
`@6-months-ago +unread ==example.com/feed/`. Being exact, it leaves
out `example.com/feed/podcast/`, which `=example.com/feed/` would
include. Selecting a category header instead swaps in its tag,
`@6-months-ago +unread +blog`. Both kinds of pick also drop any
category `+tag` (a tag that is some feed's first tag), grouped or not,
since categories don't combine; other terms stay as they are. The
panel's pinned *(all feeds)* row removes both. Double-click or Enter
on a feed also moves focus to the entry list.

### Listing keys

| Key         | Action                                   |
|-------------|------------------------------------------|
| `j` / `k`   | Move cursor down / up                   |
| `g` / `G`   | Jump to first / last entry               |
| `Enter`     | Mark read, focus preview (reader mode)   |
| `b`         | Open link in browser, or its handler     |
| `y`         | Copy entry link to clipboard             |
| `u`         | Mark unread (advances cursor)            |
| `r`         | Mark read (advances cursor)              |
| `+` / `-`   | Add / remove tags (prompts)              |
| `Ctrl+L`    | Re-apply filter (re-query)               |
| `v`         | Toggle visual selection                  |
| `Ctrl+A`    | Select all entries                       |
| `s` / `/`   | Edit filter                              |
| `f`         | Fetch all feeds                          |
| `d`         | Download enclosure, else link via yt-dlp |
| `D`         | Toggle Downloads panel                   |
| `l`         | Toggle Log panel                         |
| `Escape`    | Clear selection                          |

Visual selection (`v`) anchors at the focused row; subsequent `j`, `k`,
`g`, `G` extend the selection from the anchor to the new cursor. Any
row-acting key (`u`, `r`, `+`, `-`, `b`, `y`, `d`) runs against the
whole range and then exits visual mode; `Escape` or `v` again also
exits.

`Enter` or double-clicking a row marks that one entry read without
moving the cursor, like classic Elfeed's `RET`; merely selecting a row
leaves it unread. With the preview pane hidden, focus stays in the
listing.

`+` and `-` prompt for one or more space-separated tags and add them
to, or remove them from, the selected entries; the same actions are in
the entry's right-click menu. Favorites are just a tag: press `+` and
enter `star`, then bind a key to the starred view with `preset S +star`.

A number typed before `j` or `k` moves that many rows (`5j`), and
before `g` or `G` jumps to that row (`20G`). The pending count shows in
the status bar; `Escape` cancels it. In the entry detail pane, counts
apply to `j`, `k`, `n`, and `p`. A `preset` bound to a digit takes
that digit away from counting. Keypad digits count too.

Single-key commands follow the character typed, so on a German
keyboard `/` is Shift+7 and on AZERTY the digits need Shift. On
Cyrillic, Greek and other non-Latin layouts, letter commands stay on
the Latin letter of each key.

### Filter editing keys

| Key         | Action                                   |
|-------------|------------------------------------------|
| `Enter`     | Submit filter and return to the list     |
| `Escape`    | Submit filter and return to the list     |
| `Backspace` | Delete character                         |
| `Ctrl+W`    | Delete word                              |

While an input method is composing (a CJK conversion, say), `Enter`
and `Escape` go to it instead.

### Entry detail keys

| Key            | Action                                   |
|----------------|------------------------------------------|
| `q` / `Escape` | Return to listing                        |
| `j` / `k`      | Scroll body down / up                    |
| `n` / `p`      | Next / previous entry (marks it read)    |
| `b`            | Open link in browser, or its handler     |
| `y`            | Copy link to clipboard                   |
| `d`            | Download enclosure, else link via yt-dlp |
| `r` / `u`      | Mark read / unread (advances)            |
| `+` / `-`      | Add / remove tags (prompts)              |

Any entry the reader moves to is marked read, whether by `n`/`p` or by
the advance after `b`, `d`, `r` or `u`, since it's now on screen being
read. Entries skipped by a count (`3n`) are never shown and stay unread.
Stepping back to an entry just marked with `u` marks it read again; use
`u` from the listing to leave an entry for later.

Images in the body are fetched in the background and cached. Those
wider than the preview shrink to fit it, and clicking a shrunk image
opens the original in the browser. An image too large to decode
quickly (over 1 MiB, or a huge pixel count) appears as a link to the
original instead. `inline-images no` in the config skips fetching them
altogether.

### Zoom

The View menu scales the text of the entry list and the preview pane,
from whichever pane has focus. `Ctrl` is `Cmd` on macOS. The zoom is
remembered across runs.

| Key                       | Action                          |
|---------------------------|---------------------------------|
| `Ctrl+=` / `Ctrl+Shift+=` | Zoom in (10% steps, up to 200%) |
| `Ctrl+-`                  | Zoom out (down to 50%)          |
| `Ctrl+0`                  | Actual size                     |

### Download manager

Elfeed2 can download enclosures (e.g. podcasts) using its built-in HTTP
client. Titles are automatically generated from the entry date and title.
Media entries (e.g. YouTube feed items) download with [yt-dlp][]. All are
managed in a common download manager. Pressing `d` on an entry takes the
appropriate download action and registers it in the download manager.


[discussion]: https://github.com/skeeto/elfeed2/discussions
[elfeed]: https://github.com/skeeto/elfeed
[yt-dlp]: https://github.com/yt-dlp/yt-dlp
