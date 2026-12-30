// Tests of astrala::fs (ports the traversal cases of tests/unit/test_engines.py test_zip_traversal_refused,
// the link cases of test_engines / test_round5_supply, and test_media's find_file("../alice/...") case).
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if ASTRALA_WINDOWS
#include <windows.h>
#include <winioctl.h>

#include <array>
#include <cstring>
#endif

#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "astrala/base/fs.hpp"
#include "mode_check.hpp"
#include "test.hpp"

using namespace astrala;
namespace stdfs = std::filesystem;

namespace {
#if ASTRALA_WINDOWS
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif
stdfs::path scratch() {
    const stdfs::path p = stdfs::path(ASTRALA_BASE_TEST_DATA) / "fs";
    std::error_code ec;
    stdfs::create_directories(p, ec);
    return p;
}
void touch(const stdfs::path& p, std::string_view data = "x") { (void)fs::write_file_atomic(p, data); }
}   // namespace

TEST(fs_safe_join_refuses_traversal) {
    fs::TempDir t(scratch());
    REQUIRE(t.ok());
    const auto root = t.path() / "root";
    REQUIRE(fs::create_directories(root).has_value());
    for (const char* name : {"../evil", "/abs/evil", "a/../../evil", "C:/evil", "a\\..\\..\\evil", "", "..", "x/..",
                             "\\evil", "c:evil"}) {
        auto r = fs::safe_join(root, name);
        CHECK(!r);
    }
    CHECK(!fs::safe_join(root, std::string_view("a\0b", 3)));
    CHECK(!fs::safe_join(root, std::string(5000, 'a')));
    auto ok = fs::safe_join(root, "a/./b//c.txt");
    REQUIRE(ok.has_value());
    CHECK(*ok == root / "a" / "b" / "c.txt");
#if ASTRALA_WINDOWS
    // Windows drops trailing dots and spaces ("..." would be the folder itself) and opens devices for CON, NUL, ...
    for (const char* name : {"...", "a.", "a ", "nul", "CON.txt", "com1", "lpt9.log", "a:b", "x/stream:$DATA", "a?b", "a*b",
                             "a<b", "a|b", "sub/aux"}) {
        CHECK(!fs::safe_join(root, name));
    }
    CHECK_EQ(std::string(fs::safe_join(root, "a:b").error().code), "forbidden");
    CHECK(fs::safe_join(root, "console.txt").has_value());
    CHECK(fs::safe_join(root, "com10").has_value());
    CHECK(!fs::is_safe_name("nul"));
    CHECK(!fs::is_safe_name("a."));
#else
    CHECK(fs::safe_join(root, "...").has_value());   // a name of three dots is a plain name
#endif
    CHECK(fs::safe_join(root, "./x").has_value());
    // Errors use stable codes.
    CHECK_EQ(std::string(fs::safe_join(root, "../x").error().code), "forbidden");
    CHECK_EQ(std::string(fs::safe_join(root, "").error().code), "invalid");
}

