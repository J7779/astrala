// Port of tests/integration/test_apicompat.py: Anthropic / Ollama / Responses compatible APIs, per-key limits and the
// request log. The Python test drives the first two surfaces through the official `anthropic` and `ollama` Python
// clients; here the same calls are made as the HTTP requests those clients send (headers, bodies, streaming events),
// and the same fields of the parsed answers are checked. The database is read and changed with the macOS sqlite3
// command, as the Python test does with the sqlite3 module.
#include <unistd.h>

#include "i1_util.hpp"

using namespace astrala::kit;
using namespace i1;

namespace {

const Json TOOL = J(R"({"name": "list_dir", "description": "List a directory.",
  "input_schema": {"type": "object", "properties": {"path": {"type": "string"}}, "required": ["path"]}})");

struct World {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    ~World() {
        if (sm) sm->stop();
        fakes.shutdown();
    }
};
ServerMode& W() {
    return *fixture<World>("W", [] {
               auto w = std::make_shared<World>();
               w->fakes = start_fakes();
               w->sm = std::make_unique<ServerMode>("apicompat-srv", w->fakes.ports);
               w->sm->start();
               return w;
           }).sm;
}

std::pair<std::string, std::string> new_key(Api& api, Json body) {
    if (!body.contains("name")) body.set("name", "t");
    const auto r = api.r("POST", "/api/apikeys", body);
    ASSERT_MSG(r.status_code == 201, r.text);
    return {r.json()["key"].str(), r.json()["id"].str()};
}

Response msgs_call(const std::string& base, const std::string& key, std::optional<Json> body = std::nullopt,
                   std::string_view header = "x-api-key") {
    std::vector<Header> h;
    if (header == "x-api-key") h.push_back({"x-api-key", key});
    else h.push_back({"Authorization", "Bearer " + key});
    h.push_back({"anthropic-version", "2023-06-01"});
    h.push_back({"anthropic-beta", "whatever-2099"});
    if (!body) body = J(R"({"model": "claude-sonnet-4-5", "max_tokens": 64, "messages": [{"role": "user", "content": "hi"}]})");
    return http_post(base + "/v1/messages", {.json = *body, .headers = h, .timeout = 60});
}

// What anthropic.Anthropic(base_url, api_key, max_retries=0) sends.
std::vector<Header> anthropic_headers(const std::string& key) {
    return {{"x-api-key", key}, {"anthropic-version", "2023-06-01"}};
}
Json sdk_create(const std::string& base, const std::string& key, const Json& body) {
    const auto r = http_post(base + "/v1/messages", {.json = body, .headers = anthropic_headers(key), .timeout = 600});
    r.raise_for_status();
    return r.json();
}
// client.messages.stream(...): the SSE events and the final message the SDK accumulates from them.
struct Streamed {
    std::vector<std::string> kinds;
    std::string text;   // s.text_stream joined
    Json final_;        // get_final_message()
};
Streamed sdk_stream(const std::string& base, const std::string& key, Json body) {
    body.set("stream", true);
    std::string raw;
    const auto head = Http().stream("POST", base + "/v1/messages", {.json = body, .headers = anthropic_headers(key), .timeout = 600},
                                    [&](std::string_view c) {
                                        raw.append(c);
                                        return true;
                                    });
    head.raise_for_status();
    Streamed s;
    Json msg;
    std::vector<std::string> partial;
    for (const auto& f : sse_frames(raw)) {
        if (f.data.empty()) continue;
        const Json e = J(f.data);
        const std::string t = e["type"].str();
        s.kinds.push_back(t);
        if (t == "message_start") {
            msg = e["message"];
        } else if (t == "content_block_start") {
            auto* content = msg.find_mutable("content");
            if (!content) {
                msg.set("content", Json::array());
                content = msg.find_mutable("content");
            }
            content->push_back(e["content_block"]);
            partial.emplace_back();
        } else if (t == "content_block_delta") {
            const auto i = static_cast<std::size_t>(e["index"].int_or(0));
            auto* items = msg.find_mutable("content")->mutable_items();
            if (!items || i >= items->size()) throw std::runtime_error("delta for an unknown block");
            Json& block = (*items)[i];
            const Json& d = e["delta"];
            if (d["type"] == Json("text_delta")) {
                block.set("text", Json(block["text"].str() + d["text"].str()));
                s.text += d["text"].str();
            } else if (d["type"] == Json("thinking_delta")) {
                block.set("thinking", Json(block["thinking"].str() + d["thinking"].str()));
            } else if (d["type"] == Json("input_json_delta")) {
                partial[i] += d["partial_json"].str();
            }
        } else if (t == "content_block_stop") {
            const auto i = static_cast<std::size_t>(e["index"].int_or(0));
            auto* items = msg.find_mutable("content")->mutable_items();
            if (items && i < items->size() && (*items)[i]["type"] == Json("tool_use") && !partial[i].empty())
                (*items)[i].set("input", J(partial[i]));
        } else if (t == "message_delta") {
            for (const auto& [k, v] : e["delta"].members()) msg.set(k, v);
        }
    }
    s.final_ = msg;
    return s;
}
const Json& block_of(const Json& m, std::string_view type) {
    for (const auto& b : m["content"].items())
        if (b["type"] == Json(type)) return b;
    throw std::runtime_error("StopIteration: no " + std::string(type) + " block in " + m.dump());
}

