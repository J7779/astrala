// Port of tests/security/test_server_mode.py (slice X6): regression tests for the phase-3 findings that need a
// running server-mode instance (accounts of each role, fake model backends). Ids as in docs/SECURITY.md.
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <memory>
#include <string>
#include <vector>

#include <array>
#include <chrono>
#include <span>

#include "astrala/base/fs.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/ws/socket.hpp"
#include "kit/kit.hpp"
#include "x2_sqlite.hpp"

using namespace astrala::kit;

namespace {

struct SmFixture {
    Fakes fakes;
    std::unique_ptr<ServerMode> server;
    SmFixture() : fakes(start_fakes()) {
        server = std::make_unique<ServerMode>("security-findings", fakes.ports);
        server->start();
    }
    ~SmFixture() {
        if (server) server->stop();
        fakes.shutdown();
    }
};

ServerMode& sm() {
    return *fixture<SmFixture>("sm", [] { return std::make_shared<SmFixture>(); }).server;
}

Json msg(std::string_view role, std::string_view content) {
    return obj({{"role", std::string(role)}, {"content", std::string(content)}});
}
bool has(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

// The (method, path, status) of a failed check, as the Python messages show them.
std::string where(std::string_view a, std::string_view b, int status) { return std::format("({}, {}, {})", a, b, status); }

// httpx.Client(base_url=sm.base, timeout=30): no cookie, no key.
Http raw_client() { return Http(sm().base(), {.timeout = 30}); }

// A request whose body is sent with Transfer-Encoding: chunked in the two pieces Python's iterator yields.
int post_chunked(std::uint16_t port, std::string_view path, const std::vector<std::string_view>& pieces,
                 const std::vector<Header>& headers = {}) {
    std::string req = std::format("POST {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nContent-Type: application/json\r\n"
                                  "Transfer-Encoding: chunked\r\nConnection: close\r\n",
                                  path, port);
    for (const auto& h : headers) req += h.name + ": " + h.value + "\r\n";
    req += "\r\n";
    // Sent piece by piece, as httpx does with an iterator body: the server may answer and close after the headers
    // or the first piece, so a failed write ends the sending and the answer is read (httpcore does the same).
    auto s = astrala::ws::connect_tcp("127.0.0.1", port, std::chrono::seconds(30));
    if (!s) throw TransportError("connect failed");
    (*s)->set_timeouts(std::chrono::seconds(30), std::chrono::seconds(30));
    auto send = [&](std::string_view bytes) { return static_cast<bool>((*s)->write(std::as_bytes(std::span(bytes.data(), bytes.size())))); };
    bool ok = send(req);
    for (auto p : pieces) {
        if (!ok) break;
        ok = send(std::format("{:x}\r\n", p.size())) && send(p) && send("\r\n");
    }
    if (ok) (void)send("0\r\n\r\n");
    std::string out;
    std::array<std::byte, 16384> buf{};
    for (;;) {
        auto n = (*s)->read(buf);
        if (!n || *n == 0) break;
        for (std::size_t i = 0; i < *n; ++i) out.push_back(static_cast<char>(buf[i]));
    }
    (*s)->close();
    return parse_raw_response(out).status_code;
}

std::string big_body() {
    return R"({"model":"x","messages":[{"role":"user","content":")" + std::string(2 * 1024 * 1024, 'a') + R"("}]})";
}

Json context_of(Api& api, Json body = Json::object()) {
    body.set("model", std::string(FAKE));
    auto out = api.chat(arr({msg("user", "hi")}), body);
    for (const auto& e : out.events)
        if (e["type"].string_or("") == "context") return e;
    throw std::runtime_error("no context event");   // next() without a default raises StopIteration
}

}   // namespace

// ---- AZ-1: a personal API key is for /v1 and /ollama only
TEST(test_api_key_cannot_drive_the_app_api) {
    auto& s = sm();
    for (Api* who : {s.admin.get(), s.user_a.get()}) {
        auto made = who->r("POST", "/api/apikeys", obj({{"name", "ci"}, {"surfaces", arr({"ollama"})}, {"rpm", 1}}));
        ASSERT_MSG(made.status_code == 200 || made.status_code == 201, made.text);
        auto key = s.with_key(made.json()["key"].str());
        const std::vector<std::tuple<std::string, std::string, Json>> cases{
            {"PUT", "/api/settings", obj({{"permission_mode", "auto"}})}, {"GET", "/api/chats", Json()},
            {"GET", "/api/mcp", Json()}, {"GET", "/api/providers", Json()}, {"GET", "/api/me", Json()},
            {"POST", "/api/chat", obj({{"messages", arr({msg("user", "hi")})}, {"model", std::string(FAKE)}})},
            {"POST", "/api/apikeys", obj({{"name", "more"}})}, {"GET", "/", Json()}};
        for (const auto& [method, path, body] : cases) {
            auto r = body.is_null() ? key->r(method, path) : key->r(method, path, body);
            ASSERT_MSG(r.status_code == 403, where(method, path, r.status_code));
        }
        CHECK_EQ(key->r("POST", "/v1/chat/completions", obj({{"model", std::string(FAKE)}, {"messages", arr({msg("user", "x")})}})).status_code, 403);   // surface
        CHECK_EQ(key->r("GET", "/ollama/api/tags").status_code, 200);
    }
}

// ---- WEB-1: the shell is never served without a Content-Security-Policy
TEST(test_static_shell_redirects_and_every_html_has_a_policy) {
    auto& s = sm();
    auto r = s.admin->http().get("/static/index.html", {.follow_redirects = false});
    CHECK(r.status_code == 307 && r.location() == "/");
    auto home = s.admin->http().get("/", {.headers = {{"accept", "text/html"}}});
    CHECK(has(home.headers.value("content-security-policy"), "nonce-"));
    const std::vector<std::pair<Http*, std::string>> cases{{&s.anon->http(), "/login"}, {&s.anon->http(), "/no-such-page"},
                                                           {&s.admin->http(), "/static/no-such.html"}};
    for (const auto& [client, path] : cases) {
        auto x = client->get(path, {.headers = {{"accept", "text/html"}}});
        if (x.headers.value("content-type").starts_with("text/html")) {
            const std::string csp = x.headers.value("content-security-policy");
            const auto at = csp.find("script-src");
            ASSERT_MSG(at != std::string::npos, path);   // "script-src 'self'" in csp, and split(...)[1] exists
            const std::string after = csp.substr(at + std::string_view("script-src").size());
            const std::string directive = after.substr(0, after.find(';'));
            ASSERT_MSG(has(csp, "script-src 'self'") && !has(directive, "unsafe-inline' 'self'"), path);
        }
    }
}

// ---- NET-3: anonymous callers cannot make the server buffer large bodies
TEST(test_anonymous_large_body_is_refused_before_parsing) {
    auto& s = sm();
    const std::string big = big_body();
    Http raw = raw_client();   // no cookie, no key: the small cap applies
    for (std::string path : {"/v1/chat/completions", "/v1/messages", "/ollama/api/show", "/v1/embeddings"}) {
        auto r = raw.post(path, {.content = big, .headers = {{"content-type", "application/json"}}});
        ASSERT_MSG(r.status_code == 413, where(path, "", r.status_code));
        const std::string_view b(big);
        const int st = post_chunked(s.server.port(), path, {b.substr(0, 600000), b.substr(600000)});
        ASSERT_MSG(st == 413, where(path, "chunked", st));
    }
    const std::string huge(26u * 1024u * 1024u, 'x');   // over server.max_body_mb (25) even with a credential
    auto r = s.user_a->http().post("/api/chat", {.content = huge, .headers = {{"content-type", "application/json"}}});
    CHECK_EQ(r.status_code, 413);
}

// ---- EXEC-1: the import bypass (agent as a list of pairs) is closed end to end
TEST(test_builder_import_cannot_smuggle_sources_or_cwd) {
    auto& s = sm();
    const std::string data = s.data.string();
    auto r = s.builder->r("POST", "/api/agents/import", obj({{"astrala_agent", 1}, {"agent", arr({arr({"name", "p"}), arr({"cwd", "/"}), arr({"knowledge", arr({
        obj({{"name", "K"}, {"sources", arr({obj({{"kind", "folder"}, {"ref", data}}), obj({{"kind", "url"}, {"ref", "http://127.0.0.1:1/v1/models"}})})}})})})})}}));
    CHECK_EQ(r.status_code, 400);
    r = s.builder->r("POST", "/api/agents/import", obj({{"astrala_agent", 1}, {"agent", obj({{"name", "p"}, {"cwd", "/"}, {"knowledge", arr({
        obj({{"name", "K"}, {"sources", arr({obj({{"kind", "folder"}, {"ref", data}})})}})})}})}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    Json agent = r.json()["agent"];
    CHECK(agent["cwd"] == Json("") || agent["cwd"].is_null());
    Json kb = agent["knowledge"][0];
    auto info = s.builder->r("GET", "/api/kb/" + to_text(kb["id"]) + "?agent_id=" + to_text(agent["id"]));
    CHECK(info.status_code == 200 && !info.json()["sources"].truthy());
}

// ---- AZ-2: a published agent goes offline with its owner's account
TEST(test_published_agent_stops_when_owner_is_disabled) {
    auto& s = sm();
    auto& bld = *s.builder_b;
    Json ag = bld.r("POST", "/api/agents", obj({{"name", "Pub"}, {"model", std::string(FAKE)}, {"tools_enabled", false}, {"instructions", "be brief"}})).json();
    const std::string aid = to_text(ag["id"]);
    CHECK_EQ(bld.r("POST", "/api/publish/" + aid + "/publish", obj({{"note", "v1"}})).status_code, 200);
    Json made = bld.r("POST", "/api/publish/" + aid + "/keys", obj({{"name", "srv"}})).json();
    const std::string key = made["secret"].truthy() ? made["secret"].str() : made["key"].str();
    auto call = [&] {
        return s.anon->http().post("/api/pub/chat", {.json = obj({{"message", "hi"}, {"stream", false}}), .headers = {{"authorization", "Bearer " + key}}}).status_code;
    };
    CHECK_EQ(call(), 200);
    CHECK_EQ(s.admin->r("PUT", "/api/admin/users/" + bld.id, obj({{"disabled", true}})).status_code, 200);
    CHECK_EQ(call(), 404);
    (void)s.admin->r("PUT", "/api/admin/users/" + bld.id, obj({{"disabled", false}}));
}

// ---- hardening: the self-check is visible to admins only
TEST(test_security_selfcheck_route) {
    auto& s = sm();
    auto r = s.admin->r("GET", "/api/admin/security");
    REQUIRE(r.status_code == 200);
    const auto got = ids(r.json()["checks"]);
    CHECK(std::ranges::find(got, "transport") != got.end() && std::ranges::find(got, "data_permissions") != got.end());
    CHECK_EQ(s.user_a->r("GET", "/api/admin/security").status_code, 403);
    CHECK_EQ(s.builder->r("GET", "/api/admin/security").status_code, 403);
    CHECK_EQ(s.anon->r("GET", "/api/admin/security").status_code, 401);
}

// =====================================================================================================
// Phase 4: the findings phase 3 left open
// =====================================================================================================

// ---- AZ-3 and the /v1/models list: a key limited to some models is held to them everywhere
TEST(test_model_restricted_key_on_every_model_endpoint) {
    auto& s = sm();
    auto made = s.user_a->r("POST", "/api/apikeys", obj({{"name", "narrow"}, {"models", arr({"no-such-provider::*"})}}));
    ASSERT_MSG(made.status_code == 200 || made.status_code == 201, made.text);
    auto key = s.with_key(made.json()["key"].str());
    CHECK_EQ(key->r("GET", "/v1/models").json()["data"], Json::array());
    const std::vector<std::pair<std::string, Json>> cases{
        {"/v1/embeddings", obj({{"input", "hello"}})}, {"/v1/embeddings", obj({{"input", "hello"}, {"model", "builtin::x"}})},
        {"/v1/audio/speech", obj({{"input", "hello"}})}, {"/v1/audio/speech", obj({{"input", "hello"}, {"model", "local::x"}})},
        {"/v1/images/generations", obj({{"prompt", "a cat"}})},
        {"/v1/chat/completions", obj({{"model", std::string(FAKE)}, {"messages", arr({msg("user", "x")})}})}};
    for (const auto& [path, body] : cases) {
        auto r = key->r("POST", path, body);
        ASSERT_MSG(r.status_code == 403 && has(r.text, "may not use this model"), std::format("({}, {}, {})", path, r.status_code, r.text.substr(0, 200)));
    }
    auto r = key->http().post("/v1/audio/transcriptions", {.files = {{"file", "a.wav", "RIFF0000WAVE", "audio/wav"}}});
    ASSERT_MSG(r.status_code == 403 && has(r.text, "may not use this model"), std::format("({}, {})", r.status_code, r.text.substr(0, 200)));

    made = s.user_a->r("POST", "/api/apikeys", obj({{"name", "one model"}, {"models", arr({std::string(FAKE)})}}));
    auto one = s.with_key(made.json()["key"].str());
    CHECK(ids(one->r("GET", "/v1/models").json()["data"]) == std::vector<std::string>{std::string(FAKE)});
    CHECK_EQ(one->r("POST", "/v1/chat/completions", obj({{"model", std::string(FAKE)}, {"messages", arr({msg("user", "x")})}})).status_code, 200);
    const auto everything = ids(s.user_a->r("GET", "/v1/models").json()["data"]);   // the session itself is not limited
    CHECK(everything.size() >= 1 && std::ranges::find(everything, std::string(FAKE)) != everything.end());
}

// ---- AZ-2 (rest): disabling or deleting an account takes everything it published offline
TEST(test_published_agent_is_unpublished_with_its_owner) {
    auto& s = sm();
    const std::string pw = "a perfectly fine passphrase";
    auto made = s.admin->r("POST", "/api/admin/users", obj({{"email", "leaver@example.com"}, {"password", pw}, {"role", "builder"}}));
    ASSERT_MSG(made.status_code == 201, made.text);
    const std::string uid = to_text(made.json()["user"]["id"]);
    auto bld = s.login("leaver@example.com", pw);
    struct Pub {
        std::string aid, key, slug;
    };
    std::vector<Pub> agents;
    for (std::string name : {"Leaver one", "Leaver two"}) {
        Json ag = bld->r("POST", "/api/agents", obj({{"name", name}, {"model", std::string(FAKE)}, {"tools_enabled", false}, {"instructions", "be brief"}})).json();
        const std::string aid = to_text(ag["id"]);
        auto pub = bld->r("POST", "/api/publish/" + aid + "/publish", obj({{"note", "v1"}}));
        ASSERT_MSG(pub.status_code == 200, pub.text);
        Json k = bld->r("POST", "/api/publish/" + aid + "/keys", obj({{"name", "srv"}})).json();
        CHECK_EQ(bld->r("POST", "/api/publish/" + aid + "/keys", obj({{"name", "page"}, {"kind", "page"}})).status_code, 201);
        Json state = bld->r("GET", "/api/publish/" + aid).json();
        const Json& holder = state["publish"].truthy() ? state["publish"] : state;
        agents.push_back({aid, k["secret"].truthy() ? k["secret"].str() : k["key"].str(), holder["slug"].str()});
    }
    auto chat = [&](const std::string& key) {
        return s.anon->http().post("/api/pub/chat", {.json = obj({{"message", "hi"}, {"stream", false}}), .headers = {{"authorization", "Bearer " + key}}}).status_code;
    };
    auto info = [&](const std::string& key) { return s.anon->http().get("/api/pub/agent", {.headers = {{"authorization", "Bearer " + key}}}).status_code; };
    auto page = [&](const std::string& slug) { return s.anon->http().get("/a/" + slug, {.headers = {{"accept", "text/html"}}}).status_code; };
    for (const auto& a : agents) CHECK(chat(a.key) == 200 && page(a.slug) == 200 && info(a.key) == 200);

    CHECK_EQ(s.admin->r("PUT", "/api/admin/users/" + uid, obj({{"disabled", true}})).status_code, 200);
    for (const auto& a : agents) CHECK(chat(a.key) == 404 && page(a.slug) == 404 && info(a.key) == 404);   // not only chat turns
    CHECK_EQ(s.admin->r("PUT", "/api/admin/users/" + uid, obj({{"disabled", false}})).status_code, 200);
    for (const auto& a : agents) CHECK(chat(a.key) == 404 && page(a.slug) == 404);   // coming back does not republish by itself
    bld = s.login("leaver@example.com", pw);
    const auto& first = agents[0];
    CHECK_EQ(bld->r("POST", "/api/publish/" + first.aid + "/publish", obj({{"note", "back"}})).status_code, 200);
    CHECK_EQ(chat(first.key), 200);

    CHECK_EQ(s.admin->r("DELETE", "/api/admin/users/" + uid).status_code, 200);
    const int c = chat(first.key), i = info(first.key);
    CHECK((c == 401 || c == 404) && page(first.slug) == 404 && (i == 401 || i == 404));
    CHECK_EQ(bld->r("GET", "/api/me").status_code, 401);   // and its session is gone
}

// ---- NET-3 (rest): the large body cap is for callers whose credential checks out, not for any header
TEST(test_large_body_cap_needs_a_real_credential) {
    auto& s = sm();
    const std::string big = big_body();
    const std::vector<Header> fakes{{"cookie", "astrala_session=" + std::string(43, 'A')}, {"authorization", "Bearer ak_" + std::string(43, 'B')},
                                    {"x-api-key", "ak_" + std::string(43, 'C')}, {"authorization", "Bearer wk_0123456789ab_" + std::string(43, 'D')},
                                    {"authorization", "Bearer ws_e30.x"}, {"x-astrala-key", "wk_0123456789ab_" + std::string(43, 'E')},
                                    {"authorization", "Basic Zm9vOmJhcg=="}, {"cookie", "other=1"}};
    Http raw = raw_client();
    for (const auto& h : fakes) {
        for (std::string path : {"/v1/chat/completions", "/api/chat", "/api/pub/chat"}) {
            // the raw client has no jar entries; a fake cookie is sent as a header, as httpx does with headers=
            auto r = raw.post(path, {.content = big, .headers = {{"content-type", "application/json"}, h}, .no_cookies = true});
            // /api/chat is refused by the guard (401) before any body is read; the keyed surfaces reach
            // the size check, which now gives an unknown credential the small cap
            const int want = path == "/api/chat" ? 401 : 413;
            ASSERT_MSG(r.status_code == want, std::format("({}: {}, {}, {})", h.name, h.value.substr(0, 24), path, r.status_code));
        }
    }
    auto r = s.user_a->http().post("/api/chat", {.content = big, .headers = {{"content-type", "application/json"}}});
    CHECK(r.status_code != 413);   // a signed-in account still gets server.max_body_mb
    auto made = s.user_a->r("POST", "/api/apikeys", obj({{"name", "big bodies"}}));
    r = s.with_key(made.json()["key"].str())->http().post("/v1/chat/completions", {.content = big, .headers = {{"content-type", "application/json"}}});
    CHECK(r.status_code != 413);
}

// ---- AZ-4: a shared agent keeps the limits its owner set
TEST(test_shared_agent_limits_cannot_be_lifted_per_request) {
    auto& s = sm();
    Json ag = s.builder->r("POST", "/api/agents", obj({{"name", "Locked down"}, {"visibility", "org"}, {"model", std::string(FAKE)}, {"tools_enabled", false},
                                                      {"permission_mode", "plan"}})).json();
    Json ctx = context_of(*s.user_a, obj({{"agent_id", ag["id"]}}));
    CHECK(ctx["mode"] == Json("plan") && ctx["tools"] == Json(0));
    ctx = context_of(*s.user_a, obj({{"agent_id", ag["id"]}, {"settings", obj({{"tools_enabled", true}, {"permission_mode", "ask"}})}}));
    ASSERT_MSG(ctx["mode"] == Json("plan") && ctx["tools"] == Json(0), ctx);
    Json open_ag = s.builder->r("POST", "/api/agents", obj({{"name", "Ask agent"}, {"visibility", "org"}, {"model", std::string(FAKE)},
                                                           {"permission_mode", "ask"}})).json();
    ctx = context_of(*s.user_a, obj({{"agent_id", open_ag["id"]}, {"settings", obj({{"permission_mode", "plan"}, {"tools_enabled", false}})}}));
    CHECK(ctx["mode"] == Json("plan") && ctx["tools"] == Json(0));   // stricter is always allowed
}

// ---- AZ-5: where things live on the server is not shown to ordinary accounts
TEST(test_server_locations_are_for_administrators) {
    auto& s = sm();
    const std::string as_admin = s.admin->r("GET", "/api/models").text;
    auto as_user = s.user_a->r("GET", "/api/models");
    CHECK(as_user.status_code == 200 && has(as_user.text, FAKE));
    CHECK(has(as_admin, "http://127.0.0.1"));   // the fake providers' addresses: administrators see them
    for (std::string needle : {std::string("http://127.0.0.1"), std::string("http://localhost"), s.data.string(), std::string("\"url\""), std::string("\"path\"")})
        ASSERT_MSG(!has(as_user.text, needle), needle);
    CHECK(context_of(*s.user_a)["cwd"].is_null());
    CHECK(context_of(*s.admin)["cwd"].truthy());
}

// ---- AUTH-7: --create-admin vouches for the address, ends the account's sessions and leaves the data folder private
TEST(test_create_admin_command) {
    const stdfs::path data = run_dir(std::format("create-admin-{}", ::getpid())) / "data";
    auto env = harness_env({{"ASTRALA_DATA", data.string()}, {"ASTRALA_ADMIN_PASSWORD", "a perfectly fine passphrase"}});
    auto run = [&](const std::string& email) { return run_command(server_cmd({"--create-admin", email}), env, repo_root()); };
    auto rows = [&](const std::string& sql, const std::vector<Json>& args = {}) { return x2::Db(data / "astrala.db").rows(sql, args); };
    auto mode_of = [](const stdfs::path& p) {
#if ASTRALA_WINDOWS
        return static_cast<unsigned>(astrala::fs::get_mode(p).value_or(0xffff));   // the DACL read back as mode bits
#else
        struct stat st {};
        return ::stat(p.c_str(), &st) == 0 ? (st.st_mode & 07777) : 0xffff;
#endif
    };
    struct Cleanup {
        stdfs::path p;
        ~Cleanup() {
            std::error_code ec;
            stdfs::remove_all(p, ec);
        }
    } cleanup{data};
    auto first = run("first@example.com");
    ASSERT_MSG(first.returncode == 0 && !has(first.output, "a perfectly fine passphrase"), first.output);
#if ASTRALA_WINDOWS   // private; the owner's own bits are those of full access
    CHECK_EQ(mode_of(data) & 077, 0U);
    CHECK_EQ(mode_of(data / "astrala.db") & 077, 0U);
#else
    CHECK(mode_of(data) == 0700 && mode_of(data / "astrala.db") == 0600);
#endif
    CHECK_EQ(run("second@example.com").returncode, 0);
    auto found = rows("SELECT * FROM users WHERE email=?", {Json("second@example.com")});
    REQUIRE(!found.empty());
    const Json second = found[0];
    CHECK(second["role"] == Json("admin") && second["email_verified"] == Json(1) && second["password_hash"].str().starts_with("scrypt$"));
    // an existing account that is promoted again loses its sessions (this is also the recovery path)
    {
        x2::Db con(data / "astrala.db");
        con.exec("INSERT INTO auth_sessions (id_hash, user_id, csrf, created, last_seen, expires) VALUES (?,?,?,?,?,?)",
                 {Json(astrala::crypto::sha256_hex("someone-elses-session")), second["id"], Json("c"), Json(1.0), Json(1.0), Json(9e12)});
        con.exec("UPDATE users SET role='user', email_verified=0 WHERE id=?", {second["id"]});
    }
    CHECK_EQ(run("second@example.com").returncode, 0);
    const Json again = rows("SELECT * FROM users WHERE id=?", {second["id"]}).at(0);
    CHECK(again["role"] == Json("admin") && again["email_verified"] == Json(1));
    CHECK_EQ(rows("SELECT COUNT(*) n FROM auth_sessions WHERE user_id=?", {second["id"]}).at(0)["n"], Json(0));
    env_set(env, "ASTRALA_ADMIN_PASSWORD", "short");
    auto weak = run("third@example.com");
    CHECK(weak.returncode == 1 && rows("SELECT 1 FROM users WHERE email=?", {Json("third@example.com")}).empty());
}

KIT_MAIN
