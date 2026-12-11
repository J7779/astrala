// astrala-pack (replaces tools/build_macapp.py, tests/integration/test_macapp_bundle.py and what applies of
// test_protect_bundle.py): a full .app and .dmg with a stand-in astrala-engine (Contents/MacOS, with its pins and licence texts), a stand-in tool and a stand-in
// helper; no Python anywhere; every Mach-O hardened, ad-hoc signed, library paths inside the bundle; the packed engine
// really starts under the hardened runtime; the update feed and licence keys are embedded as given; throwaway keys,
// dist/ and a missing server are refused; a changed, added or Python file in a built app is refused by --check.
#include <sys/stat.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/license/keys.hpp"
#include "macho.hpp"
#include "pack.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala::buildtools::test_support;
namespace mo = astrala::buildtools::macho;
using astrala::Json;

namespace {

std::string pack_bin() { return tool("astrala-pack").string(); }

// The Release server: the one configured with these tools, else the lead's Release build.
// A sanitizer build of the server links the clang runtime and is refused by the packer (rightly), so sanitizer
// configurations fall back to a Release server: this package's own Release build, then the lead's.
bool shippable(const stdfs::path& p) {
    if (p.empty() || !stdfs::is_regular_file(p)) return false;
    auto f = mo::parse_file(p);
    if (!f || f->arm64() == nullptr) return false;
    for (const auto& d : f->arm64()->dylibs) {
        if (contains(d.path, "clang_rt")) return false;
    }
    return true;
}

stdfs::path server_binary() {
    for (const stdfs::path& p : {stdfs::path(ASTRALA_TOOLS_SERVER), repo() / "cpp" / "build-np07-rel" / "src" / "server" / "astrala-server",
                                 repo() / "cpp" / "build-wp01-rel" / "src" / "server" / "astrala-server"}) {
        if (shippable(p)) return p;
    }
    return {};
}

bool clang(const std::vector<std::string>& args) {
    std::vector<std::string> argv{"/usr/bin/clang", "-arch", "arm64", "-mmacosx-version-min=14.0", "-O1", "-fstack-protector-strong"};
    argv.insert(argv.end(), args.begin(), args.end());
    const auto r = run(argv);
    if (r.code != 0) std::fprintf(stderr, "  clang: %s\n", r.output.c_str());
    return r.code == 0;
}

struct Built {
    stdfs::path dir, app, dmg;
    Json report;
    int code = -1;
    std::string output;
};

// One full pack shared by the tests below (it takes about a minute).
const Built& built() {
    static const Built b = [] {
        Built r;
        r.dir = scratch("pack-full");
        const auto in = r.dir / "inputs";
        // A stand-in astrala-engine (laid out as engines/build/bin/astrala-engine with engines/MANIFEST.md and
        // engines/build/licenses beside it), with a build-tree rpath the packer must remove.
        write_text(in / "engine.c", "#include <stdio.h>\n#include <string.h>\nint main(int c, char** v) { char b[32]; "
                                    "strncpy(b, c > 1 ? v[1] : \"engine ok\", 31); b[31] = 0; puts(b); return 0; }\n");
        std::error_code mk0;
        stdfs::create_directories(in / "engines" / "build" / "bin", mk0);
        if (!clang({(in / "engine.c").string(), "-o", (in / "engines" / "build" / "bin" / "astrala-engine").string(), "-Wl,-rpath," + in.string()}))
            return r;
        write_text(in / "engines" / "MANIFEST.md", "# engines manifest\n");
        write_text(in / "engines" / "build" / "licenses" / "llama.cpp-LICENSE.txt", "MIT License\n");
        if (!clang({(in / "engine.c").string(), "-o", (in / "astrala-mcp-stdio").string()})) return r;
        std::error_code mk;
        stdfs::create_directories(in / "helpers", mk);
        write_text(in / "helper.c", "#include <stdio.h>\n#include <string.h>\nint main(void) { char b[16]; strcpy(b, \"helper\"); "
                                    "puts(b); return 0; }\n");
        if (!clang({(in / "helper.c").string(), "-o", (in / "helpers" / "astrala-helper-demo").string()})) return r;
        // Licence keys as the vendor would ship them (not the throwaway kind).
        OutsideDir keys("pack-keys");
        if (run({tool("astrala-dev-license").string(), "keygen", "--dir", (keys.path() / "k").string()}).code != 0) return r;
        const Json kj = Json::object({{"_comment", "vendor keys"}, {"required", true}, {"released", nullptr},
                                      {"keys", Json(Json::Array{Json::object({{"key_id", "x"},
                                                                              {"public_key_pem", read(keys.path() / "k" / "public.pem")},
                                                                              {"retired_after", nullptr}})})}});
        write_text(in / "license_keys.json", kj.dump());
        const auto res = run({pack_bin(), "--out", (r.dir / "out").string(), "--server", server_binary().string(), "--engine",
                              (in / "engines" / "build" / "bin" / "astrala-engine").string(), "--tool", (in / "astrala-mcp-stdio").string(), "--helpers", (in / "helpers").string(), "--license-keys",
                              (in / "license_keys.json").string(), "--license-required", "--update-url",
                              "https://updates.example.com/feed.json", "--update-public-key",
                              "11qYAYKxCrfVS/7TyWQHOg7hcvPapiMlrwIaaPcHURo=", "--update-download-host", "dl.example.com"},
                             std::chrono::minutes(15));
        r.code = res.code;
        r.output = res.output;
        r.app = r.dir / "out" / "Astrala.app";
        r.report = Json::parse(read(r.dir / "out" / "pack-report.json")).value_or(Json());
        r.dmg = r.report["dmg"].is_string() ? stdfs::path(r.report["dmg"].str()) : stdfs::path();
        return r;
    }();
    return b;
}

bool has_text(const Json& list, std::string_view needle) {
    for (const auto& v : list.items()) {
        if (v.is_string() && contains(v.str(), needle)) return true;
    }
    return false;
}

}   // namespace

