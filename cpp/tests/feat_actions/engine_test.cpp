// Connections, actions, request building, the guarded HTTP call and OpenAPI import (WP-12): ports of
// tests/unit/test_actions.py plus hostile path/query/header inputs. The fake API is a loopback server on port 19101
// reached through the netclient test seam (DNS answers are fake public addresses; the guard stays in force).
#include <zlib.h>

#include <filesystem>
#include <format>
#include <string>

#include "astrala/base/encoding.hpp"
#include "astrala/crypto/codec.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_actions/vault.hpp"
#include "engine.hpp"
#include "netclient/support.hpp"
#include "state.hpp"
#include "test.hpp"

namespace {
#include "schema.sql.inc"
}

using namespace astrala;
using namespace astrala::feat_actions;
namespace fs = std::filesystem;

namespace {

constexpr std::uint16_t kApiPort = 19101;
const std::string kSecret = "s3cr3t-T0KEN-value-0123456789";

struct Env {
    Env() {
        const fs::path dir = fs::path(ASTRALA_APP_SCRATCH) / std::format("engine-{}", counter++);
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        auto d = db::Database::open(dir / "a.db");
        db = std::make_unique<db::Database>(std::move(*d));
        (void)db->script(kSchema);
        vault = std::make_unique<Vault>(*db, dir / "vault.key");
        (void)vault->put("user", "alice", "TOKEN", Json(kSecret), "alice");
        store = std::make_unique<Store>(*db);
        auto r = std::make_shared<nt::FakeResolver>();
        r->set("api.example.com", {"93.184.216.34"});
        r->set("evil.example.com", {"93.184.216.99"});
        r->set("mixed.example.com", {"93.184.216.34", "10.0.0.5"});
        r->set("auth.example.com", {"93.184.216.50"});
        net.resolver = r;
        net.test.connect_override = [](const netclient::IpAddress&, std::uint16_t) {
            return std::optional<netclient::Endpoint>(netclient::Endpoint{*netclient::parse_ip("127.0.0.1"), kApiPort});
        };
        rec.respond = [this](const nt::SeenRequest& q) {
            std::string host = q.headers.contains("host") ? q.headers.at("host") : std::string();
            std::string path = q.target.substr(0, q.target.find('?'));
            auto it = routes.find(host + path);
            if (it == routes.end()) return nt::http_response(404, {{"Content-Type", "application/json"}}, "{\"error\":\"no route\"}");
            return it->second(q);
        };
        server = std::make_unique<nt::RawServer>(kApiPort, rec.handler());
        token_cache().clear();
    }
    Json conn(const Json& body, std::string_view user = "alice", bool server_mode = true) {
        auto clean = clean_connection(body, server_mode);
        if (!clean) return Json();
        auto saved = store->save_connection(user, *clean, {}, "user", 1.0);
        auto c = store->connection(user, (*saved)["id"].str());
        return c && *c ? **c : Json();
    }
    std::unique_ptr<db::Database> db;
    std::unique_ptr<Vault> vault;
    std::unique_ptr<Store> store;
    Net net;
    nt::Recorder rec;
    std::map<std::string, std::function<std::string(const nt::SeenRequest&)>> routes;
    std::unique_ptr<nt::RawServer> server;
    static inline int counter = 0;
};

Json base_conn(std::string_view scheme = "http") {
    return Json::object({{"name", "Ex"}, {"base_url", std::string(scheme) + "://api.example.com/v1"},
                         {"auth", Json::object({{"type", "bearer"}, {"value", "{{secret:TOKEN}}"}})}});
}

Json the_action(std::string_view method = "GET") {
    Json props = Json::object({{"id", Json::object({{"type", "string"}, {"x-in", "path"}})},
                               {"verbose", Json::object({{"type", "boolean"}, {"x-in", "query"}})},
                               {"X-Trace", Json::object({{"type", "string"}, {"x-in", "header"}})},
                               {"note", Json::object({{"type", "string"}, {"x-in", "body"}})}});
    auto a = clean_action(Json::object({{"name", "get_user"}, {"method", method}, {"path", "/users/{id}"},
                                        {"params", Json::object({{"type", "object"}, {"properties", props}})}}));
    Json out = a ? *a : Json();
    out.set("id", "x");
    return out;
}

std::string ok_json(std::string_view body) { return nt::http_response(200, {{"Content-Type", "application/json"}}, std::string(body)); }

}   // namespace

