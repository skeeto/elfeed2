#ifndef ELFEED_IMPORT_HPP
#define ELFEED_IMPORT_HPP

#include <string>

struct Elfeed;

struct ImportStats {
    int feeds_imported = 0;
    int entries_imported = 0;   // entries written, including existing ones
    int entries_existing = 0;   // of those, already in the DB: tags merged
    int entries_skipped = 0;    // malformed records, or no feed-id
    std::string error;          // empty on success; nothing was written
};

// Parse a Classic Elfeed index file (an Emacs Lisp s-expression) and
// merge its feeds and entries into the SQLite database, in a single
// transaction. Content blobs (stored externally by Classic Elfeed as
// elfeed-ref hashes) are skipped — new entries arrive with empty
// content. Entries Elfeed2 already has keep their content and gain
// classic's tags; `unread` stays only if both sides have it. Existing
// feed rows keep their fetch state.
//
// Only database rows are written: imported feeds are not subscribed
// and don't appear in the Feeds panel, and app->feed_titles is not
// touched. Runs on the UI thread; the caller must call
// db_load_feed_titles and requery afterwards.
ImportStats import_classic_elfeed(Elfeed *app, const std::string &path);

#endif