TEST(pack_builds_app_and_dmg_without_python) {
    ASTRALA_MACOS_ONLY("builds and signs Astrala.app and its disk image (codesign, hdiutil)");
    if (server_binary().empty()) {
        std::fprintf(stderr, "  SKIPPED: no Release astrala-server\n");
        return;
    }
    const auto& b = built();
    if (b.code != 0) std::fprintf(stderr, "%s\n", b.output.c_str());
    REQUIRE(b.code == 0);
    CHECK(b.report["python"].is_null());
    CHECK_EQ(b.report["server"].str(), std::string("cpp"));
    CHECK(stdfs::is_regular_file(b.app / "Contents/MacOS/Astrala"));
    CHECK(stdfs::is_regular_file(b.app / "Contents/MacOS/astrala-server"));
    CHECK(stdfs::is_regular_file(b.app / "Contents/MacOS/astrala-engine"));
    CHECK(!stdfs::exists(b.app / "Contents/Resources/engines"));   // no separate engine programs any more
    CHECK(stdfs::is_regular_file(b.app / "Contents/Resources/engine-licenses/MANIFEST.md"));
    CHECK(stdfs::is_regular_file(b.app / "Contents/Resources/engine-licenses/llama.cpp-LICENSE.txt"));
    CHECK(stdfs::is_regular_file(b.app / "Contents/MacOS/astrala-mcp-stdio"));
    CHECK(stdfs::is_regular_file(b.app / "Contents/Helpers/helpers/astrala-helper-demo") ||
          stdfs::is_regular_file(b.app / "Contents/Helpers/astrala-helper-demo"));
    CHECK(!stdfs::exists(b.app / "Contents/Resources/mlx"));
    CHECK(stdfs::is_directory(b.app / "Contents/Resources/app/static"));
    CHECK(stdfs::is_directory(b.app / "Contents/Resources/app/resources/templates"));
    // Given inputs are not "missing"; the ones not given are listed.
    CHECK(!has_text(b.report["missing"], "engine"));
    CHECK_EQ(b.report["engine"].str(), std::string("astrala-engine"));
    CHECK(!has_text(b.report["missing"], "helper executables"));
    // Nothing Python-shaped anywhere, every Mach-O hardened (the packer's own check, run again here).
    auto rep = astrala::buildtools::pack::check_app(b.app);
    REQUIRE(rep.has_value());
    CHECK(rep->ok());
    CHECK(rep->machos >= 5);
    CHECK(run({"/usr/bin/codesign", "--verify", "--deep", "--strict", b.app.string()}).code == 0);
    // The disk image exists and verifies.
    CHECK(stdfs::is_regular_file(b.dmg));
    CHECK(run({"/usr/bin/hdiutil", "verify", b.dmg.string()}).code == 0);
}