TEST(bad_base_urls_refused_in_server_mode) {
    for (auto url : {"http://127.0.0.1:8000", "http://10.0.0.1", "http://169.254.169.254", "http://localhost", "ftp://api.example.com",
                     "http://user:pw@api.example.com", "http://2130706433", "https://api.example.com/x?q=1", "http://[::ffff:127.0.0.1]",
                     "https://api.example.com:22", "http://0x7f.0.0.1", "https://api.example.com\\@evil.com", "https://api.example.com/a#f"})
        CHECK(!check_base_url(url, true, false).has_value());
    auto e = check_base_url("https://api.example.com:22", true, false);
    REQUIRE(!e.has_value());
    CHECK_EQ(e.error().message, std::string("Port 22 is not allowed."));
}

TEST(local_address_only_explicit_and_local_mode) {
    auto ok = check_base_url("http://127.0.0.1:8123", false, true);
    REQUIRE(ok.has_value());
    CHECK_EQ(*ok, std::string("http://127.0.0.1:8123"));
    CHECK(!check_base_url("http://127.0.0.1:8123", true, true).has_value());
    CHECK(!check_base_url("http://127.0.0.1:8123", false, false).has_value());
    CHECK(!check_base_url("http://localhost:8123", false, true).has_value());
}

TEST(plain_credentials_refused) {
    for (const Json& auth : {Json::object({{"type", "bearer"}, {"value", "abc"}}), Json::object({{"type", "api_key"}, {"value", "abc"}}),
                             Json::object({{"type", "basic"}, {"username", "u"}, {"password", "pw"}}),
                             Json::object({{"type", "oauth2_cc"}, {"token_url", "https://auth.example.com/t"}, {"client_id", "c"},
                                           {"client_secret", "s"}})}) {
        auto r = clean_connection(Json::object({{"name", "x"}, {"base_url", "https://api.example.com"}, {"auth", auth}}), true);
        REQUIRE(!r.has_value());
        CHECK(r.error().message.contains("vault reference"));
    }
    auto r = clean_connection(Json::object({{"name", "x"}, {"base_url", "https://api.example.com"},
                                            {"headers", Json::object({{"X-Api-Key", "raw"}})}}), true);
    REQUIRE(!r.has_value());
    CHECK(r.error().message.contains("credential"));
    // CR/LF in a header value, forbidden header names.
    CHECK(!clean_connection(Json::object({{"name", "x"}, {"base_url", "https://api.example.com"},
                                          {"headers", Json::object({{"X-A", "a\r\nB: c"}})}}), true).has_value());
    CHECK(!clean_connection(Json::object({{"name", "x"}, {"base_url", "https://api.example.com"},
                                          {"headers", Json::object({{"Host", "evil"}})}}), true).has_value());
}

TEST(action_validation) {
    for (const Json& bad : {Json::object({{"name", "Bad Name"}}), Json::object({{"name", "a"}, {"path", "/../etc"}}),
                            Json::object({{"name", "a"}, {"path", "nopath"}}), Json::object({{"name", "a"}, {"path", "/x/{id}"}}),
                            Json::object({{"name", "a"}, {"method", "TRACE"}}), Json::object({{"name", "a"}, {"path", "/x/{{secret:TOKEN}}"}}),
                            Json::object({{"name", "a"}, {"path", "//evil.com/x"}}), Json::object({{"name", "a"}, {"path", "/a\\b c"}}),
                            Json::object({{"name", "a"}, {"path", "/a?x={id}"}}),
                            Json::object({{"name", "a"}, {"params", Json::object({{"properties", Json::object({{"Authorization", Json::object({{"x-in", "header"}})}})}})}}),
                            Json::object({{"name", "a"}, {"params", Json::object({{"properties", Json::object({{"Host", Json::object({{"x-in", "header"}})}})}})}})})
        CHECK(!clean_action(bad).has_value());
    CHECK(clean_action(Json::object({{"name", "a"}, {"method", "POST"}}))->find("needs_approval")->truthy());
    CHECK(!clean_action(Json::object({{"name", "a"}, {"method", "GET"}}))->find("needs_approval")->truthy());
}

