// The Mach-O reader and the bundle check of astrala-pack: real binaries parse with the right facts; truncated and
// bit-flipped binaries are refused without crashing (run under ASan/UBSan); every rule of the check fires on a
// small bundle built here (Python file, Python shebang, unsigned, not hardened, absolute or relative library paths,
// W+X segment, no stack protection, Python C API, entitlement not allowed, link out of the bundle, world-writable).
#include <sys/stat.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "bundle_check.hpp"
#include "macho.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala::buildtools::test_support;
namespace mo = astrala::buildtools::macho;
using astrala::buildtools::BundleCheckOptions;
using astrala::buildtools::BundleReport;
using astrala::buildtools::check_bundle;

namespace {

std::vector<std::uint8_t> bytes_of(const stdfs::path& p) {
    const std::string s = read(p);
    return {s.begin(), s.end()};
}

bool compile(const stdfs::path& src, const stdfs::path& out, const std::vector<std::string>& flags) {
    std::vector<std::string> argv{"/usr/bin/clang", "-arch", "arm64", "-mmacosx-version-min=14.0", "-O1", src.string(), "-o", out.string()};
    argv.insert(argv.end(), flags.begin(), flags.end());
    const auto r = run(argv);
    if (r.code != 0) std::fprintf(stderr, "  clang: %s\n", r.output.c_str());
    return r.code == 0;
}

bool sign(const stdfs::path& f, const std::string& entitlements = {}) {
    std::vector<std::string> argv{"/usr/bin/codesign", "--force", "--sign", "-", "--options", "runtime", "--timestamp=none"};
    if (!entitlements.empty()) {
        argv.push_back("--entitlements");
        argv.push_back(entitlements);
    }
    argv.push_back(f.string());
    return run(argv).code == 0;
}

bool flagged(const BundleReport& r, std::string_view name) {
    for (const auto* list : {&r.python, &r.hardening}) {
        for (const auto& f : *list) {
            if (contains(f.path, name)) return true;
        }
    }
    return false;
}

void dump(const BundleReport& r) {
    for (const auto* list : {&r.python, &r.hardening}) {
        for (const auto& f : *list) std::fprintf(stderr, "    %s: %s\n", f.path.c_str(), f.problem.c_str());
    }
}

constexpr std::string_view kGood = R"(#include <stdio.h>
#include <string.h>
int main(int argc, char** argv) { char buf[64]; strncpy(buf, argc > 1 ? argv[1] : "x", sizeof buf - 1); buf[63] = 0; puts(buf); return 0; }
)";
constexpr std::string_view kNoProtector = "int main(void) { return 0; }\n";
constexpr std::string_view kPython = R"(extern void Py_Initialize(void) __attribute__((weak_import));
int main(void) { if (Py_Initialize) Py_Initialize(); return 0; }
)";

}   // namespace

TEST(macho_reads_real_binaries) {
    ASTRALA_MACOS_ONLY("parses Mach-O programs made by Apple's linker");
    auto f = mo::parse_file(tool("astrala-gpu-lock"));
    REQUIRE(f.has_value());
    const auto* s = f->arm64();
    REQUIRE(s != nullptr);
    CHECK_EQ(s->filetype, mo::kFileExecute);
    CHECK(s->pie());
    CHECK(s->has_symtab);
    CHECK(s->minos >= 0x000E0000u);   // macOS 14 or later
    CHECK(s->signature.present);       // the linker signs arm64 output ad hoc
    CHECK((s->signature.cd_flags & mo::kCsAdhoc) != 0);
    bool libsystem = false;
    for (const auto& d : s->dylibs) libsystem = libsystem || d.path == "/usr/lib/libSystem.B.dylib";
    CHECK(libsystem);
    for (const auto& seg : s->segments) CHECK(!((seg.initprot & mo::kProtWrite) != 0 && (seg.initprot & mo::kProtExecute) != 0));
    CHECK(!s->python_symbols);
    // A universal system binary.
    auto ls = mo::parse_file("/bin/ls");
    REQUIRE(ls.has_value());
    CHECK(ls->fat);
    CHECK(ls->slices.size() >= 2);
    // Not Mach-O.
    CHECK(!mo::is_macho_file(repo() / "README.md"));
    CHECK(!mo::parse_file(repo() / "README.md").has_value());
    CHECK_EQ(mo::version_text(0x000E0500u), std::string("14.5"));
}

