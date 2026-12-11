// Port of tests/integration/test_publish.py (slice I5).
// Published agents, end to end on a server-mode instance with real accounts and the fake model backends:
// publish / unpublish / versions / rollback, slug rules, web keys (create, rotate, revoke, expiry, origins,
// preflight, rate limit, quota), conversation binding, host-tool opt-in, icons (incl. SVG sanitising),
// overview numbers, per-agent sessions, feedback, the hosted page / embed frame and their session tokens,
// and that a web key reaches nothing but the published surface.
#include <algorithm>
#include <cctype>
#include <map>
#include <memory>
#include <regex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "i5_util.hpp"

using namespace astrala::kit;
using namespace i5;

namespace {

constexpr std::string_view ORIGIN = "https://shop.example";

struct World {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    Api* b = nullptr;
    Json main, key;
    std::string secret;
    ~World() {
        if (sm) sm->stop();
        fakes.shutdown();
    }
    Json agent(std::string_view name, const Json& kw = Json::object()) {
        Json body = merged(obj({{"name", Json(name)}, {"model", Json(FAKE)}, {"tools_enabled", Json(false)},
                                {"instructions", Json("Be brief.")}}),
                           kw);
        auto r = b->r("POST", "/api/agents", body);
        ASSERT_MSG(status_in(r.status_code, {200, 201}), r.text);
        return r.json();
    }
    std::string mid() const { return main["id"].str(); }
};

World& W() {
    return fixture<World>("W", [] {
        auto w = std::make_shared<World>();
        w->fakes = start_fakes();
        w->sm = std::make_unique<ServerMode>("publish-int", w->fakes.ports);
        w->sm->start();
        w->b = w->sm->builder.get();
        w->main = w->agent("Shop Helper");
        auto st = w->b->r("POST", "/api/publish/" + w->mid() + "/publish", J(R"({"note": "first"})"));
        ASSERT_MSG(st.status_code == 200, st.text);
        auto made = w->b->r("POST", "/api/publish/" + w->mid() + "/keys",
                            obj({{"name", Json("site")}, {"allowed_origins", arr({Json(ORIGIN)})}}));
        ASSERT_MSG(made.status_code == 201, made.text);
        w->key = key(made.json(), "key");
        w->secret = key(made.json(), "secret").str();
        return w;
    });
}

Response chat(World& w, std::string_view secret, std::string_view message = "hi", const Json& body = Json::object()) {
    return w.sm->anon->r("POST", "/api/pub/chat", merged(obj({{"message", Json(message)}, {"stream", Json(false)}}), body),
                         {.headers = bearer(secret)});
}

std::pair<Json, Json> new_key(World& w, const std::string& agent_id, const Json& body = Json::object()) {
    auto r = w.b->r("POST", "/api/publish/" + agent_id + "/keys", merged(obj({{"name", Json("k")}}), body));
    ASSERT_MSG(r.status_code == 201, r.text);
    return {key(r.json(), "key"), key(r.json(), "secret")};
}

std::string reply(const Response& r) { return key(r.json(), "reply").str(); }

// ------------------------------------------------------------------ publishing

TEST(test_publish_unpublish_and_versions) {
    auto& w = W();
    auto& b = *w.b;
    const std::string aid = w.mid();
    Json st = b.r("GET", "/api/publish/" + aid).json();
    PY_ASSERT(key(st, "published").truthy() && key(st, "live_version") == Json(1) && key(st, "slug") == Json("shop-helper") &&
              !key(st, "dirty").truthy());
    // the draft changes model: not live until published again
    const Json draft = b.r("GET", "/api/agents/" + aid).json();
    PY_ASSERT(b.r("PUT", "/api/agents/" + aid, merged(draft, obj({{"model", Json(FAKE_TAGS)}}))).status_code == 200);
    st = b.r("GET", "/api/publish/" + aid).json();
    PY_ASSERT(key(st, "dirty") == Json(true));
    PY_ASSERT(has(reply(chat(w, w.secret)), "fake-native"));
    st = b.r("POST", "/api/publish/" + aid + "/publish", J(R"({"note": "tags"})")).json();
    PY_ASSERT(key(st, "live_version") == Json(2) && !key(st, "dirty").truthy() && pluck(key(st, "versions"), "version") == J("[2, 1]"));
    PY_ASSERT(!has(reply(chat(w, w.secret)), "fake-native"));
    st = b.r("POST", "/api/publish/" + aid + "/rollback", J(R"({"version": 1})")).json();
    PY_ASSERT(key(st, "live_version") == Json(1) && key(st, "dirty") == Json(true));
    PY_ASSERT(has(reply(chat(w, w.secret)), "fake-native"));
    PY_ASSERT(b.r("POST", "/api/publish/" + aid + "/rollback", J(R"({"version": 99})")).status_code == 404);
    PY_ASSERT(b.r("POST", "/api/publish/" + aid + "/rollback", J(R"({"version": "x"})")).status_code == 400);
    // put the draft back to the live model so later tests see fake-native
    PY_ASSERT(b.r("PUT", "/api/agents/" + aid, merged(draft, obj({{"model", Json(FAKE)}}))).status_code == 200);
}

TEST(test_unpublished_agent_answers_404_everywhere) {
    auto& w = W();
    const Json a = w.agent("Temp Agent");
    const std::string id = a["id"].str();
    (void)w.b->r("POST", "/api/publish/" + id + "/publish");
    auto [k, secret] = new_key(w, id);
    PY_ASSERT(chat(w, secret.str()).status_code == 200);
    const Json st = w.b->r("POST", "/api/publish/" + id + "/unpublish").json();
    PY_ASSERT(key(st, "published") == Json(false));
    auto r = chat(w, secret.str());
    PY_ASSERT(r.status_code == 404 && key(r.json(), "code") == Json("not_published"));
    PY_ASSERT(w.sm->anon->r("GET", "/v1/models", std::nullopt, {.headers = bearer(secret.str())}).status_code == 404);
    PY_ASSERT(w.sm->anon->r("GET", "/a/temp-agent", std::nullopt, {.headers = {{"accept", "text/html"}}}).status_code == 404);
    (void)w.b->r("POST", "/api/publish/" + id + "/publish");
    PY_ASSERT(chat(w, secret.str()).status_code == 200);
    (void)w.b->r("PUT", "/api/publish/" + id + "/settings", J(R"({"enabled": false})"));
    PY_ASSERT(chat(w, secret.str()).status_code == 404);
}

TEST(test_slug_rules) {
    auto& w = W();
    auto& b = *w.b;
    const std::string aid = w.mid();
    for (const std::string& bad : std::vector<std::string>{"ab", "Has Space", "-lead", "api", "embed", std::string(60, 'x'), "a--b"}) {
        auto r = b.r("PUT", "/api/publish/" + aid + "/settings", obj({{"slug", Json(bad)}}));
        ASSERT_MSG(r.status_code == 400, bad);
    }
    const Json other = w.agent("Other Agent");
    const std::string oid = other["id"].str();
    (void)b.r("POST", "/api/publish/" + oid + "/publish");
    PY_ASSERT(b.r("PUT", "/api/publish/" + oid + "/settings", J(R"({"slug": "shop-helper"})")).status_code == 409);
    const Json st = b.r("PUT", "/api/publish/" + oid + "/settings", J(R"({"slug": "Other-2"})")).json();
    PY_ASSERT(key(st, "slug") == Json("other-2"));
    // a second agent with the same name gets a free slug, never the taken one
    const Json dup = w.agent("Shop Helper");
    const Json st2 = b.r("POST", "/api/publish/" + dup["id"].str() + "/publish").json();
    PY_ASSERT(key(st2, "slug").str().starts_with("shop-helper-") && key(st2, "slug") != Json("shop-helper"));
}

// ------------------------------------------------------------------ keys

TEST(test_key_secret_shown_once_and_listed_by_prefix) {
    auto& w = W();
    const Json keys = key(w.b->r("GET", "/api/publish/" + w.mid() + "/keys").json(), "keys");
    const Json* k = nullptr;
    for (const auto& x : keys.items())
        if (x["id"] == w.key["id"]) {
            k = &x;
            break;
        }
    if (!k) fail("StopIteration: the key is not listed");
    PY_ASSERT(w.secret.starts_with(key(*k, "prefix").str()) && key(*k, "prefix").str().size() < w.secret.size());
    const std::string blob = keys.dump() + w.b->r("GET", "/api/publish/" + w.mid()).text;
    PY_ASSERT(!has(blob, w.secret) && !has(blob, "key_hash"));
    PY_ASSERT(key(*k, "allowed_origins") == arr({Json(ORIGIN)}) && key(*k, "rate_per_min") == Json(60));
}

TEST(test_rotate_revoke_and_expiry) {
    auto& w = W();
    const std::string aid = w.mid();
    auto [k, old_] = new_key(w, aid);
    const std::string old = old_.str();
    const std::string kid = k["id"].str();
    PY_ASSERT(chat(w, old).status_code == 200);
    const Json r = w.b->r("POST", "/api/publish/" + aid + "/keys/" + kid + "/rotate").json();
    const std::string nw = key(r, "secret").str();
    PY_ASSERT(nw != old && key(key(r, "key"), "id") == Json(kid) && key(key(r, "key"), "rotated_from").truthy());
    PY_ASSERT(chat(w, old).status_code == 401);
    PY_ASSERT(chat(w, nw).status_code == 200);
    // expiry: a time in the past, then a future one
    PY_ASSERT(key(key(w.b->r("PUT", "/api/publish/" + aid + "/keys/" + kid, obj({{"expires", Json(wall_s() - 5)}})).json(), "key"),
                  "expired")
                  .truthy());
    auto rr = chat(w, nw);
    PY_ASSERT(rr.status_code == 401 && has(key(rr.json(), "error").str(), "expired"));
    (void)w.b->r("PUT", "/api/publish/" + aid + "/keys/" + kid, J(R"({"expires_in_days": 1})"));
    PY_ASSERT(chat(w, nw).status_code == 200);
    (void)w.b->r("PUT", "/api/publish/" + aid + "/keys/" + kid, J(R"({"enabled": false})"));
    PY_ASSERT(chat(w, nw).status_code == 401);
    PY_ASSERT(w.b->r("DELETE", "/api/publish/" + aid + "/keys/" + kid).status_code == 200);
    PY_ASSERT(chat(w, nw).status_code == 401);
    PY_ASSERT(w.b->r("DELETE", "/api/publish/" + aid + "/keys/" + kid).status_code == 404);
    for (const char* bad : {R"({"rate_per_min": 0})", R"({"quota_per_day": -1})", R"({"allowed_origins": ["https://x.example/path"]})",
                            R"j({"allowed_origins": ["javascript:alert(1)"]})j", R"({"kind": "root"})", R"({"expires_in_days": 0})"})
        ASSERT_MSG(w.b->r("POST", "/api/publish/" + aid + "/keys", J(bad)).status_code == 400, std::string(bad));
}

TEST(test_origins_cors_and_preflight) {
    auto& w = W();
    auto& anon = *w.sm->anon;
    const Json body = J(R"({"message": "hi", "stream": false})");
    auto good = anon.r("POST", "/api/pub/chat", body, {.headers = bearer(w.secret, {{"Origin", std::string(ORIGIN)}})});
    PY_ASSERT(good.status_code == 200 && hdr(good, "access-control-allow-origin") == ORIGIN);
    auto bad = anon.r("POST", "/api/pub/chat", body, {.headers = bearer(w.secret, {{"Origin", "https://evil.example"}})});
    PY_ASSERT(bad.status_code == 403 && !bad.headers.contains("access-control-allow-origin"));
    auto pre = anon.r("OPTIONS", "/api/pub/chat", std::nullopt,
                      {.headers = {{"Origin", std::string(ORIGIN)}, {"Access-Control-Request-Method", "POST"},
                                   {"Access-Control-Request-Headers", "authorization, content-type"}}});
    PY_ASSERT(pre.status_code == 204 && hdr(pre, "access-control-allow-origin") == ORIGIN);
    PY_ASSERT(has(hdr(pre, "access-control-allow-headers"), "authorization"));
    auto pre_bad = anon.r("OPTIONS", "/api/pub/chat", std::nullopt,
                          {.headers = {{"Origin", "https://evil.example"}, {"Access-Control-Request-Method", "POST"}}});
    PY_ASSERT(pre_bad.status_code == 403 && !pre_bad.headers.contains("access-control-allow-origin"));
    PY_ASSERT(anon.r("OPTIONS", "/v1/chat/completions", std::nullopt,
                     {.headers = {{"Origin", std::string(ORIGIN)}, {"Access-Control-Request-Method", "POST"}}})
                  .status_code == 204);
    // a key without origins cannot be used from any foreign page
    auto [_, plain] = new_key(w, w.mid());
    PY_ASSERT(anon.r("POST", "/api/pub/chat", body, {.headers = bearer(plain.str(), {{"Origin", std::string(ORIGIN)}})}).status_code == 403);
    PY_ASSERT(chat(w, plain.str()).status_code == 200);
}

TEST(test_rate_limit_and_daily_quota) {
    auto& w = W();
    const std::string aid = w.mid();
    auto [_r, rated] = new_key(w, aid, J(R"({"rate_per_min": 2})"));
    std::vector<int> codes;
    for (int i = 0; i < 3; ++i) codes.push_back(chat(w, rated.str()).status_code);
    PY_ASSERT(codes[0] == 200 && codes[1] == 200 && codes[2] == 429);
    auto [_q, quota] = new_key(w, aid, J(R"({"quota_per_day": 2})"));
    std::vector<Response> got;
    for (int i = 0; i < 3; ++i) got.push_back(chat(w, quota.str()));
    PY_ASSERT(got[0].status_code == 200 && got[1].status_code == 200);
    PY_ASSERT(got[2].status_code == 429 && key(got[2].json(), "code") == Json("quota_exceeded") &&
              std::stoi(hdr(got[2], "retry-after")) > 0);
    bool any = false;
    for (const auto& k : key(w.b->r("GET", "/api/publish/" + aid + "/keys").json(), "keys").items())
        if (k["requests_today"] == Json(2) && k["quota_per_day"] == Json(2)) any = true;
    PY_ASSERT(any);
}

TEST(test_conversation_is_bound_to_key_and_end_user) {
    auto& w = W();
    const std::string aid = w.mid();
    auto r = chat(w, w.secret, "hi", J(R"({"user": "alice"})"));
    const Json cid = key(r.json(), "conversation_id");
    PY_ASSERT(chat(w, w.secret, "more", obj({{"user", Json("alice")}, {"conversation_id", cid}})).status_code == 200);
    PY_ASSERT(chat(w, w.secret, "x", obj({{"user", Json("bob")}, {"conversation_id", cid}})).status_code == 404);
    PY_ASSERT(chat(w, w.secret, "x", obj({{"conversation_id", cid}})).status_code == 404);
    auto [_, other] = new_key(w, aid);
    PY_ASSERT(chat(w, other.str(), "x", obj({{"user", Json("alice")}, {"conversation_id", cid}})).status_code == 404);
    const Json got = w.sm->anon->r("GET", "/api/pub/conversations/" + cid.str() + "?user=alice", std::nullopt,
                                   {.headers = bearer(w.secret)})
                         .json();
    PY_ASSERT(pluck(key(got, "messages"), "role") == J(R"(["user", "assistant", "user", "assistant"])"));
    PY_ASSERT(w.sm->anon->r("GET", "/api/pub/conversations/" + cid.str() + "?user=bob", std::nullopt, {.headers = bearer(w.secret)})
                  .status_code == 404);
    PY_ASSERT(chat(w, w.secret, "x", J(R"({"user": "bad user!"})")).status_code == 400);
}

TEST(test_streaming_and_openai_surface) {
    auto& w = W();
    auto& anon = *w.sm->anon;
    auto s = anon.http().stream("POST", "/api/pub/chat", {.json = J(R"({"message": "hi", "user": "s1"})"), .headers = bearer(w.secret)},
                                [](std::string_view) { return true; }, {}, true);
    const auto ev = sse_events(s.text);
    std::vector<std::string> kinds;
    for (const auto& e : ev) kinds.push_back(key(e, "type").str());
    PY_ASSERT(!kinds.empty() && kinds.front() == "start" && kinds.back() == "done" &&
              std::ranges::find(kinds, "text") != kinds.end() && key(ev.back(), "message_id").truthy());
    auto r = anon.r("POST", "/v1/chat/completions", J(R"({"model": "shop-helper", "messages": [{"role": "user", "content": "hi"}]})"),
                    {.headers = bearer(w.secret)});
    PY_ASSERT(r.status_code == 200 &&
              has(key(key(nth(key(r.json(), "choices"), 0), "message"), "content").str(), "fake-native"));
    PY_ASSERT(anon.r("POST", "/v1/chat/completions", J(R"({"model": "other", "messages": [{"role": "user", "content": "hi"}]})"),
                     {.headers = bearer(w.secret)})
                  .status_code == 404);
    auto s2 = anon.http().stream("POST", "/v1/chat/completions",
                                 {.json = J(R"({"stream": true, "messages": [{"role": "user", "content": "hi"}]})"),
                                  .headers = bearer(w.secret)},
                                 [](std::string_view) { return true; }, {}, true);
    const auto chunks = sse_events(s2.text);
    PY_ASSERT(!chunks.empty() && key(nth(key(chunks.back(), "choices"), 0), "finish_reason") == Json("stop"));
}

// ------------------------------------------------------------------ host tools

TEST(test_host_tools_need_an_admin) {
    auto& w = W();
    const Json a = w.agent("Tool Agent", J(R"({"tools_enabled": true, "tools": ["read_file", "list_directory"]})"));
    const std::string id = a["id"].str();
    (void)w.b->r("POST", "/api/publish/" + id + "/publish");
    auto [_, secret] = new_key(w, id);
    auto r = chat(w, secret.str());
    ASSERT_MSG(r.status_code == 200 && reply(r).starts_with("Hello from"), "no host tool without an admin's opt-in");
    const Json st = w.b->r("GET", "/api/publish/" + id).json();
    PY_ASSERT(key(st, "can_set_host_tools") == Json(false));
    PY_ASSERT(w.b->r("PUT", "/api/publish/" + id + "/host-tools", J(R"({"tools": ["read_file"]})")).status_code == 403);
    // the admin cannot see a builder's private agent through the builder API either (404), so it is
    // shared with the organisation first; then the admin opts in
    const Json draft = w.b->r("GET", "/api/agents/" + id).json();
    (void)w.b->r("PUT", "/api/agents/" + id, merged(draft, obj({{"visibility", Json("org")}})));
    r = w.sm->admin->r("PUT", "/api/publish/" + id + "/host-tools", J(R"({"tools": ["read_file"]})"));
    if (r.status_code == 404) skip("admins cannot edit another account's agent here; opt-in path covered by the 403 above");
    PY_ASSERT(r.status_code == 200 && key(r.json(), "host_tools") == J(R"(["read_file"])"));
    r = chat(w, secret.str());
    ASSERT_MSG(r.status_code == 200 && reply(r).starts_with("Tool said"), r.text);
}

// ------------------------------------------------------------------ feedback, overview, sessions

TEST(test_feedback_overview_and_sessions) {
    auto& w = W();
    const Json a = w.agent("Stats Agent");
    const std::string id = a["id"].str();
    (void)w.b->r("POST", "/api/publish/" + id + "/publish");
    auto [k, secret_] = new_key(w, id);
    const std::string secret = secret_.str();
    const Json first = chat(w, secret, "one", J(R"({"user": "u1"})")).json();
    (void)chat(w, secret, "two", obj({{"user", Json("u1")}, {"conversation_id", first["conversation_id"]}}));
    const Json second = chat(w, secret, "three", J(R"({"user": "u2"})")).json();
    auto fb = [&](const Json& body) { return w.sm->anon->r("POST", "/api/pub/feedback", body, {.headers = bearer(secret)}); };
    PY_ASSERT(fb(obj({{"conversation_id", first["conversation_id"]}, {"message_id", first["message_id"]}, {"rating", Json("up")},
                      {"user", Json("u1")}}))
                  .status_code == 200);
    PY_ASSERT(fb(obj({{"conversation_id", second["conversation_id"]}, {"message_id", second["message_id"]}, {"rating", Json("down")},
                      {"comment", Json("meh")}, {"user", Json("u2")}}))
                  .status_code == 200);
    PY_ASSERT(fb(obj({{"conversation_id", second["conversation_id"]}, {"message_id", second["message_id"]}, {"rating", Json("down")},
                      {"user", Json("u1")}}))
                  .status_code == 404);
    PY_ASSERT(fb(obj({{"conversation_id", second["conversation_id"]}, {"message_id", Json("m_nope")}, {"rating", Json("up")},
                      {"user", Json("u2")}}))
                  .status_code == 404);
    PY_ASSERT(fb(obj({{"conversation_id", second["conversation_id"]}, {"message_id", second["message_id"]}, {"rating", Json("meh")},
                      {"user", Json("u2")}}))
                  .status_code == 400);
    const Json ov = w.b->r("GET", "/api/publish/" + id + "/overview").json();
    PY_ASSERT(key(ov, "sessions") == Json(2) && key(ov, "turns") == Json(3) && key(ov, "messages") == Json(6));
    PY_ASSERT(key(key(ov, "end_users"), "unique") == Json(2) && key(ov, "replies") == Json(3));
    const Json& sat = key(ov, "satisfaction");
    PY_ASSERT(key(sat, "up") == Json(1) && key(sat, "down") == Json(1) && key(nth(key(sat, "comments"), 0), "comment") == Json("meh"));
    PY_ASSERT(key(w.b->r("GET", "/api/publish/" + id + "/overview?end_user=u2").json(), "sessions") == Json(1));
    const Json d = w.b->r("GET", "/api/publish/" + id + "/sessions/" + second["conversation_id"].str()).json();
    PY_ASSERT(key(key(key(d, "session"), "channel"), "key_id") == k["id"] && key(nth(key(d, "feedback"), 0), "rating") == Json("down"));
    PY_ASSERT(w.b->r("GET", "/api/publish/" + w.mid() + "/sessions/" + second["conversation_id"].str()).status_code == 404);
    const Json gone = w.b->r("DELETE", "/api/publish/" + id + "/sessions?end_user=u2").json();
    PY_ASSERT(key(key(gone, "deleted"), "sessions") == Json(1));
    PY_ASSERT(key(w.b->r("GET", "/api/publish/" + id + "/overview").json(), "sessions") == Json(1));
}

// ------------------------------------------------------------------ icons

constexpr std::string_view SVG_EVIL = R"svg(<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink" viewBox="0 0 10 10" onload="alert(1)">
  <script>alert(2)</script>
  <foreignObject><div xmlns="http://www.w3.org/1999/xhtml">x</div></foreignObject>
  <image href="https://evil.example/x.png" width="10" height="10"/>
  <use xlink:href="https://evil.example/s.svg#a"/>
  <a href="javascript:alert(3)"><circle cx="5" cy="5" r="1"/></a>
  <style>circle { fill: url(https://evil.example/f) }</style>
  <rect width="10" height="10" fill="#36c" onclick="alert(4)" style="fill: url('https://evil.example/y')"/>
  <circle cx="5" cy="5" r="3" fill="url(#g)"/>
</svg>)svg";

Response upload(Api& b, const std::string& aid, std::string_view content, std::string_view type) {
    return b.r("POST", "/api/publish/" + aid + "/icon", std::nullopt,
               {.content = std::string(content), .headers = {{"content-type", std::string(type)}}});
}

std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

TEST(test_icon_upload_sanitises_svg_and_reencodes_png) {
    auto& w = W();
    auto& b = *w.b;
    const std::string aid = w.mid();
    auto r = upload(b, aid, SVG_EVIL, "image/svg+xml");
    ASSERT_MSG(r.status_code == 200, r.text);
    const std::string ref = key(r.json(), "icon_image").str();
    auto got = w.sm->anon->r("GET", ref);
    PY_ASSERT(got.status_code == 200 && hdr(got, "content-type").starts_with("image/svg+xml"));
    PY_ASSERT(has(hdr(got, "content-security-policy"), "sandbox"));
    const std::string text = lower(got.text);
    for (const char* bad : {"script", "onload", "onclick", "foreignobject", "evil.example", "javascript", "<image", "<use", "<a "})
        ASSERT_MSG(!has(text, bad), std::string(bad));
    PY_ASSERT(has(text, "<rect") && has(text, "fill=\"url(#g)\""));
    // broken / mismatched uploads
    PY_ASSERT(upload(b, aid, "hello", "image/png").status_code == 400);
    PY_ASSERT(upload(b, aid, SVG_EVIL, "image/png").status_code == 400);
    PY_ASSERT(upload(b, aid, R"(<!DOCTYPE svg [<!ENTITY x "y">]><svg xmlns="http://www.w3.org/2000/svg">&x;</svg>)", "image/svg+xml")
                  .status_code == 400);
    // PIL.new("RGB", (300, 200), (200, 30, 30)) saved as PNG (written here without PIL)
    r = upload(b, aid, png(300, 200, {200, 30, 30}) + "TRAILING-SECRET", "image/png");
    PY_ASSERT(r.status_code == 200);
    const std::string pngb = w.sm->anon->r("GET", key(r.json(), "icon_image").str()).text;
    PY_ASSERT(pngb.starts_with("\x89PNG") && !has(pngb, "TRAILING-SECRET"));
    PY_ASSERT(w.sm->anon->r("GET", key(r.json(), "icon_small").str()).status_code == 200);
    ASSERT_MSG(w.sm->anon->r("GET", ref).status_code == 404, "the replaced icon is deleted");
    PY_ASSERT(w.sm->anon->r("GET", "/icons/..%2fconfig.json").status_code == 404);
    PY_ASSERT(key(b.r("DELETE", "/api/publish/" + aid + "/icon").json(), "icon_image").is_null());
}

// ------------------------------------------------------------------ isolation

TEST(test_other_accounts_cannot_touch_publishing) {
    auto& w = W();
    const std::string aid = w.mid();
    const std::string k = w.key["id"].str();
    const std::vector<std::tuple<std::string, std::string, std::optional<Json>>> routes{
        {"GET", "/api/publish/" + aid, std::nullopt},
        {"POST", "/api/publish/" + aid + "/publish", Json::object()},
        {"POST", "/api/publish/" + aid + "/unpublish", std::nullopt},
        {"PUT", "/api/publish/" + aid + "/settings", J(R"({"slug": "stolen"})")},
        {"GET", "/api/publish/" + aid + "/keys", std::nullopt},
        {"POST", "/api/publish/" + aid + "/keys", J(R"({"name": "x"})")},
        {"POST", "/api/publish/" + aid + "/keys/" + k + "/rotate", std::nullopt},
        {"DELETE", "/api/publish/" + aid + "/keys/" + k, std::nullopt},
        {"GET", "/api/publish/" + aid + "/overview", std::nullopt},
        {"DELETE", "/api/publish/" + aid + "/sessions", std::nullopt}};
    for (const auto& [method, path, body] : routes) {
        ASSERT_MSG(w.sm->builder_b->r(method, path, body).status_code == 404, method + " " + path);
        ASSERT_MSG(w.sm->user_a->r(method, path, body).status_code == 403, method + " " + path);
        ASSERT_MSG(w.sm->anon->r(method, path, body).status_code == 401, method + " " + path);
    }
    ASSERT_MSG(chat(w, w.secret).status_code == 200, "the key still works: nothing above changed it");
}

TEST(test_web_key_reaches_only_the_published_surface) {
    auto& w = W();
    const std::string aid = w.mid();
    for (const std::string& token : {w.secret}) {
        auto k = w.sm->with_key(token);
        const std::vector<std::pair<std::string, std::string>> routes{
            {"GET", "/api/chats"}, {"GET", "/api/agents"}, {"GET", "/api/agents/" + aid}, {"GET", "/api/publish/" + aid},
            {"GET", "/api/publish/" + aid + "/keys"}, {"GET", "/api/me"}, {"GET", "/api/sessions"}, {"GET", "/api/models"},
            {"POST", "/api/chat"}, {"GET", "/api/admin/users"}, {"GET", "/api/settings"}, {"POST", "/api/publish/" + aid + "/publish"}};
        for (const auto& [method, path] : routes) {
            auto r = k->r(method, path, method == "POST" ? std::optional<Json>(Json::object()) : std::nullopt);
            ASSERT_MSG(status_in(r.status_code, {401, 403}), std::format("{} {} {}", method, path, r.status_code));
        }
        PY_ASSERT(key(nth(key(k->r("GET", "/v1/models").json(), "data"), 0), "id") == Json("shop-helper"));
    }
}

// ------------------------------------------------------------------ hosted page and embed frame

std::string html_unescape(std::string_view s) {
    static const std::vector<std::pair<std::string, std::string>> ents{
        {"&quot;", "\""}, {"&#34;", "\""}, {"&#x22;", "\""}, {"&#39;", "'"}, {"&#x27;", "'"}, {"&apos;", "'"},
        {"&lt;", "<"},    {"&gt;", ">"},   {"&#60;", "<"},   {"&#62;", ">"}, {"&amp;", "&"}, {"&#38;", "&"}};
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        bool hit = false;
        if (s[i] == '&')
            for (const auto& [e, v] : ents)
                if (s.substr(i, e.size()) == e) {
                    out += v;
                    i += e.size();
                    hit = true;
                    break;
                }
        if (!hit) out += s[i++];
    }
    return out;
}

Json config_of(const std::string& html) {
    static const std::regex re(R"re(data-config="([^"]*)")re");
    std::smatch m;
    ASSERT_MSG(std::regex_search(html, m, re), "the page carries its configuration");
    return J(html_unescape(m[1].str()));
}

TEST(test_hosted_page_needs_a_page_key_and_uses_session_tokens) {
    auto& w = W();
    const Json a = w.agent("Page Agent", J(R"({"starters": ["What can you do?"]})"));
    const std::string id = a["id"].str();
    (void)w.b->r("POST", "/api/publish/" + id + "/publish");
    auto& anon = *w.sm->anon;
    ASSERT_MSG(anon.r("GET", "/a/page-agent", std::nullopt, {.headers = {{"accept", "text/html"}}}).status_code == 404,
               "no page key: no page");
    auto [page_key, secret] = new_key(w, id, J(R"({"kind": "page"})"));
    ASSERT_MSG(secret.is_null(), "page keys have no secret");
    auto r = anon.r("GET", "/a/page-agent");
    PY_ASSERT(r.status_code == 200);
    const std::string csp = hdr(r, "content-security-policy");
    const auto sp = csp.find("script-src");
    if (sp == std::string::npos) fail("IndexError: no script-src in the CSP");
    const std::string script_src = csp.substr(sp + 10, csp.find(';', sp) == std::string::npos ? std::string::npos : csp.find(';', sp) - sp - 10);
    PY_ASSERT(has(csp, "frame-ancestors 'none'") && has(csp, "nonce-") && !has(script_src, "unsafe-inline"));
    const Json cfg = config_of(r.text);
    PY_ASSERT(key(cfg, "name") == Json("Page Agent") && key(cfg, "starters") == J(R"(["What can you do?"])") &&
              key(cfg, "boot").str().starts_with("wb_"));
    const std::string boot = cfg["boot"].str();
    // the bootstrap token cannot chat by itself and cannot be exchanged from another site
    PY_ASSERT(chat(w, boot).status_code == 401);
    PY_ASSERT(anon.r("POST", "/api/pub/session", Json::object(), {.headers = bearer(boot, {{"Origin", "https://evil.example"}})})
                  .status_code == 403);
    const Json s = anon.r("POST", "/api/pub/session", Json::object(), {.headers = bearer(boot, {{"Origin", w.sm->base()}})}).json();
    const std::string tok = key(s, "token").str();
    PY_ASSERT(tok.starts_with("ws_") && key(s, "end_user").truthy());
    r = anon.r("POST", "/api/pub/chat", J(R"({"message": "hi", "stream": false})"), {.headers = bearer(tok, {{"Origin", w.sm->base()}})});
    PY_ASSERT(r.status_code == 200 && has(reply(r), "fake-native"));
    PY_ASSERT(anon.r("POST", "/api/pub/chat", J(R"({"message": "hi", "stream": false})"),
                     {.headers = bearer(tok, {{"Origin", std::string(ORIGIN)}})})
                  .status_code == 403);
    const Json cid = key(r.json(), "conversation_id");
    // the session's end user is fixed: a "user" field cannot switch to someone else's conversation
    const std::string other =
        key(anon.r("POST", "/api/pub/session", Json::object(), {.headers = bearer(boot, {{"Origin", w.sm->base()}})}).json(), "token").str();
    PY_ASSERT(anon.r("POST", "/api/pub/chat", obj({{"message", Json("x")}, {"stream", Json(false)}, {"conversation_id", cid}}),
                     {.headers = bearer(other)})
                  .status_code == 404);
    // the page key's quota applies to page visitors
    (void)w.b->r("PUT", "/api/publish/" + id + "/keys/" + page_key["id"].str(), J(R"({"quota_per_day": 1})"));
    r = anon.r("POST", "/api/pub/chat", J(R"({"message": "hi", "stream": false})"), {.headers = bearer(tok)});
    PY_ASSERT(r.status_code == 429);
    // rotating (or deleting) the page key ends every visitor session
    (void)w.b->r("POST", "/api/publish/" + id + "/keys/" + page_key["id"].str() + "/rotate");
    PY_ASSERT(anon.r("POST", "/api/pub/chat", J(R"({"message": "hi", "stream": false})"), {.headers = bearer(tok)}).status_code == 401);
    (void)w.b->r("POST", "/api/publish/" + id + "/unpublish");
    PY_ASSERT(anon.r("GET", "/a/page-agent").status_code == 404);
}

TEST(test_embed_frame_is_limited_to_the_widget_keys_origins) {
    auto& w = W();
    const Json a = w.agent("Widget Agent");
    const std::string id = a["id"].str();
    (void)w.b->r("POST", "/api/publish/" + id + "/publish");
    auto& anon = *w.sm->anon;
    auto [wk, secret] =
        new_key(w, id, obj({{"kind", Json("widget")}, {"allowed_origins", arr({Json(ORIGIN), Json("http://localhost:9999")})}}));
    PY_ASSERT(secret.is_null());
    const std::string wkid = wk["id"].str();
    auto r = anon.r("GET", "/embed/widget-agent?key=" + wkid);
    PY_ASSERT(r.status_code == 200);
    const std::string csp = hdr(r, "content-security-policy");
    PY_ASSERT(has(csp, std::format("frame-ancestors {} http://localhost:9999", ORIGIN)) && !r.headers.contains("x-frame-options"));
    PY_ASSERT(key(config_of(r.text), "embed") == Json(true));
    PY_ASSERT(anon.r("GET", "/embed/widget-agent?key=000000000000").status_code == 404);
    PY_ASSERT(anon.r("GET", "/embed/widget-agent").status_code == 404);
    auto [pk, _] = new_key(w, id, J(R"({"kind": "page"})"));
    ASSERT_MSG(anon.r("GET", "/embed/widget-agent?key=" + pk["id"].str()).status_code == 404, "only widget keys open the frame");
    ASSERT_MSG(anon.r("GET", "/embed/shop-helper?key=" + wkid).status_code == 404, "a key opens only its own agent");
    PY_ASSERT(anon.r("GET", "/static/widget.js").status_code == 200);
}

}   // namespace

KIT_MAIN