TEST(pack_engine_program_is_hardened_and_runs_from_the_bundle) {
    ASTRALA_MACOS_ONLY("builds and signs Astrala.app and its disk image (codesign, hdiutil)");
    if (server_binary().empty()) return;
    const auto& b = built();
    REQUIRE(b.code == 0);
    const auto engine = b.app / "Contents/MacOS/astrala-engine";
    auto f = mo::parse_file(engine);
    REQUIRE(f.has_value());
    const auto* s = f->arm64();
    REQUIRE(s != nullptr);
    for (const auto& rp : s->rpaths) CHECK(rp.starts_with("@executable_path/") || rp.starts_with("@loader_path/"));   // build rpath removed
    CHECK((s->signature.cd_flags & mo::kCsRuntime) != 0);
    const auto r = run({engine.string(), "started"}, std::chrono::seconds(30));
    if (r.code != 0) std::fprintf(stderr, "  engine: %s\n", r.output.c_str());
    CHECK_EQ(r.code, 0);
    CHECK(contains(r.output, "started"));
}

TEST(pack_embeds_update_feed_and_licence_keys) {
    ASTRALA_MACOS_ONLY("builds and signs Astrala.app and its disk image (codesign, hdiutil)");
    if (server_binary().empty()) return;
    const auto& b = built();
    REQUIRE(b.code == 0);
    const auto root = b.app / "Contents/Resources/app/resources";
    const auto feed = Json::parse(read(root / "update_feed.json"));
    REQUIRE(feed.has_value());
    CHECK(contains(feed->dump(), "https://updates.example.com/feed.json"));
    CHECK(contains(feed->dump(), "dl.example.com"));
    CHECK(contains(feed->dump(), "11qYAYKxCrfVS/7TyWQHOg7hcvPapiMlrwIaaPcHURo="));
    const auto keys = Json::parse(read(root / "license_keys.json"));
    REQUIRE(keys.has_value());
    CHECK((*keys)["required"].truthy());
    CHECK((*keys)["released"].is_int());
    REQUIRE((*keys)["keys"].items().size() == 1);
    CHECK(astrala::license::public_key_from_pem((*keys)["keys"].items()[0]["public_key_pem"].str(), std::nullopt).has_value());
    CHECK_EQ(b.report["license_keys"].int_or(-1), std::int64_t{1});
    CHECK(b.report["license_required"].truthy());
    CHECK(b.report["update_checks"].truthy());
}

TEST(pack_check_refuses_a_changed_app) {
    ASTRALA_MACOS_ONLY("builds and signs Astrala.app and its disk image (codesign, hdiutil)");
    if (server_binary().empty()) return;
    const auto& b = built();
    REQUIRE(b.code == 0);
    CHECK_EQ(run({pack_bin(), "--check", b.app.string()}).code, 0);
    struct Case {
        std::string name;
        std::function<bool(const stdfs::path&)> change;
    };
    const std::vector<Case> cases{
        {"changed licence keys", [](const stdfs::path& a) {
             const auto p = a / "Contents/Resources/app/resources/license_keys.json";
             return write_text(p, std::string(R"({"required": false, "released": null, "keys": []})"));
         }},
        {"changed update feed", [](const stdfs::path& a) {
             const auto p = a / "Contents/Resources/app/resources/update_feed.json";
             std::string t = read(p);
             const auto at = t.find("updates.example.com");
             if (at == std::string::npos) return false;
             t.replace(at, 7, "evilxyz");
             return write_text(p, t);
         }},
        {"added python file", [](const stdfs::path& a) { return write_text(a / "Contents/Resources/app/sitecustomize.py", "import os\n"); }},
        {"changed server byte", [](const stdfs::path& a) {
             const auto p = a / "Contents/MacOS/astrala-server";
             std::string t = read(p);
             if (t.size() < 100000) return false;
             t[t.size() / 2] = static_cast<char>(t[t.size() / 2] ^ 0x40);
             return write_text(p, t) && ::chmod(p.string().c_str(), 0755) == 0;
         }},
        {"removed static file", [](const stdfs::path& a) {
             for (const auto& e : stdfs::recursive_directory_iterator(a / "Contents/Resources/app/static")) {
                 if (e.is_regular_file()) return stdfs::remove(e.path());
             }
             return false;
         }},
    };
    for (const auto& c : cases) {
        const auto copy = b.dir / "tamper" / c.name / "Astrala.app";
        std::error_code ec;
        stdfs::create_directories(copy.parent_path(), ec);
        // ditto keeps the signatures and extended attributes as they are.
        REQUIRE(run({"/usr/bin/ditto", b.app.string(), copy.string()}).code == 0);
        REQUIRE(run({pack_bin(), "--check", copy.string()}).code == 0);
        REQUIRE(c.change(copy));
        const auto r = run({pack_bin(), "--check", copy.string()});
        if (r.code == 0) std::fprintf(stderr, "  NOT REFUSED: %s\n%s\n", c.name.c_str(), r.output.c_str());
        CHECK(r.code != 0);
    }
}