TEST(macho_hostile_inputs_are_refused_without_crashing) {
    ASTRALA_MACOS_ONLY("parses Mach-O programs made by Apple's linker");
    const auto data = bytes_of(tool("astrala-gpu-lock"));
    REQUIRE(data.size() > 4096);
    const auto full = mo::parse(data);
    REQUIRE(full.has_value());
    // Every truncation inside the header and load commands, then every 997th byte.
    std::size_t refused = 0, parsed = 0;
    for (std::size_t n = 0; n < data.size(); n += (n < 16384 ? 1 : 997)) {
        auto r = mo::parse(std::span(data.data(), n));
        (r.has_value() ? parsed : refused) += 1;
    }
    CHECK(refused > 1000);
    // Random bit flips and random 32-bit words in the first 16 KiB (header, load commands, signature offsets).
    std::uint64_t x = 0x2545F4914F6CDD1Dull;
    auto next = [&] {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        return x;
    };
    for (int round = 0; round < 3000; ++round) {
        auto copy = data;
        const int edits = 1 + static_cast<int>(next() % 4);
        for (int e = 0; e < edits; ++e) {
            const std::size_t at = static_cast<std::size_t>(next() % 16384);
            if (round % 2 == 0) copy[at] ^= static_cast<std::uint8_t>(1u << (next() % 8));
            else {
                const auto w = next();
                for (std::size_t k = 0; k < 4 && at + k < copy.size(); ++k) copy[at + k] = static_cast<std::uint8_t>(w >> (8 * k));
            }
        }
        (void)mo::parse(copy);   // must not crash, hang or read out of bounds
    }
    // A fat header that claims slices beyond the file, and too many slices.
    std::vector<std::uint8_t> fat{0xCA, 0xFE, 0xBA, 0xBE, 0, 0, 0, 2, 1, 0, 0, 12, 0, 0, 0, 0, 0, 0, 0x10, 0, 0x7F, 0xFF, 0xFF, 0xFF, 0, 0, 0, 14};
    CHECK(!mo::parse(fat).has_value());
    fat[7] = 200;
    CHECK(!mo::parse(fat).has_value());
}

