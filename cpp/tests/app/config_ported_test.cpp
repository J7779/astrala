// Port of tests/unit/test_config.py (astrala/config.py) onto astrala::app (config_from_json / load_config).
// See cpp/tests/PORTED_UNIT_UI.md. Deliberate differences, as the C++ core is specified:
//  - ASTRALA_DATABASE_URL=postgresql://... is refused ("SQLite only", config_refuses_postgres) instead of accepted.
//  - Config.oidc_secret / backend_key / server.trusted_networks / repr() have no app-level C++ counterpart; those
//    assertions are left out here (listed in the mapping file).
//  - test_example_file_is_valid_and_matches_defaults compares the documented sections through public_json() and the
//    fields below instead of dataclass equality.
#include <cstdlib>
#include "http/testenv.hpp"
#include <filesystem>
#include <fstream>
#include <sstream>

#include "astrala/base/toml.hpp"
#include "internal.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::app;

namespace {

Json J(std::string_view text) {
    auto j = Json::parse(text);
    return j ? *j : Json();
}

Result<Config> cfg_of(const Json& data) { return config_from_json(data, ""); }

bool fails_with(const Json& data, std::string_view match) {
    auto c = cfg_of(data);
    if (c) {
        std::fprintf(stderr, "  accepted: %s (wanted an error containing '%.*s')\n", data.dump().c_str(),
                     static_cast<int>(match.size()), match.data());
        return false;
    }
    if (c.error().message.find(match) == std::string::npos) {
        std::fprintf(stderr, "  error '%s' does not contain '%.*s'\n", c.error().message.c_str(), static_cast<int>(match.size()),
                     match.data());
        return false;
    }
    return true;
}

std::filesystem::path scratch(std::string_view name) {
    const auto d = std::filesystem::path(astrala::testing::scratch_base()) / "config-ported" / name;
    std::error_code ec;
    std::filesystem::remove_all(d, ec);
    std::filesystem::create_directories(d, ec);
    return d;
}

std::string write(const std::filesystem::path& dir, std::string_view text, std::string_view name = "astrala.toml") {
    const auto p = dir / name;
    std::ofstream(p) << text;
    return p.string();
}

std::string joined(const std::vector<std::string>& v) {
    std::string out;
    for (const auto& s : v) out += s + " ";
    return out;
}

// Environment variables set for one scope (monkeypatch.setenv), restored afterwards.
class Env {
public:
    ~Env() {
        for (const auto& [k, v] : saved_) {
            if (v) ::setenv(k.c_str(), v->c_str(), 1);
            else ::unsetenv(k.c_str());
        }
    }
    void set(const std::string& k, const std::string& v) { remember(k); ::setenv(k.c_str(), v.c_str(), 1); }
    void unset(const std::string& k) { remember(k); ::unsetenv(k.c_str()); }
private:
    void remember(const std::string& k) {
        for (const auto& s : saved_) if (s.first == k) return;
        const char* old = std::getenv(k.c_str());
        saved_.emplace_back(k, old != nullptr ? std::optional<std::string>(old) : std::nullopt);
    }
    std::vector<std::pair<std::string, std::optional<std::string>>> saved_;
};

void clear_config_env(Env& env) {
    for (const char* k : {"ASTRALA_CONFIG", "ASTRALA_MODE", "ASTRALA_HOST", "ASTRALA_PORT", "ASTRALA_PUBLIC_URL",
                          "ASTRALA_DATABASE_URL", "ASTRALA_TLS_CERT", "ASTRALA_TLS_KEY"})
        env.unset(k);
}

const char* kServer = R"({"mode": "server", "server": {"host": "0.0.0.0", "public_url": "https://ai.example.com", "trusted_proxies": ["127.0.0.1"]}})";

Json provider(const Json& kw) {
    Json base = J(R"({"id": "sso", "preset": "generic", "issuer": "https://idp.example.com", "client_id": "abc",
                      "client_secret_env": "ASTRALA_TEST_SECRET"})");
    for (const auto& [k, v] : kw.members()) base.set(k, v);
    Json out = J(kServer);
    out.set("auth", Json::object({{"oidc", Json(Json::Array{base})}}));
    return out;
}

}   // namespace