TEST(fs_safe_join_symlinks) {
    fs::TempDir t(scratch());
    REQUIRE(t.ok());
    const auto root = t.path() / "root";
    const auto outside = t.path() / "outside";
    REQUIRE(fs::create_directories(root / "sub").has_value());
    REQUIRE(fs::create_directories(outside).has_value());
    touch(outside / "secret.txt", "s");
    touch(root / "sub" / "in.txt", "i");
    std::error_code ec;
    stdfs::create_directory_symlink(outside, root / "out", ec);
#if ASTRALA_WINDOWS
    if (ec || !stdfs::exists(stdfs::symlink_status(root / "out"))) {   // Developer Mode or admin; Wine fakes them or an administrator on Windows (junctions are tested below)
        std::fprintf(stderr, "  skipped fs_safe_join_symlinks: cannot create symlinks here\n");
        return;
    }
#endif
    REQUIRE(!ec);
    stdfs::create_symlink("../../outside/secret.txt", root / "sub" / "rel_out", ec);
    stdfs::create_symlink("in.txt", root / "sub" / "rel_in", ec);
    stdfs::create_symlink("../outside/missing.txt", root / "dangling_out", ec);
    stdfs::create_symlink("loop", root / "loop", ec);
    // Chained links that each look fine alone (engines._links_stay_inside): sub/q -> .. ; sub/a -> q/..
    stdfs::create_directory_symlink("..", root / "sub" / "q", ec);
    stdfs::create_directory_symlink("q/..", root / "sub" / "a", ec);
    CHECK(!fs::safe_join(root, "out"));
    CHECK(!fs::safe_join(root, "out/secret.txt"));
    CHECK(!fs::safe_join(root, "out/new.txt"));
    CHECK(!fs::safe_join(root, "sub/rel_out"));
    CHECK(!fs::safe_join(root, "dangling_out"));
    CHECK(!fs::safe_join(root, "loop"));
    CHECK(fs::safe_join(root, "sub/rel_in").has_value());
    CHECK(fs::safe_join(root, "sub/q/sub/in.txt").has_value());   // q -> .. resolves to root itself: inside
    if (kWindows) CHECK(fs::safe_join(root, "sub/a/secret").has_value());   // Windows drops "q/.." by name: a -> sub
    else CHECK(!fs::safe_join(root, "sub/a/secret"));              // a -> q/.. -> root/.. : outside
    CHECK(fs::is_within(root, root / "sub" / "in.txt"));
    CHECK(fs::is_within(root, root));
    CHECK(!fs::is_within(root, root / "out" / "secret.txt"));
    CHECK(!fs::is_within(root / "sub", root / "subx"));   // component-wise, not a string prefix
    // open_beneath: no symlink anywhere is followed, even one that points inside.
    auto f = fs::open_beneath(root, "sub/in.txt", O_RDONLY);
    REQUIRE(f.has_value());
    CHECK_EQ(f->read_all().value_or(""), "i");
    CHECK_EQ(std::string(fs::open_beneath(root, "sub/rel_in", O_RDONLY).error().code), "forbidden");
    CHECK_EQ(std::string(fs::open_beneath(root, "out/secret.txt", O_RDONLY).error().code), "forbidden");
    CHECK_EQ(std::string(fs::open_beneath(root, "sub/q/sub/in.txt", O_RDONLY).error().code), "forbidden");
    CHECK_EQ(std::string(fs::open_beneath(root, "../outside/secret.txt", O_RDONLY).error().code), "forbidden");
    CHECK_EQ(std::string(fs::open_beneath(root, "nope.txt", O_RDONLY).error().code), "not_found");
    auto w = fs::open_beneath(root, "sub/new.txt", O_WRONLY | O_CREAT | O_EXCL, 0600);
    REQUIRE(w.has_value());
    CHECK(w->write_all("new").has_value());
    CHECK_EQ(fs::read_file(root / "sub" / "new.txt").value_or(""), "new");
    // A create through a symlinked directory is refused and creates nothing outside.
    CHECK(!fs::open_beneath(root, "out/created.txt", O_WRONLY | O_CREAT, 0600));
    CHECK(!stdfs::exists(outside / "created.txt"));
}

TEST(fs_names) {
    CHECK(fs::is_safe_name("owner"));
    CHECK(fs::is_safe_name("a.b-c_9"));
    for (const char* bad : {"", ".", "..", "../../etc", "a/b", "a b", "\xC3\xA9", "a\\b"}) CHECK(!fs::is_safe_name(bad));
    // is_windows_file_name: the same answer on every system
    for (const char* good : {"a", "a.txt", "console.txt", "com10", "lpt", "\xC3\xA9t\xC3\xA9", ".hidden", "a b"}) CHECK(fs::is_windows_file_name(good));
    for (const char* bad : {"", ".", "..", "a:b", "x:$DATA", "C:", "a/b", "a\\b", "a?", "a*", "a<b", "a>b", "a|b", "a\"b", "a\tb",
                            "a.", "a ", "nul", "NUL.txt", "con", "Aux.log", "prn", "com1", "LPT9.x", "COM\xC2\xB9", "conin$", "CONOUT$"}) {
        CHECK(!fs::is_windows_file_name(bad));
    }
    CHECK(!fs::is_safe_name(std::string(81, 'a')));
    CHECK(fs::is_safe_name(std::string(80, 'a')));
}