TEST(template_mapping_and_hostile_values) {
    Env env;
    const Json conn = env.conn(base_conn("https"));
    REQUIRE(conn.is_object());
    auto req = build_request(the_action("POST"), conn,
                             Json::object({{"id", "a/b c"}, {"verbose", "yes"}, {"X-Trace", "t1"}, {"note", "hi"}, {"unknown", "dropped"}}));
    REQUIRE(req.has_value());
    CHECK_EQ(req->url, std::string("https://api.example.com/v1/users/a%2Fb%20c?verbose=true"));
    REQUIRE(req->headers.size() == 2u);
    CHECK((req->headers[0] == std::pair<std::string, std::string>("X-Trace", "t1")));
    CHECK((req->headers[1] == std::pair<std::string, std::string>("content-type", "application/json")));
    CHECK_EQ(*req->content, std::string("{\"note\": \"hi\"}"));
    for (const Json& bad : {Json::object({{"id", ".."}}), Json::object(), Json::object({{"id", "x"}, {"X-Trace", "a\r\nInjected: 1"}}),
                            Json::object({{"id", "."}}), Json::object({{"id", Json::object()}})})
        CHECK(!build_request(the_action(), conn, bad).has_value());
    // Separators and tricks are encoded into one path segment; the host never changes.
    for (auto v : {"../../admin", "//evil.com", "@evil.com", "a\\b", "%2e%2e%2f", "a?b=c#d", "x\r\ny"}) {
        auto r = build_request(the_action(), conn, Json::object({{"id", v}}));
        REQUIRE(r.has_value());
        CHECK(r->url.starts_with("https://api.example.com/v1/users/"));
        const std::string seg = r->url.substr(std::string("https://api.example.com/v1/users/").size());
        CHECK(seg.find_first_of("/?#@\\\r\n") == std::string::npos);
    }
    auto lit = build_request(the_action(), conn, Json::object({{"id", "{{secret:TOKEN}}"}}));
    REQUIRE(lit.has_value());
    CHECK(!lit->url.contains(kSecret));
}

TEST(extraction) {
    auto data = Json::parse(R"({"data": {"items": [{"name": "a", "n": 1}, {"name": "b"}]}, "x y": [5, 6]})");
    REQUIRE(data.has_value());
    CHECK(*extract(*data, "$.data.items[*].name") == *Json::parse(R"(["a","b"])"));
    CHECK(*extract(*data, "$.data.items[0].n") == Json(1));
    CHECK(*extract(*data, "data.items[-1].name") == Json("b"));
    CHECK(*extract(*data, "$['x y'][1]") == Json(6));
    CHECK(extract(*data, "$.missing")->is_null());
    CHECK(!parse_path("$.a; import os").has_value());
}

TEST(execute_bearer_masks_echoed_secret) {
    Env env;
    const Json conn = env.conn(base_conn());
    env.routes["api.example.com/v1/users/7"] = [](const nt::SeenRequest& q) {
        return ok_json(std::format(R"({{"auth": "{}", "user": {{"name": "Ann"}}}})", q.headers.at("authorization")));
    };
    auto out = execute(*env.vault, env.net, conn, the_action(), Json::object({{"id", "7"}}), "alice", true, {});
    REQUIRE(out.has_value());
    const auto seen = env.rec.all();
    REQUIRE(!seen.empty());
    CHECK_EQ(seen.back().headers.at("authorization"), "Bearer " + kSecret);
    CHECK_EQ(seen.back().headers.at("host"), std::string("api.example.com"));
    CHECK((*out)["ok"] == Json(true));
    CHECK((*out)["text"].str().contains("Ann"));
    CHECK(!python_json_dumps(*out).contains(kSecret));
    CHECK((*out)["request"]["headers"]["authorization"] == Json("****"));
    auto audit = env.db->query("SELECT kind, detail FROM act_audit WHERE kind='secret.use'");
    REQUIRE(audit.has_value() && !audit->empty());
    for (const auto& r : *audit) CHECK(!std::string(r.text_or("detail", "")).contains(kSecret));
}