TEST(config_ported_defaults_are_local_and_loopback) {
    auto c = cfg_of(Json::object());
    REQUIRE(c.has_value());
    CHECK(c->mode == "local" && !c->is_server());
    CHECK(c->server.host == "127.0.0.1" && c->server.port == 8080);
    CHECK(c->server.public_url.empty() && c->server.trusted_proxies.empty());
    CHECK(c->auth.registration == "invite" && c->auth.default_role == "user");
    CHECK(c->auth.session_idle_minutes == 30 && c->auth.session_absolute_hours == 12);
    CHECK(c->auth.login_max_attempts == 5 && c->auth.password_min_length == 10);
    CHECK(c->tools_for("admin") == std::vector<std::string>{"*"});
    CHECK_EQ(c->scheduler.queue_max, 64);
    CHECK_EQ(c->branding.app_name, std::string("Astrala"));
    CHECK(c->warnings.empty() && c->backends.empty());
}

TEST(config_ported_load_reads_explicit_path_and_env_path) {
    Env env;
    clear_config_env(env);
    const auto dir = scratch("explicit");
    const std::string path = write(dir, "mode = \"server\"\n[server]\nhost = \"0.0.0.0\"\npublic_url = \"https://ai.example.com/\"\nport = 9000\n");
    auto c = load_config(path, dir.string());
    REQUIRE(c.has_value());
    CHECK(c->is_server() && c->server.port == 9000 && c->path == path);
    CHECK_EQ(c->server.public_url, std::string("https://ai.example.com"));   // trailing slash removed
    env.set("ASTRALA_CONFIG", path);
    auto c2 = load_config("", scratch("elsewhere").string());
    REQUIRE(c2.has_value());
    CHECK_EQ(c2->server.port, 9000);
}

TEST(config_ported_load_without_any_file_gives_defaults) {
    Env env;
    clear_config_env(env);
    auto c = load_config("", scratch("nofile").string());
    REQUIRE(c.has_value());
    CHECK(c->mode == "local" && c->path.empty());
}

TEST(config_ported_missing_or_broken_file_is_a_clear_error) {
    Env env;
    clear_config_env(env);
    const auto dir = scratch("broken");
    auto missing = load_config((dir / "missing.toml").string(), dir.string());
    REQUIRE(!missing.has_value());
    CHECK(missing.error().message.find("not found") != std::string::npos);
    auto broken = load_config(write(dir, "mode = \n"), dir.string());
    REQUIRE(!broken.has_value());
    CHECK(broken.error().message.find("invalid TOML") != std::string::npos);
}

TEST(config_ported_env_overrides) {
    Env env;
    clear_config_env(env);
    const auto dir = scratch("envover");
    const std::string path = write(dir, "mode = \"local\"\n");
    env.set("ASTRALA_MODE", "server");
    env.set("ASTRALA_HOST", "0.0.0.0");
    env.set("ASTRALA_PORT", "8443");
    env.set("ASTRALA_PUBLIC_URL", "https://x.example.org");
    auto c = load_config(path, dir.string());
    if (!c) std::fprintf(stderr, "  %s\n", c.error().message.c_str());
    REQUIRE(c.has_value());
    CHECK(c->mode == "server" && c->server.host == "0.0.0.0" && c->server.port == 8443);
    CHECK_EQ(c->server.public_url, std::string("https://x.example.org"));
    env.set("ASTRALA_PORT", "eighty");
    auto bad = load_config(path, dir.string());
    REQUIRE(!bad.has_value());
    CHECK(bad.error().message.find("ASTRALA_PORT") != std::string::npos);
}

TEST(config_ported_tls_env_overrides) {
    Env env;
    clear_config_env(env);
    const auto dir = scratch("tlsenv");
    const std::string cert = write(dir, "x", "c.pem"), key = write(dir, "x", "k.pem");
    env.set("ASTRALA_TLS_CERT", cert);
    env.set("ASTRALA_TLS_KEY", key);
    auto c = load_config(write(dir, ""), dir.string());
    REQUIRE(c.has_value());
    CHECK(!c->server.tls_cert.empty() && !c->server.tls_key.empty() && c->server.tls_cert == cert);
    env.unset("ASTRALA_TLS_KEY");
    auto bad = load_config(write(dir, ""), dir.string());
    REQUIRE(!bad.has_value());
    CHECK(bad.error().message.find("together") != std::string::npos);
}