// The sqlite3 command on the server's database.
std::string sql(ServerMode& s, const std::string& statement) {
    if (::access("/usr/bin/sqlite3", X_OK) != 0)   // the Linux build image has no sqlite3 command
        skip("needs the sqlite3 command (/usr/bin/sqlite3), which this system does not have");
    const auto r = run_command({"/usr/bin/sqlite3", "-cmd", ".timeout 10000", (s.data / "astrala.db").string(), statement}, harness_env({}));
    ASSERT_MSG(r.returncode == 0, r.output);
    return r.output;
}
std::string q(std::string_view s) {
    std::string out = "'";
    for (char c : s) out += c == '\'' ? std::string("''") : std::string(1, c);
    return out + "'";
}

}   // namespace

// ------------------------------------------------------------------ Anthropic
TEST(test_anthropic_sdk_plain_stream_tools_thinking) {
    auto& w = W();
    const auto [key, kid] = new_key(*w.user_a, obj({{"name", "sdk"}}));
    const std::string base = w.base();
    Json m = sdk_create(base, key, J(R"({"model": "claude-opus-4-1", "max_tokens": 100, "messages": [{"role": "user", "content": "hello"}]})"));
    REQUIRE(m["type"] == Json("message") && m["stop_reason"] == Json("end_turn") && nth(m["content"], 0)["type"] == Json("text") &&
            nth(m["content"], 0)["text"].truthy());
    REQUIRE(m["model"] == Json(FAKE) && m["usage"]["output_tokens"].int_or(-1) >= 0);
    for (const auto& b : m["content"].items()) REQUIRE(b["type"] != Json("thinking"));   // thinking not requested -> no thinking blocks
    auto s = sdk_stream(base, key, obj({{"model", Json(FAKE)}, {"max_tokens", 100}, {"system", J(R"([{"type": "text", "text": "Be brief."}])")},
                                        {"messages", user("hello")}}));
    REQUIRE(!s.text.empty() && last(s.final_["content"])["text"] == Json(s.text) && s.final_["stop_reason"] == Json("end_turn"));
    // tool round trip
    m = sdk_create(base, key, obj({{"model", Json(FAKE)}, {"max_tokens", 100}, {"tools", arr({TOOL})}, {"messages", user("list it")}}));
    REQUIRE(m["stop_reason"] == Json("tool_use"));
    const Json tu = block_of(m, "tool_use");
    REQUIRE(tu["name"] == Json("list_dir") && tu["input"] == J(R"({"path": "."})"));
    const Json m2 = sdk_create(base, key, obj({{"model", Json(FAKE)}, {"max_tokens", 100}, {"tools", arr({TOOL})}, {"messages", arr({
        msg("user", "list it"), msg("assistant", m["content"]),
        msg("user", arr({obj({{"type", "tool_result"}, {"tool_use_id", tu["id"]}, {"content", "a.txt b.txt"}})}))})}}));
    REQUIRE(m2["stop_reason"] == Json("end_turn") && has(last(m2["content"])["text"], "Tool said"));
    // streaming tool use accumulates the input
    s = sdk_stream(base, key, obj({{"model", Json(FAKE)}, {"max_tokens", 100}, {"tools", arr({TOOL})}, {"messages", user("x")}}));
    REQUIRE(s.final_["stop_reason"] == Json("tool_use") && block_of(s.final_, "tool_use")["input"] == J(R"({"path": "."})"));
    // thinking
    m = sdk_create(base, key, obj({{"model", Json(FAKE)}, {"max_tokens", 2048}, {"thinking", J(R"({"type": "enabled", "budget_tokens": 1024})")},
                                   {"messages", user("think")}}));
    std::vector<Json> th;
    for (const auto& b : m["content"].items())
        if (b["type"] == Json("thinking")) th.push_back(b);
    REQUIRE(!th.empty() && has(th[0]["thinking"], "reasoning"));
    s = sdk_stream(base, key, obj({{"model", Json(FAKE)}, {"max_tokens", 2048}, {"thinking", J(R"({"type": "enabled", "budget_tokens": 1024})")},
                                   {"messages", user("think")}}));
    REQUIRE(!s.kinds.empty() && s.kinds.front() == "message_start" && s.kinds.back() == "message_stop" &&
            nth(s.final_["content"], 0)["type"] == Json("thinking"));
    const auto n = http_post(base + "/v1/messages/count_tokens", {.json = obj({{"model", Json(FAKE)}, {"messages", user("hello there, count me")}}),
                                                                   .headers = anthropic_headers(key)});
    n.raise_for_status();
    REQUIRE(n.json()["input_tokens"].int_or(0) > 0);
}

