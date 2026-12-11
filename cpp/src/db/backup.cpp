// Backups and checks. Python reference: astrala/dataops.py (_snapshot_db: `live.backup(out)`, apply: `con.backup(live)`,
// _private: chmod 0600; integrity checks on staged databases).
#include "astrala/db/backup.hpp"

#if ASTRALA_WINDOWS
#include "private_file_windows.hpp"
#else
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <cerrno>

#include <chrono>
#include <format>
#include <memory>
#include <random>
#include <system_error>
#include <thread>

#include "astrala/db/database.hpp"

namespace {

// Moves `from` to `to` only if `to` does not exist (errno EEXIST otherwise), atomically.
bool move_no_replace(const std::filesystem::path& from, const std::filesystem::path& to) {
#if ASTRALA_WINDOWS
    // MoveFileExW without MOVEFILE_REPLACE_EXISTING refuses an existing destination (any kind, reparse points too).
    if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH) != 0) return true;
    const DWORD e = ::GetLastError();
    errno = (e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS) ? EEXIST : EIO;
    return false;
#elif ASTRALA_MACOS
    return ::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0;
#else
    if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) return true;
    if (errno != EINVAL && errno != ENOSYS && errno != ENOTSUP) return false;
    // A file system without RENAME_NOREPLACE: link() refuses an existing name just the same.
    if (::link(from.c_str(), to.c_str()) != 0) return false;
    (void)::unlink(from.c_str());
    return true;
#endif
}

}   // namespace

namespace astrala::db {

namespace {

struct FinishBackup {
    void operator()(sqlite3_backup* b) const noexcept { sqlite3_backup_finish(b); }
};

// Creates `dest` exclusively with mode 0600 (refuses an existing file or a symlink).
Status create_new_private(const std::filesystem::path& dest) {
#if ASTRALA_WINDOWS
    winpriv::Handle h(winpriv::open_private(dest, winpriv::Open::kCreateNew));
    if (!h.valid()) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) return fail("invalid", "the backup destination already exists", 409);
        return fail("io", "cannot create the backup file", 500);
    }
    return {};
#else
    const int fd = ::open(dest.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST) return fail("invalid", "the backup destination already exists", 409);
        return fail("io", "cannot create the backup file", 500);
    }
    ::fchmod(fd, 0600);
    ::close(fd);
    return {};
#endif
}

// Copies all pages from `from` (schema "main") into `to` (schema "main").
Status copy_pages(sqlite3* to, sqlite3* from) {
    std::unique_ptr<sqlite3_backup, FinishBackup> b(sqlite3_backup_init(to, "main", from, "main"));
    if (!b) return std::unexpected(sqlite_error(sqlite3_errcode(to), sqlite3_errmsg(to)));
    int retries = 0;
    for (;;) {
        const int rc = sqlite3_backup_step(b.get(), kBackupPagesPerStep);
        if (rc == SQLITE_DONE) break;
        if (rc == SQLITE_OK) continue;
        if ((rc & 0xFF) == SQLITE_BUSY || (rc & 0xFF) == SQLITE_LOCKED) {
            if (++retries > kBackupBusyRetries) return fail("busy", "the database stayed locked during the backup", 503);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        return std::unexpected(sqlite_error(rc, sqlite3_errstr(rc)));
    }
    const int rc = sqlite3_backup_finish(b.release());
    if (rc != SQLITE_OK) return std::unexpected(sqlite_error(rc, sqlite3_errmsg(to)));
    return {};
}

Result<std::vector<std::string>> check(Database& db, std::string_view pragma) {
    auto rows = db.query(std::format("PRAGMA {}({})", pragma, kIntegrityMaxErrors));
    if (!rows) return std::unexpected(rows.error());
    std::vector<std::string> out;
    for (const auto& r : *rows) {
        const auto* t = r.at(0).as_text();
        out.emplace_back(t != nullptr ? *t : std::string("?"));
    }
    return out;
}

}   // namespace

Status backup_to(Database& source, const std::filesystem::path& dest) {
    if (auto st = create_new_private(dest); !st) return st;
    auto out = Database::open(dest, OpenOptions{.create = false, .app_pragmas = false});
    if (!out) {
        std::error_code ec;
        std::filesystem::remove(dest, ec);
        return std::unexpected(out.error());
    }
    Status st;
    {
        auto lock_src = source.hold();
        auto lock_dst = out->hold();
        st = copy_pages(out->handle(), source.handle());
        // The copy carries the live file's WAL flag; a standalone file uses a rollback journal (dataops does the same).
        if (st) {
            auto j = out->execute("PRAGMA journal_mode=DELETE");
            if (!j) st = std::unexpected(j.error());
        }
    }
    out->close();
    if (!st) {
        std::error_code ec;
        std::filesystem::remove(dest, ec);
    }
    return st;
}

