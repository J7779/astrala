// Port of the tests/unit/test_engines.py assertions that versions_test.cpp, archive_test.cpp and engines_test.cpp do
// not make (builder port-u1, 2026-12-10): the exact index parsing results, the version rules, component validation,
// the URL allow-list, the fetch's redirect / size / rate-limit refusals against the fake release server, the engines
// policy, zip and tar guards with the Python members, the maintainer switch and the update routes on and off.
// Dropped (in-app engine upgrades and Python packages are removed): the pip jobs, the runtime install and the pinned
// llama.cpp setup (engines_setup_llama_ships_with_the_app tests what replaced it).
#include <sys/stat.h>
#include <unistd.h>

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#include "http/testenv.hpp"
#include "archive.hpp"
#include "astrala/app/config.hpp"
#include "astrala/base/json.hpp"
#include "astrala/docs/zip.hpp"
#include "engines.hpp"
#include "features.hpp"
#include "helpers.hpp"
#include "support.hpp"
#include "test.hpp"
#include "versions.hpp"

using namespace appmgmt_test;
using astrala::Json;
namespace am = astrala::appmgmt;
namespace stdfs = std::filesystem;

namespace {

struct PortApp {
    PortApp(std::string name, FakeServer* fake) {
        base_env();
        ::unsetenv("ASTRALA_MAINTAINER");
        ::unsetenv("ASTRALA_BUNDLED");
        if (fake != nullptr) ::setenv("ASTRALA_ENGINES_FAKE_INDEX", fake->base().c_str(), 1);
        else ::unsetenv("ASTRALA_ENGINES_FAKE_INDEX");
        astrala::testing::TestAppOptions o;
        o.features = {&am::engines_feature(), &am::license_feature()};
        o.name = std::move(name);
        app = std::make_unique<astrala::testing::TestApp>(std::move(o));
    }
    ~PortApp() {
        ::unsetenv("ASTRALA_MAINTAINER");
        ::unsetenv("ASTRALA_BUNDLED");
        ::unsetenv("ASTRALA_ENGINES_FAKE_INDEX");
    }
    PortApp(const PortApp&) = delete;
    PortApp& operator=(const PortApp&) = delete;
    std::unique_ptr<astrala::testing::TestApp> app;
};

// A zip written with a placeholder name of the same length, then renamed in the local and central headers (the
// writer refuses hostile names, the extractor is what is under test).
std::string zip_with_name(std::string_view name, std::uint32_t mode, std::string_view data) {
    auto w = astrala::docs::ZipWriter::to_memory(true);
    const std::string placeholder(name.size(), 'Q');
    astrala::docs::ZipEntryOptions o;
    o.external_attr = mode << 16;
    if (!w.add(placeholder, data, o).has_value() || !w.finish().has_value()) return {};
    std::string z = w.take();
    for (auto at = z.find(placeholder); at != std::string::npos; at = z.find(placeholder, at + name.size()))
        z.replace(at, name.size(), name);
    return z;
}

std::string zip_of(const std::vector<std::tuple<std::string, std::string, std::uint32_t>>& entries) {
    auto w = astrala::docs::ZipWriter::to_memory(true);
    for (const auto& [n, d, mode] : entries) {
        astrala::docs::ZipEntryOptions o;
        o.external_attr = mode << 16;
        if (auto st = w.add(n, std::string_view(d), o); !st) {
            std::fprintf(stderr, "  zip add %s: %s\n", n.c_str(), st.error().message.c_str());
            return {};
        }
    }
    if (auto st = w.finish(); !st) {
        std::fprintf(stderr, "  zip finish: %s\n", st.error().message.c_str());
        return {};
    }
    return w.take();
}

bool refused_unsafe(const stdfs::path& archive, const stdfs::path& out) {
    auto r = am::safe_extract(archive, out);
    return !r.has_value() && r.error().code == "unsafe_archive";
}

}   // namespace

