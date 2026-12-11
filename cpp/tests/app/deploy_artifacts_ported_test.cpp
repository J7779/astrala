// Port of tests/unit/test_deploy_artifacts.py (astrala.example.toml, deploy/*, docs/DEPLOYMENT.md) onto the C++
// config loader and plain text checks. Builder port-u2.
// Left out, as the C++ core is specified (rows marked in cpp/tests/PORTED_UNIT_UI.md (ledger of port-u2)):
//  - requirements*.txt, Dockerfile, .dockerignore, docker-compose.yml: Python packaging / Docker (removed, NOPY.md).
//  - Config.oidc_secret(): no app-level counterpart (config_ported_test.cpp says the same); every enabled provider's
//    client_secret_env is checked to be named instead.
//  - The launchd plist's and the systemd unit's ".venv/bin/python server.py" assertions: replaced by the C++ launch line
//    (astrala-server, no Python anywhere in either file; builder finalize). Everything else they check is ported.
//  - "Known keys" = the C++ loader reports no unknown-key warning for a DEPLOYMENT.md block (instead of walking the
//    Python dataclass fields).
#include <cstdlib>
#include "http/testenv.hpp"
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>

#include "astrala/base/toml.hpp"
#include "astrala/proc/process.hpp"
#include "internal.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::app;
namespace stdfs = std::filesystem;

namespace {

stdfs::path root() { return stdfs::path(astrala::testing::repo_root()); }
stdfs::path deploy() { return root() / "deploy"; }

std::string slurp(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

std::string joined(const std::vector<std::string>& v) {
    std::string out;
    for (const auto& s : v) out += s + "\n";
    return out;
}

// secrets_env: the secret variables set, the override variables cleared.
void secrets_env() {
    for (const char* n : {"ASTRALA_ENTRA_SECRET", "ASTRALA_GOOGLE_SECRET", "ASTRALA_GITHUB_SECRET", "ASTRALA_BACKEND_KEY"}) {
        std::string v = std::string("dummy-") + n;
        ::setenv(n, v.c_str(), 1);
    }
    for (const char* n : {"ASTRALA_CONFIG", "ASTRALA_MODE", "ASTRALA_HOST", "ASTRALA_PORT", "ASTRALA_PUBLIC_URL", "ASTRALA_DATABASE_URL",
                          "ASTRALA_TLS_CERT", "ASTRALA_TLS_KEY"})
        ::unsetenv(n);
}

stdfs::path scratch(std::string_view name) {
    const auto d = stdfs::path(astrala::testing::scratch_base()) / "deploy-ported" / name;
    std::error_code ec;
    stdfs::remove_all(d, ec);
    stdfs::create_directories(d, ec);
    return d;
}

// The brace balance check of the Python test (_balanced).
bool balanced(const std::string& text) {
    static const std::regex comment("#.*"), quoted("\"[^\"]*\"");
    int depth = 0;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        const auto first = line.find_first_not_of(" \t");
        const bool regex_line = first != std::string::npos && line.compare(first, 2, "\"~") == 0;
        if (!regex_line) line = std::regex_replace(line, comment, "");
        line = std::regex_replace(line, quoted, "");
        depth += static_cast<int>(std::ranges::count(line, '{')) - static_cast<int>(std::ranges::count(line, '}'));
        if (depth < 0) return false;
    }
    return depth == 0;
}

// Python's _known_keys(): the field names of every config section. Here: some section accepts the key without an
// unknown-setting warning (a value of a wrong type may be refused; only "unknown" counts).
bool known_anywhere(const std::string& key) {
    if (key == "mode" || key == "server" || key == "database" || key == "auth" || key == "oidc" || key == "tools" ||
        key == "scheduler" || key == "branding" || key == "backends" || key == "updates")
        return true;
    std::vector<Json> tries;
    for (const char* s : {"server", "database", "auth", "tools", "scheduler", "branding", "updates"})
        tries.push_back(Json::object({{s, Json::object({{key, Json()}})}}));
    tries.push_back(Json::object({{"auth", Json::object({{"oidc", Json(Json::Array{Json::object({{"id", "x"}, {key, Json()}})})}})}}));
    tries.push_back(Json::object({{"backends", Json(Json::Array{Json::object({{key, Json()}})})}}));
    for (const Json& t : tries) {
        auto c = config_from_json(t, "");
        if (!c) return true;   // refused on its value: the key itself is known
        bool unknown = false;
        for (const auto& w : c->warnings) unknown = unknown || (w.find("nknown") != std::string::npos && w.find("'" + key + "'") != std::string::npos);
        if (!unknown) return true;
    }
    return false;
}

const std::vector<std::string> kStreamPaths = {"/api/chat", "/api/compact", "/api/pub/", "/v1/"};

std::string escape_re(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (std::string_view(".^$|()[]{}*+?\\/").find(c) != std::string_view::npos) out += '\\';
        out += c;
    }
    return out;
}

}   // namespace