TEST(api_key_in_query_and_basic_masked) {
    Env env;
    const Json c1 = env.conn(Json::object({{"name", "Q"}, {"base_url", "http://api.example.com"},
                                           {"auth", Json::object({{"type", "api_key"}, {"in", "query"}, {"name", "key"}, {"value", "{{secret:TOKEN}}"}})}}));
    env.routes["api.example.com/users/1"] = [](const nt::SeenRequest& q) { return nt::http_response(200, {{"Content-Type", "text/plain"}}, "you sent " + q.target); };
    auto out = execute(*env.vault, env.net, c1, the_action(), Json::object({{"id", "1"}}), "alice", true, {});
    REQUIRE(out.has_value());
    CHECK(env.rec.all().back().target.contains("key=" + kSecret));
    CHECK(!python_json_dumps(*out).contains(kSecret));
    CHECK((*out)["request"]["url"].str().contains("key=****"));
    const Json c2 = env.conn(Json::object({{"name", "B"}, {"base_url", "http://api.example.com"},
                                           {"auth", Json::object({{"type", "basic"}, {"username", "bob"}, {"password", "{{secret:TOKEN}}"}})}}));
    env.routes["api.example.com/users/2"] = [](const nt::SeenRequest& q) { return nt::http_response(200, {{"Content-Type", "text/plain"}}, q.headers.at("authorization")); };
    out = execute(*env.vault, env.net, c2, the_action(), Json::object({{"id", "2"}}), "alice", true, {});
    REQUIRE(out.has_value());
    const std::string enc = encoding::base64_encode("bob:" + kSecret);
    CHECK(!python_json_dumps(*out).contains(enc));
    CHECK(!python_json_dumps(*out).contains(kSecret));
}

TEST(other_users_secret_not_resolvable) {
    Env env;
    auto clean = clean_connection(Json::object({{"name", "Ex"}, {"base_url", "https://api.example.com"},
                                                {"auth", Json::object({{"type", "bearer"}, {"value", "{{secret:TOKEN}}"}})}}), true);
    auto c = env.store->save_connection("bob", *clean, {}, "user", 1.0);
    REQUIRE(c.has_value());
    CHECK(!env.store->connection("alice", (*c)["id"].str())->has_value());
    auto conn = env.store->connection("bob", (*c)["id"].str());
    auto out = execute(*env.vault, env.net, **conn, the_action(), Json::object({{"id", "1"}}), "bob", true, {});
    REQUIRE(!out.has_value());
    CHECK(out.error().message.contains("No secret"));
}

TEST(oauth2_client_credentials_cached) {
    Env env;
    REQUIRE(env.vault->put("user", "alice", "CS", Json("client-secret-abcdef"), "alice").has_value());
    // https is covered by the netclient TLS tests; here the token endpoint is the allowed local address (local mode).
    const Json conn = env.conn(Json::object({{"name", "O"}, {"base_url", "http://127.0.0.1:19101"}, {"allow_local", true},
                                             {"auth", Json::object({{"type", "oauth2_cc"}, {"token_url", "http://127.0.0.1:19101/token"},
                                                                    {"client_id", "cid"}, {"client_secret", "{{secret:CS}}"}, {"scope", "read"}})}}),
                               "alice", false);
    REQUIRE(conn.is_object());
    int calls = 0;
    std::string first_body;
    env.routes["127.0.0.1:19101/token"] = [&](const nt::SeenRequest& q) {
        ++calls;
        first_body = q.body;
        return ok_json(R"({"access_token": "AT-0123456789", "expires_in": 3600})");
    };
    env.routes["127.0.0.1:19101/users/1"] = [](const nt::SeenRequest& q) { return ok_json(std::format(R"({{"h": "{}"}})", q.headers.at("authorization"))); };
    for (int i = 0; i < 2; ++i) {
        auto out = execute(*env.vault, env.net, conn, the_action(), Json::object({{"id", "1"}}), "alice", false, {});
        REQUIRE(out.has_value());
        CHECK((*out)["ok"] == Json(true));
        CHECK(!python_json_dumps(*out).contains("AT-0123456789"));
    }
    CHECK_EQ(calls, 1);
    CHECK(first_body.contains("grant_type=client_credentials"));
}

TEST(guard_refuses_private_mixed_dns_and_other_hosts) {
    Env env;
    HttpOptions server;
    for (auto url : {"https://mixed.example.com/x", "http://127.0.0.1/x", "http://169.254.169.254/latest/meta-data", "http://[::1]/x",
                     "http://nonexistent.example.com/x"})
        CHECK(!guarded_request(env.net, "GET", url, {}, std::nullopt, server, {}).has_value());
    env.routes["127.0.0.1:9/ok"] = [](const nt::SeenRequest&) { return nt::http_response(200, {}, "local"); };
    HttpOptions local;
    local.server_mode = false;
    local.allow_local = true;
    auto r = guarded_request(env.net, "GET", "http://127.0.0.1:9/ok", {}, std::nullopt, local, {});
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    HttpOptions both = local;
    both.server_mode = true;
    CHECK(!guarded_request(env.net, "GET", "http://127.0.0.1:9/ok", {}, std::nullopt, both, {}).has_value());
    auto port = guarded_request(env.net, "GET", "https://api.example.com:22/x", {}, std::nullopt, server, {});
    REQUIRE(!port.has_value());
    CHECK_EQ(port.error().message, std::string("Port 22 is not allowed."));
}