// test_parse_pypi_filters_and_sorts
TEST(engines_ported_parse_pypi_filters_and_sorts) {
    auto data = Json::parse(R"({"releases": {
        "1.0.0": [{"yanked": false, "requires_python": ">=3.8"}],
        "1.1.0": [{"yanked": true}],
        "1.2.0": [{"yanked": false, "requires_python": ">=4"}],
        "2.0.0rc1": [{"yanked": false}],
        "1.10.0": [{"yanked": false}],
        "0.9": [],
        "bad version!": [{"yanked": false}]}})");
    REQUIRE(data.has_value());
    CHECK_EQ(am::parse_pypi(*data, std::string_view("3.12.0")), (std::vector<std::string>{"1.10.0", "1.0.0"}));
}

// test_parse_github_runtime_assets_and_digest, test_parse_github_tag_prefix
TEST(engines_ported_parse_github) {
    const std::string a64(64, 'a');
    auto rel = Json::parse(R"([
        {"tag_name": "b7001", "assets": [
            {"name": "llama-b7001-bin-macos-arm64.zip", "browser_download_url": "https://github.com/x", "size": 5,
             "digest": "sha256:)" + a64 + R"("},
            {"name": "llama-b7001-bin-win-cuda.zip", "browser_download_url": "https://github.com/y"}]},
        {"tag_name": "b7000", "assets": [{"name": "llama-b7000-bin-macos-arm64.tar.gz", "browser_download_url": "https://github.com/z"}]},
        {"tag_name": "b6999", "assets": [{"name": "llama-b6999-bin-ubuntu-x64.zip"}]},
        {"tag_name": "b7002", "draft": true, "assets": []},
        {"tag_name": "../evil", "assets": [{"name": "x-bin-macos-arm64.zip"}]}])");
    REQUIRE(rel.has_value());
    auto g = am::parse_github(*rel, "", true);
    REQUIRE(g.has_value());
    CHECK_EQ(g->versions, (std::vector<std::string>{"b7001", "b7000"}));
    CHECK_EQ(g->assets.at("b7001").sha256, a64);
    CHECK_EQ(g->assets.at("b7000").sha256, std::string());
    auto m = Json::parse(R"([{"tag_name": "mermaid@12.4.1"}, {"tag_name": "mermaid@11.0.0"}, {"tag_name": "@mermaid-js/x@1.0"}])");
    auto gm = am::parse_github(*m, "mermaid@", false);
    REQUIRE(gm.has_value());
    CHECK_EQ(gm->versions, (std::vector<std::string>{"12.4.1", "11.0.0"}));
    auto v = Json::parse(R"([{"tag_name": "v2.0.0-rc1", "prerelease": true}, {"tag_name": "v1.0.0"}])");
    auto gv = am::parse_github(*v, "v", false);
    REQUIRE(gv.has_value());
    CHECK_EQ(gv->versions, (std::vector<std::string>{"1.0.0"}));
}

// test_valid_version, test_newer
TEST(engines_ported_valid_version_and_newer) {
    for (const char* ok : {"1.2.3", "2026.12.6", "1.0+local", "b7000"}) CHECK(am::valid_version(ok));
    const std::string long80(80, 'x');
    for (std::string_view bad : {std::string_view("1.0; rm -rf /"), std::string_view(""), std::string_view("-1"),
                                 std::string_view("1 .0"), std::string_view(long80), std::string_view("1.0\n"),
                                 std::string_view("../1")})
        CHECK(!am::valid_version(bad));
    CHECK(am::newer("1.9.0", "1.10.0") && !am::newer("1.10.0", "1.9.0"));
    CHECK(am::newer("b6000", "b7000") && !am::newer("", "1.0"));
}