TEST(deploy_example_configs_load_without_warnings) {
    secrets_env();
    for (const auto& p : {root() / "astrala.example.toml", deploy() / "astrala.server.example.toml"}) {
        auto c = load_config(p.string(), root().string());
        REQUIRE(c.has_value());
        CHECK_EQ(p.filename().string() + ": " + joined(c->warnings), p.filename().string() + ": ");
        for (const auto& o : c->auth.oidc)
            if (o.enabled) CHECK(!o.client_secret_env.empty() || !o.client_secret_file.empty());
    }
}

TEST(deploy_server_example_is_a_proxied_server_with_entra_google_and_local_accounts) {
    secrets_env();
    auto c = load_config((deploy() / "astrala.server.example.toml").string(), root().string());
    REQUIRE(c.has_value());
    CHECK(c->is_server());
    CHECK_EQ(c->server.host, std::string("127.0.0.1"));
    CHECK(c->server.public_url.starts_with("https://"));
    CHECK(!c->server.trusted_proxies.empty());
    CHECK(c->auth.local_accounts);
    std::map<std::string, const OidcProvider*> ids;
    for (const auto& o : c->auth.oidc)
        if (o.enabled) ids[o.id] = &o;
    REQUIRE(ids.contains("entra") && ids.contains("google"));
    CHECK_EQ(ids["entra"]->preset, std::string("entra"));
    CHECK(!ids["entra"]->role_map.empty());
    CHECK(!ids["entra"]->tenant.empty());
    CHECK(!ids["google"]->allowed_domains.empty());
    CHECK(c->database.url.empty());
    CHECK(c->scheduler.requests_per_minute > 0);
    CHECK(c->scheduler.per_user_concurrent >= 1);
}

TEST(deploy_server_example_tls_alternative_is_valid) {
    secrets_env();
    const auto dir = scratch("tls");
    std::ofstream(dir / "cert.pem") << "x";
    std::ofstream(dir / "key.pem") << "x";
    auto data = toml::parse(slurp(deploy() / "astrala.server.example.toml"));
    REQUIRE(data.has_value());
    Json server = (*data)["server"];
    server.set("host", "0.0.0.0");
    server.set("port", 8443);
    server.set("public_url", "https://astrala.lan:8443");
    server.set("trusted_proxies", Json::array());
    server.set("tls_cert", (dir / "cert.pem").string());
    server.set("tls_key", (dir / "key.pem").string());
    data->set("server", server);
    auto c = config_from_json(*data, "");
    REQUIRE(c.has_value());
    CHECK(!c->server.tls_cert.empty() && !c->server.tls_key.empty());
    CHECK_EQ(joined(c->warnings), std::string());
}

TEST(deploy_every_config_key_in_the_guide_exists) {
    secrets_env();
    const std::string text = slurp(root() / "docs" / "DEPLOYMENT.md");
    static const std::regex block("```toml\\n([\\s\\S]*?)```");
    int n = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), block); it != std::sregex_iterator(); ++it) {
        ++n;
        std::string body = (*it)[1].str();
        for (std::size_t at; (at = body.find("\xe2\x80\xa6")) != std::string::npos;) body.replace(at, 3, "x");   // "…"
        auto data = toml::parse(body);
        REQUIRE(data.has_value());
        auto c = config_from_json(*data, "");
        if (!c) continue;   // a fragment the validator refuses on values; only unknown keys matter here
        std::string unknown;
        static const std::regex named("'([A-Za-z0-9_]+)'");
        for (const auto& w : c->warnings) {
            std::smatch k;
            if (w.find("nknown") == std::string::npos || !std::regex_search(w, k, named)) continue;
            if (!known_anywhere(k[1].str())) unknown += w + "\n";   // a fragment of another section: known there
        }
        CHECK_EQ(unknown, std::string());
    }
    CHECK(n >= 4);
    // settings named inline (`server.trusted_proxies`): each must be accepted without an unknown-key warning
    static const std::regex inline_key("`(server|auth|database|scheduler|tools|branding)\\.([a-z_]+)[`\\s]");
    for (auto it = std::sregex_iterator(text.begin(), text.end(), inline_key); it != std::sregex_iterator(); ++it) {
        const std::string section = (*it)[1].str(), key = (*it)[2].str();
        if (stdfs::exists(root() / (section + "." + key))) continue;   // server.py is a file, not a setting
        CHECK_EQ(section + "." + key + (known_anywhere(key) ? "" : " unknown"), section + "." + key);   // as Python: any section
    }
}

