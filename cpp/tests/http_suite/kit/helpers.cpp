// Test kit: tests/helpers.py (start_fakes, Api, ServerMode, new_id).
#include "kit/helpers.hpp"

#include <format>
#include <stdexcept>

namespace astrala::kit {

void Fakes::shutdown() {
    for (auto& s : servers)
        if (s) s->shutdown();
}

Fakes start_fakes() {
    Fakes f;
    f.ports = {{"ollama", free_port()}, {"lmstudio", free_port()}, {"custom", free_port()}};
    for (const auto& [kind, port] : f.ports) f.servers.push_back(fake::start(kind, port));
    return f;
}

Response Api::r(std::string_view method, std::string_view path, const std::optional<Json>& body, RequestOptions o) {
    if (body) o.json = *body;
    return http_.request(method, path, o);
}

namespace {
Json settings_with_default(const Json& settings) {
    Json s = obj({{"default_model", std::string(FAKE)}});
    for (const auto& [k, v] : settings.members()) s.set(k, v);
    return s;
}
}   // namespace

ServerMode::ServerMode(std::string n, const std::map<std::string, std::uint16_t>& ports, Json settings, std::string toml_extra)
    : name(std::move(n)),
      data(make_data(name, {.settings = settings_with_default(settings),
                            .providers = ports.empty() ? Json() : fake_provider_config(ports), .lfm = false})),
      toml(data / "astrala.toml"),
      server(data, ServerOptions{.args = {"--config", (data / "astrala.toml").string()}}) {
    write_file(toml, std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\n"
                                 "[scheduler]\nrequests_per_minute = 0\nper_user_concurrent = 4\nmax_concurrent_per_model = 4\n{}",
                                 server.port(), toml_extra));
}

ServerMode::~ServerMode() { stop(); }

std::vector<std::pair<std::string, std::string>> ServerMode::env() const {
    return harness_env({{"ASTRALA_DATA", data.string()}, {"ASTRALA_MODELS", (repo_root() / "models").string()},
                        {"HF_HOME", (data.parent_path() / "hf").string()}});
}

std::shared_ptr<Api> ServerMode::make_api(Http http) { return std::make_shared<Api>(std::move(http)); }

ServerMode& ServerMode::start() {
    auto e = env();
    env_set(e, "ASTRALA_ADMIN_PASSWORD", ADMIN_PW);
    auto r = run_command(server_cmd({"--config", toml.string(), "--create-admin", "admin@example.com"}), e, repo_root(), {},
                         std::chrono::seconds(120));
    if (r.returncode != 0) throw std::runtime_error(std::format("--create-admin failed ({}): {}", r.returncode, r.output));
    server.start();
    admin = login("admin@example.com", ADMIN_PW);
    for (const auto& [attr, role] : ROLES) {
        std::string email = attr;
        for (char& c : email)
            if (c == '_') c = '-';
        email += "@example.com";
        auto resp = admin->r("POST", "/api/admin/users", obj({{"email", email}, {"password", std::string(USER_PW)}, {"role", role}}));
        if (resp.status_code != 200 && resp.status_code != 201)
            throw std::runtime_error(std::format("creating {} failed: {} {}", email, resp.status_code, resp.text));
        auto api = login(email, USER_PW);
        if (attr == "builder") builder = api;
        else if (attr == "builder_b") builder_b = api;
        else if (attr == "user_a") user_a = api;
        else user_b = api;
    }
    anon = make_api(Http(base()));
    return *this;
}

std::shared_ptr<Api> ServerMode::login(std::string_view email, std::string_view password) {
    Http h(base());
    auto r = h.post("/auth/login", {.json = obj({{"email", std::string(email)}, {"password", std::string(password)}})});
    if (r.status_code != 200) throw std::runtime_error(std::format("login {} failed: {} {}", email, r.status_code, r.text));
    Json me = h.get("/api/me").json();
    h.headers().set("X-CSRF-Token", me["csrf"].str());
    auto api = make_api(std::move(h));
    api->me = me;
    const Json& id = me["id"].truthy() ? me["id"] : me["user"]["id"];
    api->id = id.is_string() ? id.str() : (id.is_null() ? std::string() : id.dump());
    users[std::string(email)] = me;
    return api;
}

std::shared_ptr<Api> ServerMode::without_csrf(const Api& api) {
    Http h(base());
    h.cookies() = api.http().cookies();
    return make_api(std::move(h));
}

std::shared_ptr<Api> ServerMode::with_key(std::string_view key) {
    Http h(base());
    h.headers().set("Authorization", std::format("Bearer {}", key));
    return make_api(std::move(h));
}

void ServerMode::stop() {
    admin.reset();
    builder.reset();
    builder_b.reset();
    user_a.reset();
    user_b.reset();
    anon.reset();
    (void)server.stop();
}

std::string new_id(std::string_view prefix) { return std::format("{}-{}", prefix, uuid_hex().substr(0, 10)); }

}   // namespace astrala::kit