TEST(bundle_check_fires_on_every_rule) {
    ASTRALA_MACOS_ONLY("compiles Mach-O test programs and signs them with codesign");
    const auto dir = scratch("bundle-check");
    const auto src = dir / "src";
    stdfs::create_directories(src);
    const auto good_c = src / "good.c", noprot_c = src / "noprot.c", py_c = src / "py.c";
    write_text(good_c, kGood);
    write_text(noprot_c, kNoProtector);
    write_text(py_c, kPython);
    const auto app = dir / "Test.app";
    const auto macos = app / "Contents" / "MacOS";
    stdfs::create_directories(macos);
    stdfs::create_directories(app / "Contents" / "Resources");
    REQUIRE(compile(good_c, macos / "good", {"-fstack-protector-strong"}));
    REQUIRE(sign(macos / "good"));
    write_text(app / "Contents" / "Resources" / "readme.txt", "hello\n");

    BundleCheckOptions opts;
    auto base = check_bundle(app, opts);
    REQUIRE(base.has_value());
    if (!base->ok()) dump(*base);
    CHECK(base->ok());
    CHECK_EQ(base->machos, std::size_t{1});

    struct Case {
        std::string name;
        std::function<bool(const stdfs::path&)> make;   // adds one bad thing to a fresh copy of the bundle
    };
    const std::vector<Case> cases{
        {"helper.py", [&](const stdfs::path& a) { return write_text(a / "Contents/Resources/helper.py", "print(1)\n"); }},
        {"cache.pyc", [&](const stdfs::path& a) { return write_text(a / "Contents/Resources/cache.pyc", "x"); }},
        {"runme", [&](const stdfs::path& a) { return write_text(a / "Contents/Resources/runme", "#!/usr/bin/env python3\nprint(1)\n"); }},
        {"Python.framework", [&](const stdfs::path& a) {
             return write_text(a / "Contents/Frameworks/Python.framework/Versions/3.14/Resources/Info.plist", "<plist/>");
         }},
        {"unsigned", [&](const stdfs::path& a) { return compile(good_c, a / "Contents/MacOS/unsigned", {"-Wl,-no_adhoc_codesign"}); }},
        {"nohardened", [&](const stdfs::path& a) {
             return compile(good_c, a / "Contents/MacOS/nohardened", {}) &&
                    run({"/usr/bin/codesign", "--force", "--sign", "-", "--timestamp=none", (a / "Contents/MacOS/nohardened").string()}).code == 0;
         }},
        {"absrpath", [&](const stdfs::path& a) {
             return compile(good_c, a / "Contents/MacOS/absrpath", {"-Wl,-rpath,/tmp/hijack"}) && sign(a / "Contents/MacOS/absrpath");
         }},
        {"relrpath", [&](const stdfs::path& a) {
             return compile(good_c, a / "Contents/MacOS/relrpath", {"-Wl,-rpath,lib"}) && sign(a / "Contents/MacOS/relrpath");
         }},
        {"wx", [&](const stdfs::path& a) {
             return write_text(dir / "blob", "abcd") &&
                    compile(good_c, a / "Contents/MacOS/wx",
                            {"-Wl,-sectcreate,__WX,__x," + (dir / "blob").string(), "-Wl,-segprot,__WX,rwx,rwx"}) &&
                    sign(a / "Contents/MacOS/wx");
         }},
        {"noprot", [&](const stdfs::path& a) {
             return compile(noprot_c, a / "Contents/MacOS/noprot", {"-fno-stack-protector"}) && sign(a / "Contents/MacOS/noprot");
         }},
        {"embedspy", [&](const stdfs::path& a) {
             return compile(py_c, a / "Contents/MacOS/embedspy", {"-Wl,-U,_Py_Initialize", "-fstack-protector-all"}) &&
                    sign(a / "Contents/MacOS/embedspy");
         }},
        {"entitled", [&](const stdfs::path& a) {
             const auto ent = dir / "debug.entitlements";
             return write_text(ent, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                                    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\"><dict>"
                                    "<key>com.apple.security.get-task-allow</key><true/></dict></plist>\n") &&
                    compile(good_c, a / "Contents/MacOS/entitled", {}) && sign(a / "Contents/MacOS/entitled", ent.string());
         }},
        {"escape", [&](const stdfs::path& a) {
             std::error_code ec;
             stdfs::create_symlink("/etc/hosts", a / "Contents/Resources/escape", ec);
             return !ec;
         }},
        {"writable", [&](const stdfs::path& a) {
             return write_text(a / "Contents/Resources/writable", "x") && ::chmod((a / "Contents/Resources/writable").string().c_str(), 0666) == 0;
         }},
    };
    for (const auto& c : cases) {
        const auto copy = dir / ("case-" + c.name) / "Test.app";
        std::error_code ec;
        stdfs::create_directories(copy.parent_path(), ec);
        stdfs::copy(app, copy, stdfs::copy_options::recursive | stdfs::copy_options::copy_symlinks, ec);
        REQUIRE(!ec);
        if (!c.make(copy)) {
            std::fprintf(stderr, "  could not build case %s\n", c.name.c_str());
            CHECK(false);
            continue;
        }
        auto r = check_bundle(copy, opts);
        const bool caught = !r.has_value() || (!r->ok() && flagged(*r, c.name));
        if (!caught) std::fprintf(stderr, "  NOT CAUGHT: %s\n", c.name.c_str());
        CHECK(caught);
    }
}

TEST(bundle_check_entitlement_rules_allow_only_what_is_listed) {
    ASTRALA_MACOS_ONLY("compiles Mach-O test programs and signs them with codesign");
    const auto dir = scratch("bundle-ent");
    const auto app = dir / "E.app";
    stdfs::create_directories(app / "Contents" / "MacOS");
    write_text(dir / "good.c", kGood);
    const auto ent = dir / "lv.entitlements";
    write_text(ent, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
                    "<key>com.apple.security.cs.disable-library-validation</key><true/></dict></plist>\n");
    REQUIRE(compile(dir / "good.c", app / "Contents/MacOS/engine", {}));
    REQUIRE(sign(app / "Contents/MacOS/engine", ent.string()));
    BundleCheckOptions opts;
    auto r = check_bundle(app, opts);
    REQUIRE(r.has_value());
    CHECK(!r->ok());   // not allowed for this file
    opts.entitlements.push_back({"Contents/MacOS/engine", {"com.apple.security.cs.disable-library-validation"}});
    r = check_bundle(app, opts);
    REQUIRE(r.has_value());
    if (!r->ok()) dump(*r);
    CHECK(r->ok());
    CHECK_EQ(astrala::buildtools::entitlement_keys(read(ent)).size(), std::size_t{1});
}