// test_register_validates (the half that registers a pip: component is dropped: Python packages are refused)
TEST(engines_ported_register_validates) {
    am::Component c = *am::find_component("llama-cpp");
    am::Component bad = c;
    bad.id = "Bad Id";
    CHECK(!am::validate_component(bad).has_value());
    bad = c;
    bad.kind = "Nope";
    CHECK(!am::validate_component(bad).has_value());
    bad = c;
    bad.source = "pip:x y";
    CHECK(!am::validate_component(bad).has_value());
    bad = c;
    bad.id = "test-extra";
    CHECK(am::validate_component(bad).has_value());
}

// test_check_url_refuses, test_check_url_allows (pypi.org left the allow-list with the pip jobs)
TEST(engines_ported_check_url) {
    auto env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
    for (const char* url : {"http://pypi.org/pypi/x/json", "https://evil.example/x", "https://pypi.org:8443/x",
                            "https://user:pw@pypi.org/x", "https://pypi.org.evil.com/x", "file:///etc/passwd",
                            "https://127.0.0.1/x", "https://169.254.169.254/latest", "https://pypi.org/pypi/x/json",
                            "https://github.com.evil.com/x", "https://user:pw@github.com/x"}) {
        auto r = am::check_engine_url(url, env);
        CHECK(!r.has_value());
        if (!r) CHECK_EQ(r.error().code, std::string("fetch"));
    }
    for (const char* url : {"https://api.github.com/repos/a/b/releases", "https://release-assets.githubusercontent.com/x"})
        CHECK(am::check_engine_url(url, env).has_value());
}

// test_redirect_to_foreign_host_refused, test_size_cap_and_rate_limit (against the loopback fake index)
TEST(engines_ported_fetch_redirect_size_and_rate_limit) {
    // The fake server (helpers.cpp) writes the 12 MB body with plain send(): when the client stops reading at the cap the
    // write raises SIGPIPE, which would end the test process (seen under ASan). Ignored for this process.
#if !ASTRALA_WINDOWS   // no SIGPIPE on Windows
    std::signal(SIGPIPE, SIG_IGN);
#endif
    FakeServer fake;
    REQUIRE(fake.ok());
    fake.route("/redir", FakeResponse{.status = 302, .body = "", .headers = {{"Location", "https://evil.example/payload"}}, .claimed_length = {}});
    fake.route("/big", FakeResponse{.status = 200, .body = std::string(am::kJsonMax + 10, 'x'), .headers = {}, .claimed_length = {}});
    fake.route("/limited", FakeResponse{.status = 403, .body = "{}", .headers = {{"x-ratelimit-remaining", "0"}, {"x-ratelimit-reset", "2000000000"}},
                                        .claimed_length = {}});
    PortApp a("eng-port-fetch", &fake);
    REQUIRE(a.app->ok());
    auto eng = a.app->services().find<am::Engines>();
    REQUIRE(eng != nullptr);
    auto r = eng->fetch_json(fake.base() + "/redir");
    REQUIRE(!r.has_value());
    CHECK(r.error().message.find("allow-list") != std::string::npos);
    auto big = eng->fetch_json(fake.base() + "/big");
    REQUIRE(!big.has_value());
    CHECK(big.error().message.find("too large") != std::string::npos);
    auto lim = eng->fetch_json(fake.base() + "/limited");
    REQUIRE(!lim.has_value());
    CHECK(lim.error().message.find("rate limit") != std::string::npos);
}

// test_fake_index_only_loopback (pip_index_url is dropped with pip)
TEST(engines_ported_fake_index_only_loopback) {
    auto priv = [](std::string_view) -> std::optional<std::string> { return std::string("http://10.0.0.5:9000"); };
    CHECK(am::fake_index(priv).empty());
    auto loop = [](std::string_view) -> std::optional<std::string> { return std::string("http://127.0.0.1:9000"); };
    CHECK_EQ(am::fake_index(loop), std::string("http://127.0.0.1:9000"));
}