TEST(fs_atomic_write_read_modes) {
    fs::TempDir t(scratch());
    REQUIRE(t.ok());
    CHECK_MODE(t.path(), 0700u);
    const auto p = t.path() / "config.json";
    REQUIRE(fs::write_file_atomic(p, "one").has_value());
    CHECK_EQ(fs::read_file(p).value_or(""), "one");
    CHECK_MODE(p, 0600u);
    REQUIRE(fs::write_file_atomic(p, std::string(100000, 'z'), 0640).has_value());
    CHECK_EQ(fs::read_file(p).value_or("").size(), 100000u);
    CHECK_MODE(p, 0640u);
    CHECK_EQ(std::string(fs::read_file(p, 1000).error().code), "limit");
    std::size_t entries = 0;
    for (const auto& e : stdfs::directory_iterator(t.path())) {
        (void)e;
        ++entries;
    }
    CHECK_EQ(entries, 1u);   // no temp files left behind
    CHECK_EQ(std::string(fs::read_file(t.path() / "missing").error().code), "not_found");
    CHECK_EQ(std::string(fs::read_file(t.path()).error().code), "invalid");   // a directory
    // A symlink at the target is replaced, not followed.
    const auto victim = t.path() / "victim";
    touch(victim, "keep");
    std::error_code ec;
    stdfs::create_symlink(victim, t.path() / "link", ec);
    // Windows: symlinks need Developer Mode or an administrator, and Wine only pretends to make them.
    if (!ec && stdfs::exists(stdfs::symlink_status(t.path() / "link"))) {
        REQUIRE(fs::write_file_atomic(t.path() / "link", "new").has_value());
        CHECK_EQ(fs::read_file(victim).value_or(""), "keep");
        CHECK(!stdfs::is_symlink(t.path() / "link"));
        stdfs::create_symlink(victim, t.path() / "link2", ec);
        CHECK(!fs::read_file(t.path() / "link2", 100, false));
        CHECK(fs::read_file(t.path() / "link2", 100, true).has_value());
    } else {
        REQUIRE(kWindows);   // macOS and Linux always make symlinks
        std::fprintf(stderr, "  skipped symlink part of fs_atomic_write_read_modes: cannot create symlinks here\n");
    }
    CHECK(!fs::write_file_atomic(t.path() / "nodir" / "x", "y"));
    // Concurrent writers: the file always holds one complete version.
    {
        std::vector<std::jthread> writers;
        for (int i = 0; i < 4; ++i) {
            writers.emplace_back([&, i] {
                for (int k = 0; k < 20; ++k) (void)fs::write_file_atomic(p, std::string(1000, static_cast<char>('a' + i)));
            });
        }
    }
    const auto final_content = fs::read_file(p).value_or("");
    CHECK_EQ(final_content.size(), 1000u);
    CHECK(final_content == std::string(1000, final_content[0]));
}