TEST(redirects_same_origin_only_and_secrets_never_follow) {
    Env env;
    env.routes["api.example.com/a"] = [](const nt::SeenRequest&) { return nt::http_response(302, {{"Location", "/b"}}, ""); };
    env.routes["api.example.com/b"] = [](const nt::SeenRequest& q) {
        return nt::http_response(200, {}, "B " + (q.headers.contains("authorization") ? q.headers.at("authorization") : std::string()));
    };
    env.routes["api.example.com/c"] = [](const nt::SeenRequest&) { return nt::http_response(302, {{"Location", "https://evil.example.com/steal"}}, ""); };
    env.routes["api.example.com/d"] = [](const nt::SeenRequest&) { return nt::http_response(302, {{"Location", "http://169.254.169.254/"}}, ""); };
    env.routes["api.example.com/e"] = [](const nt::SeenRequest&) { return nt::http_response(302, {{"Location", "//evil.example.com/x"}}, ""); };
    env.routes["api.example.com/f"] = [](const nt::SeenRequest&) { return nt::http_response(302, {{"Location", "http://api.example.com@evil.example.com/"}}, ""); };
    HttpOptions o;
    HeaderList h{{"authorization", "Bearer x"}};
    auto r = guarded_request(env.net, "GET", "http://api.example.com/a", h, std::nullopt, o, {});
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    CHECK_EQ(r->body, std::string("B Bearer x"));
    for (auto path : {"/c", "/d", "/e", "/f"}) {
        auto x = guarded_request(env.net, "GET", std::string("http://api.example.com") + path, h, std::nullopt, o, {});
        REQUIRE(x.has_value());
        CHECK(x->redirect_refused);
        CHECK_EQ(x->status, 302);
    }
    for (const auto& s : env.rec.all()) CHECK(s.headers.at("host") == "api.example.com");
}

TEST(response_size_cap_and_gzip) {
    Env env;
    env.routes["api.example.com/big"] = [](const nt::SeenRequest&) { return nt::http_response(200, {}, std::string(5000, 'x')); };
    HttpOptions o;
    o.max_bytes = 1024;
    auto r = guarded_request(env.net, "GET", "http://api.example.com/big", {}, std::nullopt, o, {});
    REQUIRE(r.has_value());
    CHECK(r->truncated);
    CHECK_EQ(r->body.size(), 1024u);
    // A gzip bomb is cut at the size cap while inflating.
    std::string plain(4 << 20, 'a');
    uLongf n = compressBound(static_cast<uLong>(plain.size())) + 32;
    std::string gz(n, '\0');
    z_stream zs{};
    deflateInit2(&zs, 9, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
    zs.next_in = reinterpret_cast<Bytef*>(plain.data());
    zs.avail_in = static_cast<uInt>(plain.size());
    zs.next_out = reinterpret_cast<Bytef*>(gz.data());
    zs.avail_out = static_cast<uInt>(gz.size());
    deflate(&zs, Z_FINISH);
    gz.resize(zs.total_out);
    deflateEnd(&zs);
    env.routes["api.example.com/gz"] = [gz](const nt::SeenRequest&) { return nt::http_response(200, {{"Content-Encoding", "gzip"}}, gz); };
    r = guarded_request(env.net, "GET", "http://api.example.com/gz", {}, std::nullopt, o, {});
    REQUIRE(r.has_value());
    CHECK(r->truncated);
    CHECK_EQ(r->body.size(), 1024u);
    env.routes["api.example.com/br"] = [](const nt::SeenRequest&) { return nt::http_response(200, {{"Content-Encoding", "br"}}, "xx"); };
    CHECK(!guarded_request(env.net, "GET", "http://api.example.com/br", {}, std::nullopt, o, {}).has_value());
}

TEST(openapi_operations_to_actions) {
    const char* spec = R"({"openapi": "3.0.1", "info": {"title": "Pets"}, "servers": [{"url": "https://api.example.com/v1"}],
      "paths": {"/pets/{petId}": {"parameters": [{"$ref": "#/components/parameters/PetId"}],
                 "get": {"operationId": "getPet", "summary": "Get a pet",
                         "parameters": [{"name": "fields", "in": "query", "schema": {"type": "string"}}, {"name": "Authorization", "in": "header"}]},
                 "delete": {"summary": "Delete"}},
                "/pets": {"post": {"operationId": "createPet", "requestBody": {"content": {"application/json": {"schema": {"$ref": "#/components/schemas/Pet"}}}}}}},
      "components": {"parameters": {"PetId": {"name": "petId", "in": "path", "required": true, "schema": {"type": "integer"}}},
                     "schemas": {"Pet": {"type": "object", "required": ["name"],
                                 "properties": {"name": {"type": "string"}, "tag": {"type": "string"}, "parent": {"$ref": "#/components/schemas/Pet"}}}}}})";
    auto doc = load_spec(Json(spec));
    REQUIRE(doc.has_value());
    auto out = operations(*doc);
    REQUIRE(out.has_value());
    CHECK((*out)["title"] == Json("Pets"));
    std::set<std::string> names;
    for (const auto& o : (*out)["operations"].items()) {
        names.insert(o["name"].str());
        CHECK(clean_action(Json::object({{"name", o["name"]}, {"method", o["method"]}, {"path", o["path"]}, {"params", o["params"]}})).has_value());
        if (o["name"] == Json("get_pet")) {
            CHECK(o["params"]["properties"]["petId"] == *Json::parse(R"({"type": "integer", "x-in": "path"})"));
            CHECK(!o["params"]["properties"].contains("Authorization"));
        }
        if (o["name"] == Json("create_pet")) {
            CHECK(o["params"]["required"] == *Json::parse(R"(["name"])"));
            CHECK(o["needs_approval"] == Json(true));
        }
    }
    CHECK((names == std::set<std::string>{"get_pet", "delete_pets_pet_id", "create_pet"}));
}