Status restore_from(Database& dest, const std::filesystem::path& source) {
    auto in = Database::open(source, OpenOptions{.read_only = true, .create = false, .app_pragmas = false});
    if (!in) return std::unexpected(in.error());
    auto lock_dst = dest.hold();
    if (dest.in_transaction()) return fail("invalid", "cannot restore inside a transaction", 500);
    auto lock_src = in->hold();
    return copy_pages(dest.handle(), in->handle());
}

namespace {

// The path as UTF-8 for SQLite (POSIX: its bytes as they are; Windows: converted from UTF-16).
std::string path_utf8(const std::filesystem::path& p) {
#if ASTRALA_WINDOWS
    const auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
#else
    return p.string();
#endif
}

// A fresh private folder (0700) next to the backup: mkdtemp, or on Windows a random name created with an owner-only
// DACL (CreateDirectoryW fails on an existing name, so nobody else's folder is reused).
Result<std::filesystem::path> make_private_tempdir(const std::filesystem::path& parent) {
#if ASTRALA_WINDOWS
    std::random_device rd;
    for (int attempt = 0; attempt < 16; ++attempt) {
        const auto name = std::format(".astrala-vacuum-{:08x}{:08x}", rd(), rd());
        const auto dir = parent / name;
        if (winpriv::create_private_dir(dir)) return dir;
        if (::GetLastError() != ERROR_ALREADY_EXISTS) break;
    }
    return fail("io", "cannot create a temporary folder for the backup", 500);
#else
    std::string tmpl = (parent / ".astrala-vacuum-XXXXXX").string();
    if (::mkdtemp(tmpl.data()) == nullptr) return fail("io", "cannot create a temporary folder for the backup", 500);
    return std::filesystem::path(tmpl);
#endif
}

// chmod(p, 0600) (Windows: the owner-only DACL, set through a handle that does not follow a reparse point).
bool restrict_to_owner(const std::filesystem::path& p) {
#if ASTRALA_WINDOWS
    winpriv::Handle h(winpriv::open_private(p, winpriv::Open::kReadWrite));
    return h.valid() && winpriv::set_owner_only(h.get());
#else
    return ::chmod(p.c_str(), 0600) == 0;
#endif
}

}   // namespace

Status vacuum_into(Database& source, const std::filesystem::path& dest) {
    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::symlink_status(dest, ec))) return fail("invalid", "the backup destination already exists", 409);
    // VACUUM INTO refuses an existing file, so the copy is made inside a fresh 0700 folder next to dest (nobody else
    // can open it there), made 0600, then moved to dest without replacing anything (RENAME_EXCL).
    const auto parent = dest.has_parent_path() ? dest.parent_path() : std::filesystem::path(".");
    auto made = make_private_tempdir(parent);
    if (!made) return std::unexpected(made.error());
    const std::filesystem::path tmpdir = *made;
    const auto tmp = tmpdir / "copy.db";
    Status st;
    // The path is a bound parameter (VACUUM INTO takes an expression).
    if (auto r = source.execute("VACUUM INTO ?", {Value(path_utf8(tmp))}); !r) {
        st = std::unexpected(r.error());
    } else if (!restrict_to_owner(tmp)) {
        st = fail("io", "cannot restrict the backup file's permissions", 500);
    } else if (!move_no_replace(tmp, dest)) {
        st = errno == EEXIST ? fail("invalid", "the backup destination already exists", 409) : fail("io", "cannot move the backup into place", 500);
    }
    std::filesystem::remove_all(tmpdir, ec);
    return st;
}

Result<std::vector<std::string>> integrity_check(Database& db) { return check(db, "integrity_check"); }
Result<std::vector<std::string>> quick_check(Database& db) { return check(db, "quick_check"); }

Status verify_file(const std::filesystem::path& path) {
    auto db = Database::open(path, OpenOptions{.read_only = true, .create = false, .app_pragmas = false});
    if (!db) return std::unexpected(db.error());
    auto r = integrity_check(*db);
    if (!r) return std::unexpected(r.error());
    if (r->size() == 1 && (*r)[0] == "ok") return {};
    return fail("corrupt", r->empty() ? std::string("integrity check returned nothing") : (*r)[0], 500);
}

}   // namespace astrala::db