// test_policy
TEST(engines_ported_policy) {
    auto none = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
    auto container = [](std::string_view n) -> std::optional<std::string> {
        if (n == "ASTRALA_CONTAINER") return std::string("1");
        return std::nullopt;
    };
    astrala::app::Config local;
    local.mode = "local";
    CHECK(am::engines_policy(local, none)["can_change"].bool_or(false));
    CHECK(!am::engines_policy(local, container)["can_change"].bool_or(true));
    astrala::app::Config server;
    server.mode = "server";
    CHECK(!am::engines_policy(server, none)["can_change"].bool_or(true));
    const auto dir = scratch("eng-port-policy");
    {
        std::ofstream(dir / "a.toml") << "mode = \"server\"\n[updates]\nallow = true\n";
    }
    auto allowed = astrala::app::load_config((dir / "a.toml").string(), dir.string());
    REQUIRE(allowed.has_value());
    CHECK(am::engines_policy(*allowed, none)["can_change"].bool_or(false));
    CHECK(!am::engines_policy(*allowed, container)["can_change"].bool_or(true));
    {
        std::ofstream(dir / "b.toml") << "mode = \"server\"\n[updates]\nallow = \"yes\"\n";
    }
    auto yes = astrala::app::load_config((dir / "b.toml").string(), dir.string());
    CHECK(!yes.has_value() || !am::engines_policy(*yes, none)["can_change"].bool_or(true));
}

// test_zip_traversal_refused
TEST(engines_ported_zip_traversal_refused) {
    const auto dir = scratch("eng-port-ziptrav");
    int i = 0;
    for (const char* name : {"../evil", "/abs/evil", "a/../../evil", "C:/evil", "a\\..\\..\\evil"}) {
        const std::string z = zip_with_name(name, 0100644, "x");
        REQUIRE(!z.empty());
        const auto file = dir / std::format("t{}.zip", i);
        write_file(file, z);
        CHECK(refused_unsafe(file, dir / std::format("out{}", i)));
        std::error_code ec;
        CHECK(!stdfs::exists(dir / "evil", ec));
        ++i;
    }
}

// test_zip_symlink_escape_refused, test_zip_good_with_internal_symlink
TEST(engines_ported_zip_symlinks) {
    const auto dir = scratch("eng-port-ziplink");
    write_file(dir / "a.zip", zip_of({{"d/link", "../../outside", 0120777}}));
    CHECK(refused_unsafe(dir / "a.zip", dir / "out"));
    write_file(dir / "b.zip", zip_of({{"d/link", "/etc/passwd", 0120777}}));
    CHECK(refused_unsafe(dir / "b.zip", dir / "out2"));
    write_file(dir / "c.zip", zip_of({{"build/bin/llama-server", "#!/bin/sh\necho 'version: 7000 (abc)'\n", 0100755},
                                      {"build/bin/libggml.0.dylib", "lib", 0100644},
                                      {"build/bin/libggml.dylib", "libggml.0.dylib", 0120777}}));
    // Deliberate difference from Python (lead decision 2026-12-10): every symlink entry in a zip is refused, even
    // one that stays inside the archive (Python extracted it and kept the link). Stricter and safer; in-app engine
    // upgrades, the only producer of such zips, are gone.
    CHECK(refused_unsafe(dir / "c.zip", dir / "out3"));
    std::error_code ec;
    CHECK(!stdfs::exists(dir / "out3/build/bin/libggml.dylib", ec));
    CHECK(!stdfs::exists(dir / "out3/build/bin/llama-server", ec));
}