TEST(deploy_guide_mentions_every_oidc_preset_and_the_callback) {
    const std::string text = slurp(root() / "docs" / "DEPLOYMENT.md");
    // astrala/auth/oidc.py PRESETS
    for (const char* id : {"entra", "google", "github", "gitlab", "okta", "keycloak", "cognito", "apple", "discord", "slack", "generic"})
        CHECK_EQ(std::format("{} {}", id, text.find(std::format("`{}`", id)) != std::string::npos), std::format("{} true", id));
    CHECK(text.find("/auth/oidc/entra/callback") != std::string::npos);
    CHECK(text.find("{public_url}/auth/oidc/{id}/callback") != std::string::npos);
    CHECK(text.find("not implemented yet") != std::string::npos);
}

TEST(deploy_nginx_conf) {
    const std::string text = slurp(deploy() / "nginx.conf");
    CHECK(balanced(text));
    for (const auto& p : kStreamPaths) {
        const std::regex re("location (= )?" + escape_re(p));
        CHECK_EQ(p + (std::regex_search(text, re) ? " ok" : " missing"), p + " ok");
    }
    std::size_t off = 0, count = 0;
    while ((off = text.find("proxy_buffering off", off)) != std::string::npos) ++count, ++off;
    CHECK(count >= kStreamPaths.size());
    CHECK(text.find("proxy_read_timeout 3600s") != std::string::npos);
    for (const char* h : {"X-Forwarded-For", "X-Forwarded-Proto", "X-Forwarded-Host"})
        CHECK(text.find(std::string("proxy_set_header ") + h) != std::string::npos);
    CHECK(text.find("client_max_body_size") != std::string::npos);
    CHECK(text.find("return 301 https://") != std::string::npos);
    CHECK(text.find("astrala_session") != std::string::npos);
    CHECK(std::regex_search(text, std::regex(R"(hash \$\w+ consistent)")));
    CHECK(text.find("ssl_certificate ") != std::string::npos);
    CHECK(std::regex_replace(text, std::regex("#.*"), "").find("add_header") == std::string::npos);   // the app's job
}

TEST(deploy_caddyfile) {
    const std::string text = slurp(deploy() / "Caddyfile");
    CHECK(balanced(text));
    for (const auto& p : kStreamPaths) CHECK(text.find(p) != std::string::npos);
    for (const char* s : {"flush_interval -1", "read_timeout", "X-Forwarded-Host", "max_size", "reverse_proxy"})
        CHECK(text.find(s) != std::string::npos);
}

TEST(deploy_launchd_plist) {
    const std::string text = slurp(deploy() / "com.astrala.server.plist");
    REQUIRE(!text.empty());
    auto has = [&](const std::string& re) { return std::regex_search(text, std::regex(re)); };
    CHECK(has(R"(<key>Label</key>\s*<string>com\.astrala\.server</string>)"));
    CHECK(has(R"(<key>ProgramArguments</key>\s*<array>\s*<string>[^<]+</string>\s*<string>[^<]*</string>\s*<string>--config</string>)") ||
          has(R"(<key>ProgramArguments</key>\s*<array>\s*<string>[^<]+</string>\s*<string>--config</string>)"));
    CHECK(has(R"(<key>WorkingDirectory</key>\s*<string>[^<]+</string>)"));
    CHECK(has(R"(<key>ProgramArguments</key>\s*<array>\s*<string>[^<]*/astrala-server</string>)"));   // the C++ server
    CHECK(text.find("python") == std::string::npos && text.find("server.py") == std::string::npos);
    CHECK(has(R"(<key>RunAtLoad</key>\s*<true/>)"));
    CHECK(has(R"(<key>KeepAlive</key>\s*(<true/>|<dict>))"));
    CHECK(has(R"(<key>StandardOutPath</key>\s*<string>[^<]+</string>)"));
    CHECK(has(R"(<key>StandardErrorPath</key>\s*<string>[^<]+</string>)"));
    std::smatch env;
    REQUIRE(std::regex_search(text, env, std::regex(R"(<key>EnvironmentVariables</key>\s*<dict>([\s\S]*?)</dict>)")));
    const std::string vars = env[1].str();
    CHECK(vars.find("<key>ASTRALA_DATA</key>") != std::string::npos);
    static const std::regex key(R"(<key>([^<]*)</key>)");
    for (auto it = std::sregex_iterator(vars.begin(), vars.end(), key); it != std::sregex_iterator(); ++it) {
        const std::string k = (*it)[1].str();
        CHECK(k.find("SECRET") == std::string::npos && k.find("PASSWORD") == std::string::npos);
    }
}

