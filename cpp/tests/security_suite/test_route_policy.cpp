// Port of tests/security/test_route_policy.py (slice X5): every route has a deliberate authorization decision, and
// the documented table matches the code.
//
// The Python fixture imported the Python app in server mode (tools/route_table.py collect()). Here the rows come
// from the server binary itself, `astrala-server --routes` in server mode on a scratch data folder (as NP-07's
// astrala-route-table does), and the "who" column and the docs/SECURITY.md check come from astrala-route-table
// (the C++ port of tools/route_table.py): $ASTRALA_ROUTE_TABLE_BIN, else <the server's build>/src/buildtools/.
#include <format>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "kit/kit.hpp"

using namespace astrala::kit;

namespace {

struct Rows {
    Json rows;
};

stdfs::path scratch_data() {
    const auto dir = run_dir("route-table") / "data";
    stdfs::create_directories(dir);
    write_file(dir / "astrala.toml", "mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\npublic_url = \"http://127.0.0.1:1\"\n");
    write_file(dir / "config.json", "{\"llama_app_imported\": true}\n");
    return dir;
}

const Json& rows() {
    return fixture<Rows>("rows", [] {
               const auto data = scratch_data();
               const std::string toml = (data / "astrala.toml").string();
               auto env = harness_env({{"ASTRALA_DATA", data.string()}, {"ASTRALA_CONFIG", toml},
                                       {"ASTRALA_ROOT", repo_root().string()}});
               auto out = run_command({server_bin(), "--config", toml, "--routes"}, env, data.parent_path());
               ASSERT_MSG(out.returncode == 0 && out.output.find('[') != std::string::npos,
                          out.output.substr(out.output.size() > 2000 ? out.output.size() - 2000 : 0));
               auto r = std::make_shared<Rows>();
               r->rows = J(out.output.substr(out.output.find('[')));
               return r;
           }).rows;
}

#if ASTRALA_WINDOWS
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

std::string route_table_bin() {
    if (auto e = getenv_str("ASTRALA_ROUTE_TABLE_BIN"); e && !e->empty()) return *e;
    // <build>/src/server/astrala-server -> <build>/src/buildtools/astrala-route-table
    const stdfs::path p = stdfs::path(server_bin()).parent_path().parent_path() / "buildtools" /
                           (kWindows ? "astrala-route-table.exe" : "astrala-route-table");
    return p.string();
}

CommandResult route_table(const std::vector<std::string>& args) {
    const std::string bin = route_table_bin();
    ASSERT_MSG(path_exists(bin), std::format("astrala-route-table not found at {} (set ASTRALA_ROUTE_TABLE_BIN)", bin));
    std::vector<std::string> argv{bin, "--server", server_bin()};
    argv.insert(argv.end(), args.begin(), args.end());
    return run_command(argv, harness_env({}), repo_root());
}

std::string preview(const std::vector<std::string>& v) {
    std::string s = std::format("{} entries:", v.size());
    for (std::size_t i = 0; i < v.size() && i < 40; ++i) s += " " + v[i];
    return s;
}

TEST(test_every_route_is_classified) {
    const Json& rs = rows();
    CHECK(rs.size() > 150);
    std::vector<std::string> missing;
    for (const auto& r : rs.items())
        if (!r["explicit"].bool_or(false)) missing.push_back(r["method"].str() + " " + r["path"].str());
    ASSERT_MSG(missing.empty(), "routes without an explicit rule in the policy table (or `--routes` rows without the "
                                "\"explicit\" field): " + preview(missing));
}

TEST(test_public_routes_are_the_documented_ones) {
    const Json& rs = rows();
    // r["who"] of route_table.collect(): the "who" column astrala-route-table prints for each row
    auto out = route_table({});
    ASSERT_MSG(out.returncode == 0, out.output);
    std::vector<std::string> undocumented;
    std::size_t at = 0;
    while ((at = out.output.find("UNDOCUMENTED", at)) != std::string::npos) {
        const auto ls = out.output.rfind('\n', at);
        const auto line = out.output.substr(ls == std::string::npos ? 0 : ls + 1, at - (ls == std::string::npos ? 0 : ls + 1));
        const auto b = line.find('`'), e = line.find('`', b + 1);
        undocumented.push_back(b != std::string::npos && e != std::string::npos ? line.substr(b + 1, e - b - 1) : line);
        ++at;
    }
    ASSERT_MSG(undocumented.empty(), "public routes missing from the route table's PUBLIC_NOTES: " + preview(undocumented));
    // Nothing that reaches into the machine or another account's data is public.
    static const std::vector<std::string> allowed{"/a/", "/embed/", "/api/pub/", "/v1/", "/ollama", "/auth/", "/static/",
                                                  "/icons/", "/canvas/katex.css", "/login", "/healthz", "/readyz",
                                                  "/favicon.ico", "/sw.js", "/lock"};   // service worker; app-lock page
    for (const auto& r : rs.items()) {
        if (r["role"].str() != "public") continue;
        const std::string path = r["path"].str();
        bool ok = false;
        for (const auto& p : allowed) ok = ok || path.starts_with(p);
        ASSERT_MSG(ok, path);
    }
}

TEST(test_host_and_deployment_routes_are_admin_only) {
    std::map<std::pair<std::string, std::string>, std::string> by;
    for (const auto& r : rows().items()) by[{r["method"].str(), r["path"].str()}] = r["role"].str();
    for (const auto& key : std::vector<std::pair<std::string, std::string>>{
             {"POST", "/api/tools/test"}, {"PUT", "/api/preset"}, {"PUT", "/api/presets"}, {"POST", "/api/providers"},
             {"POST", "/api/mcp"}, {"POST", "/api/hub/download"}, {"POST", "/api/models/delete"}, {"GET", "/api/files"},
             {"POST", "/api/checkpoints/{checkpoint_id}/undo"}, {"PUT", "/api/subagents"}, {"POST", "/api/admin/users"}}) {
        auto it = by.find(key);
        ASSERT_MSG(it != by.end(), std::format("{} {} (KeyError: not in the route table)", key.first, key.second));
        ASSERT_MSG(it->second == "admin", std::format("{} {}", key.first, key.second));
    }
}

TEST(test_unknown_route_fails_closed) {
    skip("unit test of the Python app (access.required_role / explicit_role); C++ coverage: "
         "cpp/tests/app/units_test.cpp policy_base_table_compiles_and_classifies (required_role of an unclassified "
         "route is admin; explicit_role == nullopt requested from app)");
}

TEST(test_security_doc_table_is_current) {
    if (!path_exists(repo_root() / "docs" / "SECURITY.md")) skip("docs/SECURITY.md not written yet");
    auto out = route_table({"--check"});
    ASSERT_MSG(out.returncode == 0, "docs/SECURITY.md route table is stale: run astrala-route-table --write\n" + out.output);
}

}   // namespace

KIT_MAIN