TEST(test_anthropic_stop_sequence_and_errors) {
    auto& w = W();
    const auto [key, kid] = new_key(*w.user_a, obj({{"name", "stops"}}));
    const auto r = msgs_call(w.base(), key, obj({{"model", Json(FAKE)}, {"max_tokens", 50}, {"stop_sequences", arr({"Tool", "Fake", "answer", "reply"})},
                                                 {"messages", user("hi")}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json body = r.json();
    REQUIRE(body["stop_reason"] == Json("stop_sequence") || body["stop_reason"] == Json("end_turn"));
    if (body["stop_reason"] == Json("stop_sequence")) {
        bool none = true;
        for (const auto& b : body["content"].items()) none = none && !has(b["text"], body["stop_sequence"].str());
        REQUIRE(body["stop_sequence"].truthy() && none);
    }
    const auto bad = msgs_call(w.base(), key, obj({{"model", Json(FAKE)}, {"messages", Json::array()}}));
    REQUIRE(bad.status_code == 400 && bad.json()["type"] == Json("error") && bad.json()["error"]["type"] == Json("invalid_request_error"));
    const auto nokey = http_post(w.base() + "/v1/messages", {.json = obj({{"model", Json(FAKE)}, {"max_tokens", 5}, {"messages", Json::array()}}), .timeout = 30});
    REQUIRE(nokey.status_code == 401 && nokey.json()["error"]["type"] == Json("authentication_error"));
}

TEST(test_auth_header_variants_never_fall_back) {
    auto& w = W();
    auto& a = *w.user_a;
    const auto [key, kid] = new_key(a, obj({{"name", "hdr"}}));
    REQUIRE(msgs_call(w.base(), key).status_code == 200);
    REQUIRE(msgs_call(w.base(), key, std::nullopt, "bearer").status_code == 200);
    REQUIRE(msgs_call(w.base(), "ak_" + std::string(40, 'x')).status_code == 401);
    // a bad key next to a valid session cookie is still refused (never falls back to the cookie)
    for (const Header& h : {Header{"x-api-key", "ak_" + std::string(40, 'y')}, Header{"x-api-key", "not-a-key"},
                            Header{"Authorization", "Bearer ak_" + std::string(40, 'z')}}) {
        const auto r = a.http().get("/api/me", {.headers = {h}});
        ASSERT_MSG(r.status_code == 401, h.name + ": " + h.value + " -> " + std::to_string(r.status_code));
    }
    // x-api-key works on the other routes too, and a key cannot mint keys
    auto r = http_get(w.base() + "/v1/models", {.headers = {{"x-api-key", key}}, .timeout = 30});
    REQUIRE(r.status_code == 200 && r.json()["data"].truthy());
    r = http_post(w.base() + "/api/apikeys", {.json = obj({{"name", "x"}}), .headers = {{"x-api-key", key}}, .timeout = 30});
    REQUIRE(r.status_code == 403);
}

// ------------------------------------------------------------------ Ollama
TEST(test_ollama_surface) {
    auto& w = W();
    const auto [key, kid] = new_key(*w.user_a, obj({{"name", "ollama"}}));
    const std::string base = w.base() + "/ollama";
    const std::vector<Header> H{{"Authorization", "Bearer " + key}};
    REQUIRE(http_get(base + "/", {.timeout = 30}).status_code == 401);
    REQUIRE(http_get(base + "/", {.headers = H, .timeout = 30}).text == "Ollama is running");
    REQUIRE(http_get(base + "/api/version", {.headers = H, .timeout = 30}).json()["version"].truthy());
    // ollama.Client(host=base, headers=H): every call raises on an error status
    auto call = [&](std::string_view method, std::string_view path, std::optional<Json> body = std::nullopt) {
        RequestOptions o{.headers = H};
        if (body) o.json = *body;
        const auto r = http_request(method, base + std::string(path), o);
        r.raise_for_status();
        return r;
    };
    std::vector<std::string> model_names;
    for (const auto& m : call("GET", "/api/tags").json()["models"].items()) model_names.push_back(m["model"].str());
    REQUIRE(vin(model_names, FAKE) && vin(model_names, FAKE_TAGS));
    Json r = call("POST", "/api/chat", obj({{"model", Json(FAKE)}, {"messages", user("hi")}, {"stream", false}})).json();
    REQUIRE(r["message"]["content"].truthy() && r["done"].truthy() && r["done_reason"] == Json("stop"));
    const auto parts = ndjson_lines(call("POST", "/api/chat", obj({{"model", Json(FAKE)}, {"messages", user("hi")}, {"stream", true}, {"think", true},
        {"options", J(R"({"temperature": 0.2, "seed": 1, "num_ctx": 2048})")}})).text);
    std::string joined;
    bool any_thinking = false;
    for (const auto& p : parts) {
        joined += p["message"]["content"].str();
        any_thinking = any_thinking || p["message"]["thinking"].truthy();
    }
    REQUIRE(last(parts)["done"].truthy() && !joined.empty() && any_thinking);
    const Json tool = obj({{"type", "function"}, {"function", obj({{"name", "list_dir"}, {"description", "d"}, {"parameters", TOOL["input_schema"]}})}});
    r = call("POST", "/api/chat", obj({{"model", Json(FAKE)}, {"messages", user("go")}, {"tools", arr({tool})}, {"stream", false}})).json();
    REQUIRE(r["message"]["tool_calls"].truthy() && nth(r["message"]["tool_calls"], 0)["function"]["name"] == Json("list_dir"));
    const Json r2 = call("POST", "/api/chat", obj({{"model", Json(FAKE)}, {"tools", arr({tool})}, {"stream", false}, {"messages", arr({
        msg("user", "go"), r["message"], obj({{"role", "tool"}, {"content", "a.txt"}, {"tool_name", "list_dir"}})})}})).json();
    REQUIRE(has(r2["message"]["content"], "Tool said"));
    const Json g = call("POST", "/api/generate", obj({{"model", Json(FAKE)}, {"prompt", "hello"}, {"system", "be nice"}, {"stream", false}})).json();
    REQUIRE(g["response"].truthy() && g["done"].truthy());
    REQUIRE(call("POST", "/api/show", obj({{"model", Json(FAKE)}})).json()["capabilities"].truthy());
    (void)call("GET", "/api/ps");
    const Json emb = call("POST", "/api/embed", obj({{"model", "ollama::fake-embed"}, {"input", arr({"a", "bb"})}})).json();
    REQUIRE(emb["embeddings"].size() == 2);
    const auto old = http_post(base + "/api/embeddings", {.json = obj({{"model", "ollama::fake-embed"}, {"prompt", "x"}}), .headers = H, .timeout = 30});
    REQUIRE(old.status_code == 200 && old.json()["embedding"].truthy());
    const auto nd = http_post(base + "/api/chat", {.json = obj({{"model", Json(FAKE)}, {"messages", user("hi")}}), .headers = H, .timeout = 30});
    const auto lines = ndjson_lines(nd.text);
    REQUIRE(hdr(nd, "content-type").starts_with("application/x-ndjson") && last(lines)["done"] == Json(true));
    REQUIRE(http_post(base + "/api/show", {.json = obj({{"model", "nope"}}), .headers = H, .timeout = 30}).status_code == 404);
}

// ------------------------------------------------------------------ Responses
TEST(test_responses_api) {
    auto& w = W();
    const auto [key, kid] = new_key(*w.user_a, obj({{"name", "resp"}}));
    const std::vector<Header> H{{"Authorization", "Bearer " + key}};
    auto r = http_post(w.base() + "/v1/responses", {.json = obj({{"model", Json(FAKE)}, {"input", "hi"}, {"instructions", "brief"}}), .headers = H, .timeout = 60});
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json out = r.json();
    REQUIRE(out["object"] == Json("response") && nth(out["output"], 0)["type"] == Json("message") &&
            nth(nth(out["output"], 0)["content"], 0)["text"].truthy());
    const Json tool = obj({{"type", "function"}, {"name", "list_dir"}, {"parameters", TOOL["input_schema"]}});
    std::vector<Json> evs;
    (void)Http().stream_lines("POST", w.base() + "/v1/responses",
                              {.json = obj({{"model", Json(FAKE)}, {"input", user("go")}, {"tools", arr({tool})}, {"stream", true}}), .headers = H, .timeout = 60},
                              [&](std::string_view line) {
                                  if (line.starts_with("data: ")) evs.push_back(J(line.substr(6)));
                                  return true;
                              });
    std::vector<std::string> kinds = names(evs, "type");
    REQUIRE(!kinds.empty() && kinds.front() == "response.created" && kinds.back() == "response.completed");
    REQUIRE(vin(kinds, "response.function_call_arguments.done"));
    Json call;
    for (const auto& i : last(evs)["response"]["output"].items())
        if (i["type"] == Json("function_call") && call.is_null()) call = i;
    if (call.is_null()) throw std::runtime_error("StopIteration: no function_call");
    r = http_post(w.base() + "/v1/responses", {.json = obj({{"model", Json(FAKE)}, {"tools", arr({tool})}, {"input", arr({
        msg("user", "go"), call, obj({{"type", "function_call_output"}, {"call_id", call["call_id"]}, {"output", "a.txt"}})})}}),
        .headers = H, .timeout = 60});
    REQUIRE(has(nth(last(r.json()["output"])["content"], 0)["text"], "Tool said"));
}

// ------------------------------------------------------------------ limits
TEST(test_limits_rpm_tokens_expiry_revocation) {
    auto& w = W();
    auto& a = *w.user_a;
    const auto [key, kid] = new_key(a, obj({{"name", "rpm"}, {"rpm", 2}}));
    REQUIRE(msgs_call(w.base(), key).status_code == 200);
    REQUIRE(msgs_call(w.base(), key).status_code == 200);
    auto r = msgs_call(w.base(), key);
    REQUIRE(r.status_code == 429 && std::stoi(hdr(r, "retry-after")) >= 1 && r.json()["error"]["type"] == Json("rate_limit_error"));
    r = http_get(w.base() + "/v1/models", {.headers = {{"Authorization", "Bearer " + key}}, .timeout = 30});
    REQUIRE(r.status_code == 429 && !hdr(r, "retry-after").empty());
    const auto [key2, kid2] = new_key(a, obj({{"name", "tok"}, {"tokens_day", 1}}));
    REQUIRE(msgs_call(w.base(), key2).status_code == 200);
    r = msgs_call(w.base(), key2);
    REQUIRE(r.status_code == 429 && !hdr(r, "retry-after").empty());
    const auto [key3, kid3] = new_key(a, obj({{"name", "exp"}, {"expires_days", 1}}));
    REQUIRE(msgs_call(w.base(), key3).status_code == 200);
    (void)sql(w, std::format("UPDATE api_keys SET expires={:.6f} WHERE id={}", wall_s() - 5, q(kid3)));
    REQUIRE(msgs_call(w.base(), key3).status_code == 401);
    const auto [key4, kid4] = new_key(a, obj({{"name", "rev"}}));
    REQUIRE(a.r("DELETE", "/api/apikeys/" + kid4).status_code == 200);
    REQUIRE(msgs_call(w.base(), key4).status_code == 401);
    Json k1, k2;
    for (const auto& k : a.r("GET", "/api/apikeys").json()["keys"].items()) {
        if (k["id"] == Json(kid)) k1 = k;
        if (k["id"] == Json(kid2)) k2 = k;
    }
    REQUIRE(k1["requests"].int_or(0) >= 2 && k1["last_used"].truthy() && k2["tokens"].int_or(0) >= 1);
}

TEST(test_model_and_surface_restrictions) {
    auto& w = W();
    auto& a = *w.user_a;
    const auto [key, kid] = new_key(a, obj({{"name", "models"}, {"models", arr({"lmstudio::*"})}}));
    auto r = msgs_call(w.base(), key);   // alias/default -> ollama::fake-native: not allowed
    REQUIRE(r.status_code == 403 && r.json()["error"]["type"] == Json("permission_error"));
    const std::vector<Header> H{{"Authorization", "Bearer " + key}};
    const Json body = obj({{"model", Json(FAKE)}, {"messages", user("hi")}});
    REQUIRE(http_post(w.base() + "/v1/chat/completions", {.json = body, .headers = H, .timeout = 60}).status_code == 403);
    const auto ok = http_post(w.base() + "/v1/chat/completions", {.json = merged(body, obj({{"model", Json(FAKE_TAGS)}})), .headers = H, .timeout = 60});
    ASSERT_MSG(ok.status_code == 200, ok.text);
    const Json tags = http_get(w.base() + "/ollama/api/tags", {.headers = H, .timeout = 30}).json()["models"];
    bool all_lm = true;
    for (const auto& m : tags.items()) all_lm = all_lm && starts(m["name"], "lmstudio::");
    REQUIRE(tags.truthy() && all_lm);
    const auto [key2, kid2] = new_key(a, obj({{"name", "surf"}, {"surfaces", arr({"ollama"})}}));
    REQUIRE(msgs_call(w.base(), key2).status_code == 403);
    REQUIRE(http_get(w.base() + "/ollama/api/tags", {.headers = {{"x-api-key", key2}}, .timeout = 30}).status_code == 200);
    const auto bad = a.r("POST", "/api/apikeys", obj({{"name", "x"}, {"surfaces", arr({"smtp"})}}));
    REQUIRE(bad.status_code == 400);
}

// ------------------------------------------------------------------ log, usage, isolation
TEST(test_log_rows_without_secrets_and_isolation) {
    auto& w = W();
    auto& a = *w.user_a;
    auto& b = *w.user_b;
    auto& admin = *w.admin;
    const auto [key, kid] = new_key(a, obj({{"name", "logged"}}));
    REQUIRE(msgs_call(w.base(), key).status_code == 200);
    const auto r = http_post(w.base() + "/v1/chat/completions", {.json = obj({{"model", Json(FAKE)}, {"messages", user("hi")}, {"stream", true}}),
                                                                  .headers = {{"Authorization", "Bearer " + key}}, .timeout = 60});
    REQUIRE(r.status_code == 200);
    sleep_s(0.3);
    const Json items = a.r("GET", "/api/apilog", std::nullopt, {.params = {{"key_id", kid}}}).json()["items"];
    bool anth = false, oai = false;
    Json chat;
    for (const auto& i : items.items()) {
        anth = anth || (i["surface"] == Json("anthropic") && i["path"] == Json("/v1/messages") && i["stream"] == Json(0));
        oai = oai || (i["surface"] == Json("openai") && i["path"] == Json("/v1/chat/completions") && i["stream"] == Json(1));
        if (i["surface"] == Json("openai") && chat.is_null()) chat = i;
    }
    REQUIRE(anth && oai);
    if (chat.is_null()) throw std::runtime_error("StopIteration: no openai row");
    REQUIRE(chat["model"] == Json(FAKE) && chat["status"] == Json(200) && !chat["output_tokens"].is_null());
    const std::string dump = sql(w, "SELECT * FROM api_requests");
    REQUIRE(!has(dump, key) && !has(dump, key.substr(3)));
    REQUIRE(!has(sql(w, "SELECT * FROM api_keys"), key));
    REQUIRE(!has(read_file(w.data / "server.log"), key));
    // refused calls from nobody are not logged (WEB5-3: anyone could fill the table with them)
    (void)msgs_call(w.base(), "ak_" + std::string(40, 'q'));
    const Json errs = admin.r("GET", "/api/apilog", std::nullopt, {.params = {{"scope", "all"}, {"status", "error"}}}).json()["items"];
    for (const auto& e : errs.items()) REQUIRE(!e["user_id"].is_null());
    // isolation
    REQUIRE(b.r("DELETE", "/api/apikeys/" + kid).status_code == 404);
    REQUIRE(b.r("PATCH", "/api/apikeys/" + kid, obj({{"rpm", 1}})).status_code == 404);
    REQUIRE(!vin(ids(b.r("GET", "/api/apikeys").json()["keys"]), kid));
    for (const auto& i : b.r("GET", "/api/apilog").json()["items"].items()) REQUIRE(i["user_id"] == Json(b.id));
    REQUIRE(!b.r("GET", "/api/apilog", std::nullopt, {.params = {{"key_id", kid}}}).json()["items"].truthy());
    REQUIRE(b.r("GET", "/api/apilog", std::nullopt, {.params = {{"scope", "all"}}}).status_code == 403);
    REQUIRE(b.r("GET", "/api/apilog/usage", std::nullopt, {.params = {{"scope", "all"}}}).status_code == 403);
    REQUIRE(b.r("PUT", "/api/apikeys/aliases", obj({{"aliases", obj({{"x", Json(FAKE)}})}})).status_code == 403);
    REQUIRE(w.anon->r("GET", "/api/apilog").status_code == 401);
    const Json every = admin.r("GET", "/api/apilog", std::nullopt, {.params = {{"scope", "all"}, {"key_id", kid}}}).json()["items"];
    REQUIRE(every.truthy());
    for (const auto& i : every.items()) REQUIRE(i["user_id"] == Json(a.id));
    const Json use = admin.r("GET", "/api/apilog/usage", std::nullopt, {.params = {{"scope", "all"}}}).json();
    bool by_a = false;
    for (const auto& u : use["by_user"].items()) by_a = by_a || u["user_id"] == Json(a.id);
    REQUIRE(by_a && use["by_day"].truthy());
    const Json mine = a.r("GET", "/api/apilog/usage").json();
    bool by_k = false;
    for (const auto& k : mine["by_key"].items()) by_k = by_k || k["key_id"] == Json(kid);
    REQUIRE(by_k && !mine.contains("by_user"));
    // admin-set alias
    REQUIRE(admin.r("PUT", "/api/apikeys/aliases", obj({{"aliases", obj({{"claude-*", Json(FAKE_TAGS)}})}})).status_code == 200);
    REQUIRE(msgs_call(w.base(), key).json()["model"] == Json(FAKE_TAGS));
    REQUIRE(admin.r("PUT", "/api/apikeys/aliases", obj({{"aliases", Json::object()}})).status_code == 200);
}

// ------------------------------------------------------------------ local mode
TEST(test_local_mode_keys_optional_and_token_still_required) {
    auto fakes = start_fakes();
    struct Guard {
        Fakes& f;
        ~Guard() { f.shutdown(); }
    } guard{fakes};
    const auto data = make_data("apicompat-local", {.settings = obj({{"default_model", Json(FAKE)}}), .providers = fake_provider_config(fakes.ports), .lfm = false});
    Server srv(data, {.args = {"--token", "tok-apicompat-123456789"}});
    srv.start();
    const std::string base = srv.base();
    const std::vector<Header> T{{"Authorization", "Bearer tok-apicompat-123456789"}};
    const Json body = J(R"({"model": "claude-x", "max_tokens": 20, "messages": [{"role": "user", "content": "hi"}]})");
    REQUIRE(http_post(base + "/v1/messages", {.json = body, .timeout = 30}).status_code == 401);   // token rule holds on /v1
    REQUIRE(http_get(base + "/ollama/api/tags", {.timeout = 30}).status_code == 401);
    // a wrong token in the URL is a refusal whatever characters it holds (non-ASCII used to raise: HTTP 500)
    for (const char* wrong : {"tok-wrong", "tök-é中", "tok-apicompat-123456789é"})
        ASSERT_MSG(http_get(base + "/api/status", {.params = {{"token", wrong}}, .timeout = 30}).status_code == 401, wrong);
    const auto ok = http_get(base + "/api/status", {.params = {{"token", "tok-apicompat-123456789"}}, .follow_redirects = false, .timeout = 30});
    REQUIRE((ok.status_code == 302 || ok.status_code == 307) && !has(hdr(ok, "location"), "token=") && ok.headers.contains("set-cookie"));
    REQUIRE(http_post(base + "/v1/messages", {.json = body, .headers = {{"x-api-key", "tok-apicompat-123456789"}}, .timeout = 60}).status_code == 200);
    const auto k = http_post(base + "/api/apikeys", {.json = obj({{"name", "local"}, {"rpm", 1}}), .headers = T, .timeout = 30});
    ASSERT_MSG(k.status_code == 201, k.text);
    const std::string key = k.json()["key"].str();
    // a key alone does not replace the token
    REQUIRE(http_post(base + "/v1/messages", {.json = body, .headers = {{"x-api-key", key}}, .timeout = 30}).status_code == 401);
    const std::vector<Header> both{{"Authorization", "Bearer " + key}, {"x-api-key", "tok-apicompat-123456789"}};
    REQUIRE(http_post(base + "/v1/messages", {.json = body, .headers = both, .timeout = 60}).status_code == 200);
    REQUIRE(http_post(base + "/v1/messages", {.json = body, .headers = both, .timeout = 60}).status_code == 429);   // its limit applies
    bool found = false;
    for (const auto& i : http_get(base + "/api/apilog", {.headers = T, .timeout = 30}).json()["items"].items())
        found = found || i["key_id"] == k.json()["id"];
    REQUIRE(found);
    srv.stop();
}

KIT_MAIN