TEST(openapi_yaml_safe_and_hostile_documents) {
    auto ok = load_spec(Json("openapi: 3.0.0\ninfo: {title: Y}\npaths:\n  /a:\n    get: {operationId: listA}\n"));
    REQUIRE(ok.has_value());
    CHECK((*operations(*ok))["operations"][0]["name"] == Json("list_a"));
    std::vector<std::string> hostile = {
        "openapi: 3.0.0\na: &a [x, x, x]\nb: &b [*a, *a, *a]\nc: [*b, *b, *b]\npaths: {}\n",
        "!!python/object/apply:os.system ['echo hi']",
        "openapi: 3.0.0\npaths: !!python/name:os.system\n",
        "swagger: '2.0'\npaths: {}\n",
        std::string(kMaxSpecBytes + 10, 'x'),
        std::string(5000, '[') + std::string(5000, ']'),
        R"({"openapi": "3.0.0", "paths": {"/a": {"get": {"parameters": [{"$ref": "https://evil.example.com/p.json"}]}}}})",
        R"({"openapi": "3.0.0", "paths": {"/a": {"get": {"parameters": [{"$ref": "#/nope"}]}}}})",
    };
    for (const auto& text : hostile) {
        auto d = load_spec(Json(text));
        if (d) CHECK(!operations(*d).has_value());
    }
    // A reference fan-out that would explode is capped.
    Json comps = Json::object();
    for (int i = 0; i < 12; ++i) {
        Json props = Json::object();
        for (int j = 0; j < 8; ++j) props.set(std::format("p{}", j), Json::object({{"$ref", std::format("#/components/schemas/S{}", i + 1)}}));
        comps.set(std::format("S{}", i), Json::object({{"type", "object"}, {"properties", props}}));
    }
    comps.set("S12", Json::object({{"type", "string"}}));
    Json fan = Json::object({{"openapi", "3.0.0"},
                             {"paths", *Json::parse(R"({"/a": {"post": {"requestBody": {"content": {"application/json": {"schema": {"$ref": "#/components/schemas/S0"}}}}}}})")},
                             {"components", Json::object({{"schemas", comps}})}});
    auto d = load_spec(Json(python_json_dumps(fan)));
    REQUIRE(d.has_value());
    auto ops = operations(*d);
    REQUIRE(!ops.has_value());
    CHECK(ops.error().message.contains("too many"));
}