TEST(deploy_systemd_unit) {
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> unit;
    std::vector<std::pair<std::string, std::string>>* current = nullptr;
    std::istringstream in(slurp(deploy() / "astrala.service"));
    for (std::string raw; std::getline(in, raw);) {
        std::string line = raw;
        line.erase(0, line.find_first_not_of(" \t"));
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) line.pop_back();
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            current = &unit[line.substr(1, line.size() - 2)];
            continue;
        }
        REQUIRE(current != nullptr);
        const auto eq = line.find('=');
        REQUIRE(eq != std::string::npos);
        auto trim = [](std::string s) {
            s.erase(0, s.find_first_not_of(" \t"));
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
            return s;
        };
        current->emplace_back(trim(line.substr(0, eq)), trim(line.substr(eq + 1)));
    }
    REQUIRE(unit.contains("Unit") && unit.contains("Service") && unit.contains("Install"));
    std::map<std::string, std::string> svc;
    std::vector<std::string> envs;
    for (const auto& [k, v] : unit["Service"]) {
        svc[k] = v;
        if (k == "Environment") envs.push_back(v);
    }
    CHECK(!svc["User"].empty() && svc["User"] != "root");
    CHECK(svc["WorkingDirectory"].starts_with("/"));
    CHECK(svc["ExecStart"].find("--config") != std::string::npos);
    CHECK(svc["ExecStart"].starts_with("/") && svc["ExecStart"].find("/astrala-server ") != std::string::npos);   // the C++ server
    CHECK(slurp(deploy() / "astrala.service").find("python") == std::string::npos);
    std::string data_dir;
    for (const auto& e : envs)
        if (e.starts_with("ASTRALA_DATA=")) data_dir = e.substr(13);
    CHECK(!data_dir.empty());
    CHECK_EQ(svc["Restart"], std::string("on-failure"));
    CHECK_EQ(svc["TimeoutStopSec"], std::string("30"));
    CHECK_EQ(svc["NoNewPrivileges"], std::string("true"));
    CHECK_EQ(svc["ProtectSystem"], std::string("strict"));
    CHECK_EQ(svc["PrivateTmp"], std::string("true"));
    std::istringstream ws(svc["ReadWritePaths"]);
    bool data_ok = false, workspace = false;
    for (std::string w; ws >> w;) {
        data_ok = data_ok || data_dir.starts_with(w);
        workspace = workspace || w.ends_with("/workspace");
    }
    CHECK(data_ok);
    CHECK(workspace);
    std::string wanted;
    for (const auto& [k, v] : unit["Install"])
        if (k == "WantedBy") wanted = v;
    CHECK_EQ(wanted, std::string("multi-user.target"));
}

TEST(deploy_make_dev_cert_requires_a_directory) {
#if ASTRALA_WINDOWS
    std::fputs("  SKIPPED deploy_make_dev_cert_requires_a_directory: a POSIX shell script (no /bin/sh on Windows)\n", stderr);
    return;
#endif
    const auto script = deploy() / "make-dev-cert.sh";
    CHECK((stdfs::status(script).permissions() & stdfs::perms::owner_exec) != stdfs::perms::none);
    const auto dir = scratch("devcert");
    auto run = [&](std::vector<std::string> argv) -> std::pair<int, std::string> {
        proc::SpawnOptions sp;
        sp.argv = std::move(argv);
        sp.cwd = root();
        sp.err = proc::Stdio::file(dir / "err.txt");
        auto p = proc::Process::spawn(sp);
        if (!p) return {-1, p.error().message};
        auto st = p->wait_for(std::chrono::seconds(30));
        return {st ? st->returncode() : -1, slurp(dir / "err.txt")};
    };
    CHECK_EQ(run({"/bin/sh", "-n", script.string()}).first, 0);
    const auto [code, err] = run({"/bin/sh", script.string()});
    CHECK_EQ(code, 2);
    CHECK(err.find("usage") != std::string::npos);
}