// test_tar_guards
TEST(engines_ported_tar_guards) {
    const auto dir = scratch("eng-port-tar");
    write_file(dir / "a.tgz", gzip(tar_build({{'2', "x/link", "", "../../../etc", 0777}})));
    CHECK(refused_unsafe(dir / "a.tgz", dir / "o1"));
    write_file(dir / "b.tgz", gzip(tar_build({{'3', "x/dev", "", "", 0644}})));
    CHECK(refused_unsafe(dir / "b.tgz", dir / "o2"));
    write_file(dir / "c.tgz", gzip(tar_build({{'0', "../up", "x", "", 0644}})));
    CHECK(refused_unsafe(dir / "c.tgz", dir / "o3"));
    write_file(dir / "d.tgz", gzip(tar_build({{'0', "llama-b1/llama-server", "abc", "", 0755}})));
    REQUIRE(am::safe_extract(dir / "d.tgz", dir / "o4").has_value());
    std::ifstream f(dir / "o4/llama-b1/llama-server", std::ios::binary);
    const std::string got((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK_EQ(got, std::string("abc"));
}

// test_maintainer_switch, test_update_routes_off_by_default_list_read_only, test_update_routes_on_with_maintainer
TEST(engines_ported_maintainer_switch_and_update_routes) {
    PortApp a("eng-port-maint", nullptr);
    REQUIRE(a.app->ok());
    auto eng = a.app->services().find<am::Engines>();
    REQUIRE(eng != nullptr);
    CHECK(!eng->maintainer());
    // routes off by default
    const std::vector<std::tuple<std::string, std::string, std::string>> routes{
        {"POST", "/api/engines/check", "{}"}, {"POST", "/api/engines/preview", R"({"id":"ddgs","version":"1.0.0"})"},
        {"POST", "/api/engines/install", R"({"id":"ddgs","version":"1.0.0"})"}, {"POST", "/api/engines/runtime", R"({"tag":"bundled"})"},
        {"GET", "/api/engines/job", ""}, {"GET", "/api/engines/job/events", ""}, {"GET", "/api/engines/history", ""}};
    for (const auto& [method, path, body] : routes) {
        auto r = method == "GET" ? a.app->get(path) : a.app->post(path, body);
        CHECK_EQ(r.status, 404);
        CHECK(r.jstr("detail").find("ship with the app") != std::string::npos);
    }
    const Json data = a.app->get("/api/engines").json();
    CHECK_EQ(data["maintainer"].bool_or(true), false);
    CHECK(data.find("runtimes") == nullptr && data.find("job") == nullptr);
    const std::vector<std::string> allowed{"id", "name", "purpose", "kind", "license", "repo", "core", "installed", "note", "bundled"};
    for (std::size_t i = 0; i < data["components"].size(); ++i)
        for (const auto& [k, v] : data["components"][i].members()) {
            (void)v;
            if (std::ranges::find(allowed, k) == allowed.end()) std::fprintf(stderr, "unexpected component key %s\n", k.c_str());
            CHECK(std::ranges::find(allowed, k) != allowed.end());
        }
    const Json& llama = data["llama"];
    CHECK(llama.find("available") != nullptr && llama.find("pin") != nullptr && llama.find("can_install") != nullptr);
    CHECK_EQ(llama["pin"].str(), std::string(am::kEngineLabel));
    // the switch (this is a source checkout: .git is present)
    ::setenv("ASTRALA_MAINTAINER", "1", 1);
    CHECK(eng->maintainer());
    CHECK_EQ(a.app->get("/api/engines/job").status, 200);
    auto hist = a.app->get("/api/engines/history");
    CHECK_EQ(hist.status, 200);
    CHECK_EQ(hist.json()["history"].size(), 0u);
    CHECK_EQ(a.app->post("/api/engines/runtime", R"({"tag":"b1"})").status, 400);   // reached the handler
    const Json on = a.app->get("/api/engines").json();
    CHECK(on["maintainer"].bool_or(false));
    CHECK(on.find("runtimes") != nullptr);
    REQUIRE(on["components"].size() > 0);
    CHECK(on["components"][0].find("checkable") != nullptr);
    ::setenv("ASTRALA_BUNDLED", "1", 1);
    CHECK(!eng->maintainer());   // never in the Mac app
    ::setenv("ASTRALA_BUNDLED", "0", 1);
    ::setenv("ASTRALA_MAINTAINER", "yes", 1);
    CHECK(!eng->maintainer());
}
