#include "instance_lock.hpp"

#ifdef __WXMSW__
// snglinst.h's class definition is wrapped in
// `#if wxUSE_SNGLINST_CHECKER`, and that macro comes from
// wx/setup.h — which wx/app.h pulls in (via wx/defs.h). Without
// including wx/app.h first the class disappears and every use
// below is "incomplete type". The include order matters here.
#  include <wx/app.h>
#  include <wx/filename.h>
#  include <wx/snglinst.h>
#  include <wx/string.h>
#  include <wx/utils.h>
#  include <cinttypes>
#  include <cstdint>
#  include <cstdio>
#else
#  include <cerrno>
#  include <cstring>
#  include <fcntl.h>
#  include <sys/file.h>
#  include <unistd.h>
#  ifndef __APPLE__
#    include <wx/string.h>
#  endif
#endif

InstanceLock::InstanceLock() = default;

InstanceLock::~InstanceLock()
{
#ifdef __WXMSW__
    delete checker_;  // releases the named kernel mutex
#else
    // close(2) drops any flock held via this descriptor — the
    // kernel guarantees this happens on process exit too, so a
    // SIGKILL / crash / power loss all end up releasing the lock.
    if (fd_ >= 0) ::close(fd_);
#endif
}

#ifdef __WXMSW__
// The mutex is keyed on a name, not on the file, so every spelling of
// one DB path must reduce to the same string: absolute, no "." or "..",
// long names instead of 8.3, one separator style, one case (NTFS is
// case-insensitive). GetLongPathName only works on paths that exist,
// and on a first launch the DB file does not yet, so longify the
// directory and append the file name. Junctions and subst drives still
// alias; that would take a lock on the file itself.
static wxString canonical_db_path(const std::string &db_path)
{
    wxFileName fn(wxString::FromUTF8(db_path));
    fn.Normalize(wxPATH_NORM_DOTS | wxPATH_NORM_ABSOLUTE);
    wxFileName dir = wxFileName::DirName(fn.GetPath());
    dir.Normalize(wxPATH_NORM_LONG);
    wxFileName full(dir.GetPath(), fn.GetFullName());
    wxString s = full.GetFullPath();
    s.MakeLower();
    return s;
}
#endif

bool InstanceLock::try_acquire(const std::string &db_path)
{
#ifdef __WXMSW__
    // Named kernel mutex. wx builds the name from a user-supplied
    // string; we hash the DB path so two instances against
    // different DBs (e.g. a --db test override vs the default)
    // don't collide, and prefix with the user id so multi-user
    // systems don't share mutex namespace. FNV-1a rather than
    // std::hash: size_t is 32 bits on i686, and the name should not
    // depend on which build is running.
    std::string key = canonical_db_path(db_path).utf8_string();
    uint64_t h = 0xcbf29ce484222325u;
    for (unsigned char c : key) {
        h ^= c;
        h *= 0x100000001b3u;
    }
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016" PRIx64, h);
    wxString name = wxString::Format("elfeed2-%s-%s", wxGetUserId(), hex);
    auto *checker = new wxSingleInstanceChecker(name);
    if (checker->IsAnotherRunning()) {
        delete checker;
        return false;
    }
    checker_ = checker;
    return true;
#else
    // flock() on a "<db>.lock" sidecar file. We don't flock the DB
    // itself because SQLite uses POSIX fcntl byte-range locks on
    // specific regions of the DB, and on macOS flock(2) is
    // implemented atop fcntl — a whole-file flock can shadow
    // SQLite's locks. A separate sidecar sidesteps the question.
    std::string lock_path = db_path + ".lock";
#ifdef __APPLE__
    const char *open_path = lock_path.c_str();
#else
    // The same bytes db_open gives sqlite3_open, for the same reason:
    // wx made the directory with its name in the locale charset,
    // which under a legacy locale is not the UTF-8 db_path. Identity
    // under a UTF-8 or C locale.
    wxCharBuffer native = wxString::FromUTF8(lock_path).fn_str();
    const char *open_path = native.length() ? native.data()
                                            : lock_path.c_str();
#endif
    int fd = ::open(open_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        // Can't even create: permit run.
        warning_ = "cannot create " + lock_path + ": " +
                   std::strerror(errno) +
                   "; running without the single-instance guard";
        return true;
    }
    int rc;
    do rc = ::flock(fd, LOCK_EX | LOCK_NB);
    while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        // Only contention means another instance. Anything else
        // (ENOLCK on NFS without lockd, ENOTSUP on some mounts) is
        // the mechanism failing, which the header promises not to
        // turn into a refusal. SQLite's own locking may well fail on
        // the same filesystem, hence the log line.
        int err = errno;
        ::close(fd);
        if (err == EWOULDBLOCK || err == EAGAIN) return false;
        warning_ = "cannot lock " + lock_path + ": " +
                   std::strerror(err) +
                   "; running without the single-instance guard";
        return true;
    }
    fd_ = fd;
    return true;
#endif
}