TEST(pack_refuses_bad_inputs) {
    const auto dir = scratch("pack-refuse");
    // No server.
    auto r = run({pack_bin(), "--out", (dir / "a").string(), "--server", (dir / "nope").string(), "--skip-dmg"});
    CHECK(r.code != 0);
    CHECK(!stdfs::exists(dir / "a" / "Astrala.app" / "Contents" / "MacOS" / "Astrala"));
    // dist/ of the repository.
    r = run({pack_bin(), "--out", (repo() / "dist" / "np07-should-not-exist").string(), "--skip-dmg"});
    CHECK(r.code != 0);
    CHECK(contains(r.output, "dist"));
    CHECK(!stdfs::exists(repo() / "dist" / "np07-should-not-exist"));
    // Throwaway developer keys, and required licensing without keys.
    OutsideDir keys("pack-throwaway");
    REQUIRE(run({tool("astrala-dev-license").string(), "keygen", "--dir", (keys.path() / "k").string()}).code == 0);
    astrala::buildtools::pack::Options o = astrala::buildtools::pack::defaults(repo());
    o.license_keys = keys.path() / "k" / "license_keys.json";
    auto lk = astrala::buildtools::pack::license_keys_json(o, 1'800'000'000);
    CHECK(!lk.has_value());
    o.license_keys.reset();
    o.license_required = true;
    CHECK(!astrala::buildtools::pack::license_keys_json(o, 1'800'000'000).has_value());
    // An update URL without a public key, and a plain-http update URL.
    o = astrala::buildtools::pack::defaults(repo());
    o.update_url = "https://updates.example.com/feed.json";
    CHECK(!astrala::buildtools::pack::update_feed_json(o).has_value());
    o.update_public_key = "11qYAYKxCrfVS/7TyWQHOg7hcvPapiMlrwIaaPcHURo=";
    CHECK(astrala::buildtools::pack::update_feed_json(o).has_value());
    o.update_url = "http://updates.example.com/feed.json";
    CHECK(!astrala::buildtools::pack::update_feed_json(o).has_value());
}

// Regression (2026-12-10: "Dogs Paper.docx: the attachment extractor program (astrala-chats-extract) is missing" in the
// built app): every program of this tree that the server code starts by name (a string literal "astrala-...") must be
// built and packed by deploy/macos/build_app.sh, which puts it next to the server in Contents/MacOS.
TEST(every_child_program_the_server_starts_is_packed_into_the_app) {
    namespace sfs = std::filesystem;
    const sfs::path cpp = sfs::path(__FILE__).parent_path().parent_path().parent_path();
    const auto slurp = [](const sfs::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    const std::string script = slurp(cpp.parent_path() / "deploy" / "macos" / "build_app.sh");
    REQUIRE(!script.empty());
    // The programs of this tree: add_executable(astrala-<name> ...), test fixtures left out.
    std::vector<std::string> programs;
    for (const auto& e : sfs::recursive_directory_iterator(cpp / "src")) {
        if (e.path().filename() != "CMakeLists.txt") continue;
        const std::string text = slurp(e.path());
        for (std::size_t at = text.find("add_executable(astrala-"); at != std::string::npos; at = text.find("add_executable(astrala-", at + 1)) {
            const std::size_t start = at + std::string_view("add_executable(").size();
            const std::size_t end = text.find_first_of(" \n)", start);
            const std::string name = text.substr(start, end - start);
            if (name.find("test") != std::string::npos || name.find("fake") != std::string::npos) continue;
            programs.push_back(name);
        }
    }
    CHECK(programs.size() >= 4u);
    std::string missing;
    std::size_t started = 0;
    for (const auto& name : programs) {
        const std::string literal = "\"" + name + "\"";
        bool used = false;
        for (const auto& e : sfs::recursive_directory_iterator(cpp / "src")) {
            const auto ext = e.path().extension().string();
            if (ext != ".cpp" && ext != ".hpp" && ext != ".mm") continue;
            if (e.path().filename().string().ends_with("main.cpp") || e.path().string().find("/buildtools/") != std::string::npos) continue;
            if (slurp(e.path()).find(literal) != std::string::npos) used = true;
        }
        if (!used) continue;
        ++started;
        if (script.find(name) == std::string::npos) missing += name + " ";
    }
    CHECK(started >= 3u);   // the chat and knowledge extractors and the media probe at least
    CHECK_EQ(missing, std::string());
}