TEST(fs_directories_and_space) {
    fs::TempDir t(scratch());
    REQUIRE(t.ok());
    const auto d = t.path() / "a" / "b" / "c";
    REQUIRE(fs::create_directories(d).has_value());
    CHECK_MODE(t.path() / "a", 0700u);
    CHECK_MODE(d, 0700u);
    CHECK(fs::create_directories(d).has_value());   // exists: fine
    touch(t.path() / "file");
    CHECK(!fs::create_directories(t.path() / "file" / "x"));
    REQUIRE(fs::set_mode(d, 0755).has_value());
    CHECK_MODE(d, 0755u);
    CHECK(fs::free_space(t.path()).value_or(0) > 0);
    CHECK(!fs::free_space(t.path() / "missing"));
    stdfs::path gone;
    {
        fs::TempDir inner(t.path());
        REQUIRE(inner.ok());
        gone = inner.path();
        touch(gone / "f");
        REQUIRE(fs::create_directories(gone / "x" / "y").has_value());
        fs::TempDir moved(std::move(inner));
        CHECK(moved.path() == gone);
    }
    CHECK(!stdfs::exists(gone));
#if ASTRALA_WINDOWS
    auto opened = fs::open_beneath(t.path(), "file", O_RDONLY);
    REQUIRE(opened.has_value());
    fs::Fd a = std::move(*opened);
#else
    fs::Fd a(::open(t.path().c_str(), O_RDONLY));
#endif
    CHECK(a.valid());
    fs::Fd b = std::move(a);
    CHECK(!a.valid());
    CHECK(b.valid());
}

#if ASTRALA_WINDOWS
// Junctions (mount-point reparse points) need no privilege on Windows, so the "no link is followed" rules are always
// checked with them, and with 8.3 short names where the volume makes them.
namespace {
// Makes `link` (a new empty folder) a junction to the absolute folder `target`. False if the file system refuses.
bool make_junction(const stdfs::path& link, const stdfs::path& target) {
    if (::CreateDirectoryW(link.c_str(), nullptr) == FALSE) return false;
    HANDLE h = ::CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const std::wstring print = stdfs::weakly_canonical(target).make_preferred().native();   // a reparse target knows no "/" and ".."
    const std::wstring subst = L"\\??\\" + print;
    // REPARSE_DATA_BUFFER, MountPointReparseBuffer form: tag, data length, reserved, then four USHORTs (substitute
    // offset/length, print offset/length) and the two NUL-terminated names.
    std::vector<std::byte> buf(8 + 8 + (subst.size() + 1 + print.size() + 1) * sizeof(wchar_t));
    const auto put16 = [&](std::size_t at, std::size_t v) {
        const auto x = static_cast<std::uint16_t>(v);
        std::memcpy(buf.data() + at, &x, 2);
    };
    const std::uint32_t tag = IO_REPARSE_TAG_MOUNT_POINT;
    std::memcpy(buf.data(), &tag, 4);
    put16(4, buf.size() - 8);
    put16(8, 0);
    put16(10, subst.size() * sizeof(wchar_t));
    put16(12, (subst.size() + 1) * sizeof(wchar_t));
    put16(14, print.size() * sizeof(wchar_t));
    std::memcpy(buf.data() + 16, subst.c_str(), (subst.size() + 1) * sizeof(wchar_t));
    std::memcpy(buf.data() + 16 + (subst.size() + 1) * sizeof(wchar_t), print.c_str(), (print.size() + 1) * sizeof(wchar_t));
    DWORD got = 0;
    const BOOL ok = ::DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, buf.data(), static_cast<DWORD>(buf.size()), nullptr, 0,
                                      &got, nullptr);
    (void)::CloseHandle(h);
    return ok != FALSE;
}
}   // namespace