TEST(config_ported_unknown_keys_become_warnings) {
    auto c = cfg_of(J(R"({"colour": "blue", "server": {"prot": 1}, "auth": {"oidc": []}, "tools": {"superuser": []}})"));
    REQUIRE(c.has_value());
    const std::string text = joined(c->warnings);
    CHECK(text.find("'colour'") != std::string::npos && text.find("'server.prot'") != std::string::npos &&
          text.find("'tools.superuser'") != std::string::npos);
    CHECK_EQ(c->warnings.size(), std::size_t{3});
}

TEST(config_ported_invalid_values_raise) {
    const std::vector<std::pair<const char*, const char*>> cases{
        {R"({"mode": "cloud"})", "mode must be one of"},
        {R"({"server": {"port": 0}})", "server.port"},
        {R"({"server": {"port": "8080"}})", "whole number"},
        {R"({"server": {"port": true}})", "whole number"},
        {R"({"server": {"log_format": "xml"}})", "log_format"},
        {R"({"server": {"public_url": "ftp://x"}})", "public_url"},
        {R"({"server": {"public_url": "https://x.example.com/app"}})", "origin"},
        {R"({"server": {"public_url": "https://user:pw@x.example.com"}})", "credentials"},
        {R"({"server": {"trusted_proxies": ["10.0.0.0/33"]}})", "trusted_proxies"},
        {R"({"server": {"trusted_proxies": "10.0.0.1"}})", "list of strings"},
        {R"({"server": {"tls_cert": "/tmp/only-cert.pem"}})", "together"},
        {R"({"server": {"max_upload_mb": 50, "max_body_mb": 25}})", "max_upload_mb"},
        {R"({"server": {"host": "0.0.0.0"}})", "loopback"},
        {R"({"database": {"url": "mysql://x"}})", "database.url"},
        {R"({"auth": {"registration": "anyone"}})", "registration"},
        {R"({"auth": {"default_role": "root"}})", "default_role"},
        {R"({"auth": {"password_min_length": 4}})", "password_min_length"},
        {R"({"auth": {"cookie_secure": "yes"}})", "cookie_secure"},
        {R"({"auth": {"cookie_secure": 1}})", "cookie_secure"},
        {R"({"auth": {"admin_emails": ["not-an-email"]}})", "admin_emails"},
        {R"({"auth": {"allowed_email_domains": ["exa mple"]}})", "domain"},
        {R"({"auth": {"totp": "on"}})", "true or false"},
        {R"({"tools": {"allow_mcp": ["wizard"]}})", "not a role"},
        {R"({"scheduler": {"queue_max": -1}})", "queue_max"},
        {R"({"branding": {"accent": "purple"}})", "accent"},
        {R"({"branding": {"logo": "https://evil.example/x.png"}})", "logo"},
        {R"({"branding": {"logo": "//evil.example/x.png"}})", "logo"},
        {R"({"backends": [{"urls": ["http://10.0.0.2:8000/v1"]}]})", "model is required"},
        {R"({"backends": [{"model": "m", "urls": []}]})", "at least one URL"},
        {R"({"backends": [{"model": "m", "urls": ["file:///etc/passwd"]}]})", "http"},
        {R"({"backends": [{"model": "m", "urls": ["http://h/v1"], "api_key_env": "sk-not a name"}]})", "NAME"},
        {R"({"server": []})", "must be a table"},
    };
    for (const auto& [data, match] : cases) CHECK(fails_with(J(data), match));
}

TEST(config_ported_oidc_provider_parses_and_gets_defaults) {
    auto c = cfg_of(provider(J(R"({"id": "entra", "preset": "entra", "issuer": "", "tenant": "11111111-2222-3333-4444-555555555555",
                                   "role_map": {"grp-admins": "admin"}, "allowed_domains": ["Example.COM"]})")));
    if (!c) std::fprintf(stderr, "  %s\n", c.error().message.c_str());
    REQUIRE(c.has_value());
    const auto& p = c->auth.oidc.at(0);
    CHECK(p.id == "entra" && p.preset == "entra" && p.name == "Microsoft");
    CHECK(p.role_map == (std::map<std::string, std::string>{{"grp-admins", "admin"}}));
    CHECK(p.allowed_domains == std::vector<std::string>{"example.com"});
    CHECK(p.group_claim == "groups" && p.enabled);
    auto g = cfg_of(provider(J(R"({"id": "google", "preset": "google", "issuer": ""})")));
    REQUIRE(g.has_value());
    CHECK_EQ(g->auth.oidc.at(0).name, std::string("Google"));
    Json data = provider(J(R"({"id": "github", "issuer": ""})"));
    Json* oidc0 = data.find_mutable("auth")->find_mutable("oidc")->mutable_items()->data();
    oidc0->erase("preset");
    auto gh = cfg_of(data);
    REQUIRE(gh.has_value());
    CHECK_EQ(gh->auth.oidc.at(0).preset, std::string("github"));
}

TEST(config_ported_oidc_provider_validation) {
    const std::vector<std::pair<const char*, const char*>> cases{
        {R"({"id": "Bad Id"})", "id must be"},
        {R"({"preset": "myspace"})", "preset"},
        {R"({"client_id": ""})", "client_id is required"},
        {R"({"client_secret_file": "/x"})", "not both"},
        {R"({"client_secret_env": "the secret itself!"})", "NAME"},
        {R"({"issuer": "http://idp.example.com"})", "https"},
        {R"({"issuer": ""})", "set issuer"},
        {R"({"role_map": {"g": "superuser"}})", "role_map"},
        {R"({"role_map": ["g"]})", "role_map"},
        {R"({"allowed_domains": ["not a domain"]})", "domain"},
        {R"({"preset": "okta", "issuer": ""})", "issuer is required"},
        {R"({"preset": "entra", "issuer": ""})", "tenant is required"},
        {R"({"preset": "entra", "issuer": "", "tenant": "organizations"})", "allowed_tenants"},
        {R"({"preset": "entra", "issuer": "", "tenant": "common", "allowed_tenants": ["contoso"]})", "GUID"},
        {R"({"preset": "apple", "issuer": "", "client_secret_env": ""})", "Apple"},
        {R"({"scopes": ["open id"]})", "scope"},
    };
    for (const auto& [kw, match] : cases) CHECK(fails_with(provider(J(kw)), match));
}

TEST(config_ported_oidc_rules_across_providers) {
    Json dup = provider(Json::object());
    Json* list = dup.find_mutable("auth")->find_mutable("oidc");
    list->push_back(Json((*list)[0]));
    CHECK(fails_with(dup, "duplicate"));
    Json no_url = provider(Json::object());
    no_url.set("server", J(R"({"host": "0.0.0.0"})"));
    CHECK(fails_with(no_url, "public_url is required"));
    Json nobody = J(kServer);
    nobody.set("auth", J(R"({"local_accounts": false})"));
    CHECK(fails_with(nobody, "Nobody could sign in"));
    // a disabled block needs no client id and is not offered
    auto off = cfg_of(provider(J(R"({"enabled": false, "client_id": ""})")));
    REQUIRE(off.has_value());
    CHECK(off->public_json()["providers"] == Json::array());
    // multi-tenant Entra is accepted with an explicit tenant list or "*"
    auto multi = cfg_of(provider(J(R"({"id": "entra", "preset": "entra", "issuer": "", "tenant": "organizations", "allowed_tenants": ["*"]})")));
    REQUIRE(multi.has_value());
    CHECK(multi->auth.oidc.at(0).allowed_tenants == std::vector<std::string>{"*"});
    // loopback http issuers are fine (development, tests)
    auto lo = cfg_of(provider(J(R"({"issuer": "http://127.0.0.1:8095"})")));
    REQUIRE(lo.has_value());
    CHECK_EQ(lo->auth.oidc.at(0).issuer, std::string("http://127.0.0.1:8095"));
}

TEST(config_ported_tools_for_roles) {
    auto c = cfg_of(J(R"({"tools": {"builder": ["web_search", "shell"], "user": []}})"));
    REQUIRE(c.has_value());
    CHECK(c->tools_for("admin") == std::vector<std::string>{"*"});
    auto b = c->tools_for("builder");
    std::ranges::sort(b);
    CHECK(b == (std::vector<std::string>{"shell", "web_search"}));
    CHECK(c->tools_for("user").empty());
    CHECK(c->tools_for("nobody").empty());
    auto d = cfg_of(Json::object());
    REQUIRE(d.has_value());
    auto u = d->tools_for("user");
    std::ranges::sort(u);
    CHECK(u == (std::vector<std::string>{"knowledge", "todo_write", "web_fetch", "web_search"}));
}

TEST(config_ported_cookie_secure_modes) {
    Json auto_http_data = J(kServer);
    auto_http_data.set("server", J(R"({"host": "0.0.0.0", "public_url": "http://lan-box:8080"})"));
    auto auto_http = cfg_of(auto_http_data);
    REQUIRE(auto_http.has_value());
    CHECK(!security::cookie_secure(*auto_http, false) && security::cookie_secure(*auto_http, true));
    auto https = cfg_of(J(kServer));
    REQUIRE(https.has_value());
    CHECK(security::cookie_secure(*https, false));   // https public_url
    Json on_data = J(kServer);
    on_data.set("auth", J(R"({"cookie_secure": true})"));
    auto on = cfg_of(on_data);
    REQUIRE(on.has_value());
    CHECK(security::cookie_secure(*on, false));
    Json off_data = J(kServer);
    off_data.set("auth", J(R"({"cookie_secure": false})"));
    auto off = cfg_of(off_data);
    REQUIRE(off.has_value());
    CHECK(!security::cookie_secure(*off, true));
    CHECK(joined(off->warnings).find("cookie_secure") != std::string::npos);
}

TEST(config_ported_public_dict_has_no_secrets) {
    Env env;
    env.set("ASTRALA_TEST_SECRET", "s3cr3t-value-for-test");
    Json data = provider(J(R"({"name": "Company SSO"})"));
    data.set("branding", J(R"({"app_name": "Lab AI", "accent": "#336699", "logo": "/static/brand/lab.svg"})"));
    data.find_mutable("auth")->set("admin_emails", J(R"(["boss@example.com"])"));
    data.set("backends", J(R"([{"model": "m", "urls": ["http://10.1.2.3:8000/v1"], "api_key_env": "BACKEND_KEY"}])"));
    auto c = cfg_of(data);
    if (!c) std::fprintf(stderr, "  %s\n", c.error().message.c_str());
    REQUIRE(c.has_value());
    const Json pub = c->public_json();
    CHECK(pub["mode"].str() == "server" && pub["registration"].str() == "invite");
    CHECK(pub["branding"] == J(R"({"app_name": "Lab AI", "logo": "/static/brand/lab.svg", "accent": "#336699"})"));
    CHECK(pub["providers"] == J(R"([{"id": "sso", "name": "Company SSO", "preset": "generic"}])"));
    const std::string flat = pub.dump();
    for (const char* forbidden : {"s3cr3t", "ASTRALA_TEST_SECRET", "abc", "idp.example.com", "boss@example.com", "10.1.2.3",
                                  "BACKEND_KEY", "0.0.0.0"})
        CHECK(flat.find(forbidden) == std::string::npos);
    auto local = cfg_of(Json::object());
    REQUIRE(local.has_value());
    const Json lp = local->public_json();
    CHECK(lp["mode"].str() == "local" && lp["providers"] == Json::array() && lp["local_accounts"] == Json(false));
}

TEST(config_ported_server_mode_warnings) {
    auto c = cfg_of(J(R"({"mode": "server", "server": {"host": "0.0.0.0"}})"));
    REQUIRE(c.has_value());
    const std::string text = joined(c->warnings);
    CHECK(text.find("public_url is not set") != std::string::npos && text.find("without TLS") != std::string::npos);
    Json open = J(kServer);
    open.set("auth", J(R"({"registration": "open"})"));
    auto o = cfg_of(open);
    REQUIRE(o.has_value());
    CHECK(joined(o->warnings).find("anyone") != std::string::npos);
    auto s = cfg_of(J(kServer));
    REQUIRE(s.has_value());
    CHECK(s->warnings.empty());
    auto behind = cfg_of(J(R"({"mode": "server", "server": {"host": "0.0.0.0", "public_url": "https://ai.example.com"}})"));
    REQUIRE(behind.has_value());
    CHECK(joined(behind->warnings).find("trusted_proxies") != std::string::npos);
}

TEST(config_ported_backends_and_trusted_networks) {
    auto c = cfg_of(J(R"({"server": {"trusted_proxies": ["127.0.0.1", "10.0.0.0/8", "fd00::/8"]},
                         "backends": [{"model": "qwen", "urls": ["http://10.0.0.21:8000/v1"], "api_key_env": "ASTRALA_TEST_BK"}]})"));
    REQUIRE(c.has_value());
    CHECK(c->server.trusted_proxies.size() == 3);
    REQUIRE(c->backends.size() == 1);
    CHECK(c->backends[0].model == "qwen" && c->backends[0].api_key_env == "ASTRALA_TEST_BK");
}

TEST(config_ported_example_file_is_valid_and_matches_defaults) {
    std::ifstream f(std::filesystem::path(astrala::testing::repo_root()) / "astrala.example.toml");
    REQUIRE(f.good());
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    auto parsed = toml::parse(text);
    REQUIRE(parsed.has_value());
    auto c = cfg_of(*parsed);
    REQUIRE(c.has_value());
    CHECK(c->warnings.empty());
    auto d = cfg_of(Json::object());
    REQUIRE(d.has_value());
    CHECK(c->public_json() == d->public_json());
    CHECK(c->server.host == d->server.host && c->server.port == d->server.port && c->auth.registration == d->auth.registration &&
          c->auth.session_idle_minutes == d->auth.session_idle_minutes && c->scheduler.queue_max == d->scheduler.queue_max &&
          c->branding.app_name == d->branding.app_name);
    // every commented [[auth.oidc]] example must parse too
    std::vector<std::string> blocks;
    for (std::size_t p = text.find("# [[auth.oidc]]"); p != std::string::npos;) {
        const std::size_t start = p + std::string_view("# [[auth.oidc]]").size();
        const std::size_t next = text.find("# [[auth.oidc]]", start);
        blocks.push_back(text.substr(start, next == std::string::npos ? std::string::npos : next - start));
        p = next;
    }
    CHECK(blocks.size() >= 11);
    for (const auto& block : blocks) {
        std::string lines;
        std::istringstream in(block);
        std::string line;
        bool first = true;
        while (std::getline(in, line)) {
            if (first) { first = false; if (line.empty()) continue; }
            if (!line.starts_with("# ") || line.starts_with("# -- ") || line.starts_with("# # ")) {
                if (line == "" || line == "#" || line.starts_with("# # ")) continue;
                break;
            }
            lines += line.substr(2) + "\n";
        }
        auto entry = toml::parse(lines);
        REQUIRE(entry.has_value());
        Json e = *entry;
        const std::string preset(e["preset"].is_string() ? e["preset"].str() : e["id"].str());
        if (preset == "apple" || e["id"].str() == "apple") {
            e.erase("client_secret_file");
            e.set("client_secret_env", "ASTRALA_APPLE_SECRET");
        }
        Json data = J(kServer);
        data.set("auth", Json::object({{"oidc", Json(Json::Array{e})}}));
        auto pc = cfg_of(data);
        if (!pc) std::fprintf(stderr, "  oidc example %s: %s\n", e["id"].str().c_str(), pc.error().message.c_str());
        CHECK(pc.has_value() && !pc->auth.oidc.at(0).client_id.empty() && pc->warnings.empty());
    }
}