TEST(fs_windows_junctions_and_names) {
    fs::TempDir t(scratch());
    REQUIRE(t.ok());
    const auto root = t.path() / "root";
    const auto outside = t.path() / "outside";
    REQUIRE(fs::create_directories(root / "sub").has_value());
    REQUIRE(fs::create_directories(outside).has_value());
    touch(outside / "secret.txt", "s");
    touch(root / "sub" / "in.txt", "i");
    if (make_junction(root / "out", outside)) {
        REQUIRE(make_junction(root / "sub" / "up", root));   // points inside, still never followed by open_beneath
        CHECK(!fs::safe_join(root, "out/secret.txt"));
        CHECK(!fs::safe_join(root, "out/new.txt"));
        CHECK(fs::safe_join(root, "sub/up/sub/in.txt").has_value());
        CHECK(!fs::is_within(root, root / "out" / "secret.txt"));
        CHECK_EQ(std::string(fs::open_beneath(root, "out/secret.txt", O_RDONLY).error().code), "forbidden");
        CHECK_EQ(std::string(fs::open_beneath(root, "out", O_RDONLY).error().code), "forbidden");
        CHECK_EQ(std::string(fs::open_beneath(root, "sub/up/sub/in.txt", O_RDONLY).error().code), "forbidden");
        CHECK(!fs::open_beneath(root, "out/created.txt", O_WRONLY | O_CREAT, 0600));
        CHECK(!stdfs::exists(outside / "created.txt"));
    } else {
        std::fprintf(stderr, "  skipped junction checks: this file system cannot make junctions (Wine)\n");
    }
    // Names Windows treats specially never reach the file system.
    CHECK_EQ(std::string(fs::open_beneath(root, "sub/in.txt:alt", O_RDONLY).error().code), "forbidden");
    CHECK_EQ(std::string(fs::open_beneath(root, "nul", O_WRONLY | O_CREAT, 0600).error().code), "invalid");
    CHECK_EQ(std::string(fs::open_beneath(root, "sub/in.txt.", O_RDONLY).error().code), "invalid");
    // Plain opens still work, including create, truncate and append.
    auto w = fs::open_beneath(root, "sub/w.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    REQUIRE(w.has_value());
    CHECK(w->write_all("abc").has_value());
    w->reset();
    auto a = fs::open_beneath(root, "sub/w.txt", O_WRONLY | O_APPEND);
    REQUIRE(a.has_value());
    CHECK(a->write_all("def").has_value());
    a->reset();
    CHECK_EQ(fs::read_file(root / "sub" / "w.txt").value_or(""), "abcdef");
    auto tr = fs::open_beneath(root, "sub/w.txt", O_WRONLY | O_TRUNC);
    REQUIRE(tr.has_value());
    tr->reset();
    CHECK_EQ(fs::read_file(root / "sub" / "w.txt").value_or("x"), "");
    CHECK(!fs::open_beneath(root, "sub/w.txt", O_WRONLY | O_CREAT | O_EXCL, 0600));
    CHECK_MODE(root / "sub" / "w.txt", 0600u);
    // An 8.3 alias of a long name (only where the volume generates short names) is refused.
    touch(root / "sub" / "averylongfilename.txt", "l");
    std::array<wchar_t, MAX_PATH> shortp{};
    const DWORD n = ::GetShortPathNameW((root / "sub" / "averylongfilename.txt").c_str(), shortp.data(), MAX_PATH);
    const stdfs::path sp(std::wstring(shortp.data(), n));
    if (n > 0 && n < MAX_PATH && sp.filename() != L"averylongfilename.txt") {
        const std::string alias = "sub/" + sp.filename().string();
        CHECK_EQ(std::string(fs::open_beneath(root, alias, O_RDONLY).error().code), "forbidden");
    } else {
        std::fprintf(stderr, "  skipped 8.3 alias check: this volume makes no short names\n");
    }
    // Atomic writes replace a junction at the target rather than writing through it.
    if (make_junction(t.path() / "jt", outside)) {
        const bool replaced = fs::write_file_atomic(t.path() / "jt", "x").has_value();
        if (replaced) CHECK_EQ(fs::read_file(t.path() / "jt", 100, false).value_or(""), "x");
        std::size_t outside_entries = 0;
        for (const auto& e : stdfs::directory_iterator(outside)) {
            (void)e;
            ++outside_entries;
        }
        CHECK_EQ(outside_entries, 1u);   // only secret.txt: nothing was written through the junction
    }
    // Log-style private files: owner-only.
    REQUIRE(fs::write_file_atomic(t.path() / "private.txt", "p").has_value());
    CHECK_MODE(t.path() / "private.txt", 0600u);
}
#endif
