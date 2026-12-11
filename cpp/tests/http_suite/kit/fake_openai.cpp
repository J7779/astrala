// Test kit: port of tests/fake_openai_server.py (Ollama / LM Studio / strict OpenAI-compatible stand-ins).
#include "kit/fake_openai.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <mutex>
#include <set>

#include "kit/env.hpp"

namespace astrala::kit::fake {

namespace {

struct State {
    std::mutex mu;
    std::vector<Json> log, bodies;                                  // guarded by mu
    std::map<std::string, std::map<std::string, Json>> loaded{{"ollama", {}}, {"lmstudio", {}}, {"custom", {}}};
    std::map<std::string, Json> caps;                               // guarded by mu
    double delay = 0.01;                                            // guarded by mu
    bool has_unload_api = true;                                     // guarded by mu
    State() { reset_caps(); }
    void reset_caps() {
        caps = {{"fake-native", arr({"completion", "tools", "thinking"})},
                {"fake-tags", arr({"completion", "tools"})},
                {"fake-embed", arr({"embedding"})}};
    }
};

State& S() {
    static State s;
    return s;
}

Json caps_of(const Json& model) {
    std::scoped_lock lock(S().mu);
    auto it = model.is_string() ? S().caps.find(model.str()) : S().caps.end();
    return it == S().caps.end() ? Json() : it->second;
}

bool caps_has(const Json& caps, std::string_view what) {
    for (const auto& c : caps.items())
        if (c.is_string() && c.str() == what) return true;
    return false;
}

void pause() { sleep_s(delay()); }

// Ollama semantics: a model leaves memory keep_alive seconds after its last use (0 = at once). Caller holds mu.
void expire_locked(const std::string& kind) {
    const double now = wall_s();
    auto& m = S().loaded[kind];
    for (auto it = m.begin(); it != m.end();) {
        const Json& st = it->second;
        const Json& ka = st["keep_alive"];
        if (ka.is_number() && ka.double_or(-1) >= 0 && !st["busy"].truthy() && now - st["t"].double_or(0) >= ka.double_or(0))
            it = m.erase(it);
        else
            ++it;
    }
}

Json details(const std::string& m) {
    return obj({{"family", m.find("embed") != std::string::npos ? "bert" : "fake"}, {"families", arr({"fake"})},
                {"parameter_size", "2B"}, {"quantization_level", "Q4_K_M"}, {"format", "gguf"}});
}

bool is_zero(const Json& v) { return (v.is_number() && v.double_or(1) == 0.0) || (v.is_bool() && !v.bool_or(true)); }

std::string key_of(const Json& v) { return v.is_string() ? v.str() : py_str(v); }

http::Response handle_get(const std::string& kind, const std::string& path) {
    if (kind == "ollama" && path == "/api/version") return json_reply(obj({{"version", "0.0-fake"}}));
    if (kind == "ollama" && path == "/api/tags") {
        Json models = Json::array();
        for (const auto& m : MODELS) models.push_back(obj({{"name", m}, {"size", 1234567890}, {"details", details(m)}}));
        return json_reply(obj({{"models", models}}));
    }
    if (kind == "ollama" && path == "/api/ps") {
        std::scoped_lock lock(S().mu);
        expire_locked("ollama");
        Json models = Json::array();
        for (const auto& [m, st] : S().loaded["ollama"])
            models.push_back(obj({{"name", m}, {"model", m}, {"size_vram", 1234567890}, {"context_length", st["num_ctx"]}}));
        return json_reply(obj({{"models", models}}));
    }
    if (kind == "lmstudio" && path == "/api/v0/models") {
        std::scoped_lock lock(S().mu);
        expire_locked("lmstudio");
        Json data = Json::array();
        const auto& ld = S().loaded["lmstudio"];
        for (const auto& m : MODELS) {
            const bool embed = m.find("embed") != std::string::npos;
            auto it = ld.find(m);
            data.push_back(obj({{"id", m}, {"type", embed ? "embeddings" : "llm"},
                                {"state", it != ld.end() ? "loaded" : "not-loaded"}, {"max_context_length", 8192},
                                {"quantization", "4bit"}, {"loaded_context_length", it != ld.end() ? it->second["num_ctx"] : Json()},
                                {"capabilities", embed ? Json::array() : arr({"tool_use"})}, {"compatibility_type", "mlx"}}));
        }
        return json_reply(obj({{"data", data}}));
    }
    if (path == "/v1/models") {
        Json data = Json::array();
        for (const auto& m : MODELS) data.push_back(obj({{"id", m}, {"object", "model"}}));
        return json_reply(obj({{"object", "list"}, {"data", data}}));
    }
    return json_reply(obj({{"error", "not found"}}), 404);
}

http::Response ollama_chat(const Json& body) {
    const Json model = body["model"];
    if (body["think"].truthy() && !caps_has(caps_of(model), "thinking"))
        return json_reply(obj({{"error", std::format("{} does not support thinking", py_str(model))}}), 400);
    const Json& opts = body["options"];
    const std::string mkey = key_of(model);
    {
        std::scoped_lock lock(S().mu);
        Json& st = S().loaded["ollama"][mkey];
        if (st.is_null()) st = Json::object();
        st.set("num_ctx", opts["num_ctx"].truthy() ? opts["num_ctx"] : Json(2048));
        st.set("keep_alive", body.contains("keep_alive") ? body["keep_alive"] : Json(300));
        st.set("t", wall_s());
        st.set("busy", true);
    }
    const Json messages = body["messages"].is_array() ? body["messages"] : Json::array();
    const Json tools = body["tools"].is_array() ? body["tools"] : Json::array();
    const Json last = messages.size() ? messages[messages.size() - 1] : Json::object();
    auto producer = [=](http::StreamWriter& w) -> Status {
        auto send = [&](const Json& o) -> bool {
            if (!w.write(python_json_dumps(o) + "\n")) return false;
            pause();
            return true;
        };
        auto finish = [&] {
            std::scoped_lock lock(S().mu);
            auto& m = S().loaded["ollama"];
            if (auto it = m.find(mkey); it != m.end()) {
                it->second.set("t", wall_s());
                it->second.set("busy", false);
            }
            expire_locked("ollama");
        };
        auto msg = [&](Json m) { return obj({{"model", model}, {"message", std::move(m)}, {"done", false}}); };
        bool ok = true;
        if (body["think"].truthy())
            for (const char* piece : {"Native ", "reasoning ", "text."})
                if (ok) ok = send(msg(obj({{"role", "assistant"}, {"content", ""}, {"thinking", piece}})));
        if (ok && tools.size() && last["role"].str() == "user") {
            ok = send(msg(obj({{"role", "assistant"}, {"content", ""},
                               {"tool_calls", arr({obj({{"function", obj({{"name", tools[0]["function"]["name"]},
                                                                          {"arguments", obj({{"path", "."}})}})}})})}})));
        } else if (ok) {
            const std::string answer = last["role"].str() == "tool"
                                           ? "Tool said: " + py_prefix(py_str(last["content"]), 40)
                                           : std::format("Hello from {} on ollama.", py_str(model));
            const std::string lc = py_str(last["content"].truthy() ? last["content"] : Json(""));
            const int n = lc.find("slowly") != std::string::npos ? 40 : 1;
            for (int i = 0; i < n && ok; ++i) {
                std::size_t pos = 0;
                while (ok) {
                    const auto sp = answer.find(' ', pos);
                    const std::string piece = answer.substr(pos, sp == std::string::npos ? std::string::npos : sp - pos);
                    ok = send(msg(obj({{"role", "assistant"}, {"content", piece + " "}})));
                    if (sp == std::string::npos) break;
                    pos = sp + 1;
                }
            }
        }
        if (ok)
            ok = send(obj({{"model", model}, {"message", obj({{"role", "assistant"}, {"content", ""}})}, {"done", true},
                           {"done_reason", "stop"}, {"prompt_eval_count", 11}, {"eval_count", 7},
                           {"eval_duration", 70000000}, {"prompt_eval_duration", 10000000}}));
        finish();
        return {};
    };
    return http::Response::stream(producer, "application/x-ndjson");
}

http::Response openai_chat(const std::string& kind, const Json& body) {
    const Json model = body["model"];
    if (kind == "lmstudio") {
        std::scoped_lock lock(S().mu);
        Json& st = S().loaded["lmstudio"][key_of(model)];
        if (st.is_null()) st = obj({{"num_ctx", Json()}});
        st.set("keep_alive", body["ttl"]);
        st.set("t", wall_s());
    }
    const Json messages = body["messages"].is_array() ? body["messages"] : Json::array();
    const Json tools = body["tools"].is_array() ? body["tools"] : Json::array();
    const Json last = messages.size() ? messages[messages.size() - 1] : Json::object();
    auto producer = [=](http::StreamWriter& w) -> Status {
        bool ok = true;
        auto send_raw = [&](const std::string& s) {
            if (ok) ok = static_cast<bool>(w.write("data: " + s + "\n\n"));
            if (ok) pause();
        };
        auto delta = [&](Json d, Json fin) {
            send_raw(python_json_dumps(obj({{"id", "x"}, {"object", "chat.completion.chunk"}, {"model", model},
                                            {"choices", arr({obj({{"index", 0}, {"delta", std::move(d)}, {"finish_reason", std::move(fin)}})})}})));
        };
        const std::string rkey = kind == "ollama" ? "reasoning" : "reasoning_content";
        const bool want_tool = tools.size() && last["role"].str() == "user";
        const Json tool_name = tools.size() ? tools[0]["function"]["name"] : Json("");
        const std::string answer = last["role"].str() == "tool" ? "Tool said: " + py_prefix(py_str(last["content"]), 40)
                                                               : std::format("Hello from {} on {}.", py_str(model), kind);
        if (model.is_string() && model.str() == "fake-tags") {
            std::string text = "<think>Tag style reasoning here.</think>";
            if (want_tool)
                text += "Let me check.<tool_call>{\"name\": \"" + py_str(tool_name) + "\", \"arguments\": {\"path\": \".\"}}</tool_call>";
            else
                text += answer;
            const std::size_t n = py_len(text);
            for (std::size_t i = 0; i < n && ok; i += 7) {
                const std::string head = py_prefix(text, i);
                delta(obj({{"content", py_prefix(std::string_view(text).substr(head.size()), 7)}}), Json());
            }
            delta(Json::object(), "stop");
        } else {
            const std::string lc = py_str(last["content"].truthy() ? last["content"] : Json(""));
            const bool slow = lc.find("slowly") != std::string::npos;
            std::vector<std::string> pieces;
            if (slow)
                for (int i = 1; i < 26; ++i) pieces.push_back(std::format("Step {}: weighing the options. ", i));
            else
                pieces = {"Native ", "reasoning ", "text."};
            for (const auto& p : pieces) {
                delta(obj({{rkey, p}}), Json());
                if (slow) sleep_s(0.08);
            }
            if (want_tool) {
                delta(obj({{"tool_calls", arr({obj({{"index", 0}, {"id", "call_fake1"}, {"type", "function"},
                                                    {"function", obj({{"name", tool_name}, {"arguments", ""}})}})})}}), Json());
                for (const char* p : {"{\"pa", "th\": ", "\".\"}"})
                    delta(obj({{"tool_calls", arr({obj({{"index", 0}, {"function", obj({{"arguments", p}})}})})}}), Json());
                delta(Json::object(), "tool_calls");
            } else {
                std::size_t pos = 0;
                while (ok) {
                    const auto sp = answer.find(' ', pos);
                    delta(obj({{"content", answer.substr(pos, sp == std::string::npos ? std::string::npos : sp - pos) + " "}}), Json());
                    if (sp == std::string::npos) break;
                    pos = sp + 1;
                }
                delta(Json::object(), "stop");
            }
        }
        if (body.contains("stream_options"))
            send_raw(python_json_dumps(obj({{"id", "x"}, {"object", "chat.completion.chunk"}, {"model", model}, {"choices", Json::array()},
                                            {"usage", obj({{"prompt_tokens", 11}, {"completion_tokens", 7}, {"total_tokens", 18}})}})));
        send_raw("[DONE]");
        return {};
    };
    return http::Response::stream(producer, "text/event-stream");
}

http::Response handle_post(const std::string& kind, const std::string& path, const std::string& raw) {
    if (path == "/v1/audio/transcriptions") {   // multipart, as OpenAI clients send it
        const bool text_fmt = raw.find("name=\"response_format\"\r\n\r\ntext") != std::string::npos;
        std::string model;
        if (auto p = raw.find("name=\"model\"\r\n\r\n"); p != std::string::npos) {
            const auto start = p + std::string_view("name=\"model\"\r\n\r\n").size();
            model = raw.substr(start, raw.find("\r\n", start) - start);
        }
        {
            std::scoped_lock lock(S().mu);
            S().log.push_back(obj({{"kind", kind}, {"path", path}, {"keys", arr({"file", "model"})}}));
            S().bodies.push_back(obj({{"kind", kind}, {"path", path}, {"model", model}, {"bytes", raw.size()}}));
        }
        const std::string text = std::format("fake transcript ({} bytes)", raw.size());
        return text_fmt ? raw_reply(text, "text/plain") : json_reply(obj({{"text", text}}));
    }
    Json body = raw.empty() ? Json::object() : J(raw);
    {
        Json keys = Json::array();
        std::vector<std::string> ks;
        for (const auto& [k, v] : body.members()) ks.push_back(k);
        std::sort(ks.begin(), ks.end());
        for (const auto& k : ks) keys.push_back(k);
        Json rec = obj({{"kind", kind}, {"path", path}});
        for (const auto& [k, v] : body.members())
            if (k != "messages") rec.set(k, v);
        std::string system;
        for (const auto& m : body["messages"].items())
            if (m.is_object() && m["role"].is_string() && m["role"].str() == "system")
                system += (system.empty() ? "" : " ") + py_str(m["content"]);
        rec.set("_system", system);
        // audioin: did an input_audio part arrive, and what text did the last user message carry
        Json last_user = Json::object();
        const auto& msgs = body["messages"].items();
        for (auto it = msgs.rbegin(); it != msgs.rend(); ++it)
            if (it->is_object() && it->find("role") != nullptr && (*it)["role"] == Json("user")) {
                last_user = *it;
                break;
            }
        const Json parts = last_user["content"].is_array() ? last_user["content"] : Json::array();
        int audio = 0;
        std::string user_text;
        bool first = true;
        for (const auto& p : parts.items()) {
            if (!p.is_object()) continue;
            if (p["type"].is_string() && p["type"].str() == "input_audio") ++audio;
            user_text += (first ? "" : " ") + py_str(p["text"].truthy() ? p["text"] : Json(""));
            first = false;
        }
        if (parts.size() == 0) user_text = py_str(last_user["content"].truthy() ? last_user["content"] : Json(""));
        rec.set("_audio_parts", audio);
        rec.set("_user_text", user_text);
        std::scoped_lock lock(S().mu);
        S().log.push_back(obj({{"kind", kind}, {"path", path}, {"keys", keys}}));
        S().bodies.push_back(std::move(rec));
        if (S().bodies.size() > kMaxBodies)
            S().bodies.erase(S().bodies.begin(), S().bodies.begin() + static_cast<std::ptrdiff_t>(S().bodies.size() - kMaxBodies));
    }
    if (kind == "ollama" && path == "/api/show") {
        const Json name = body["model"].truthy() ? body["model"] : body["name"];
        Json caps = caps_of(name);
        if (caps.is_null()) caps = arr({"completion"});
        return json_reply(obj({{"model_info", obj({{"general.architecture", "fake"}, {"fake.context_length", 4096}})},
                               {"capabilities", caps}, {"parameters", "num_ctx 2048"},
                               {"template", "{{ if .Tools }}tools{{ end }}{{ if .Think }}think{{ end }}{{ .Prompt }}"}}));
    }
    if (kind == "ollama" && path == "/api/generate") {
        const bool unload = body.contains("keep_alive") && is_zero(body["keep_alive"]);
        if (unload) {
            std::scoped_lock lock(S().mu);
            S().loaded["ollama"].erase(key_of(body["model"]));
        }
        return json_reply(obj({{"done", true}, {"unloaded", unload}}));
    }
    if (kind == "ollama" && path == "/api/chat") return ollama_chat(body);
    if (kind == "lmstudio" && path == "/api/v1/models/unload") {
        std::scoped_lock lock(S().mu);
        if (!S().has_unload_api) return json_reply(obj({{"error", "not found"}}), 404);
        S().loaded["lmstudio"].erase(key_of(body["instance_id"]));
        return json_reply(obj({{"instance_id", body["instance_id"]}}));
    }
    if (kind == "lmstudio" && path == "/api/v1/models/load") {
        std::scoped_lock lock(S().mu);
        S().loaded["lmstudio"][key_of(body["model"])] = obj({{"num_ctx", body["context_length"]}, {"keep_alive", Json()}, {"t", wall_s()}});
        return json_reply(obj({{"status", "loaded"}}));
    }
    if (path == "/v1/images/generations") {
        const auto n = std::clamp<std::int64_t>(body["n"].truthy() ? body["n"].int_or(1) : 1, 1, 4);
        Json data = Json::array();
        for (std::int64_t i = 0; i < n; ++i) data.push_back(obj({{"b64_json", FAKE_PNG_B64}, {"revised_prompt", body["prompt"]}}));
        return json_reply(obj({{"created", static_cast<std::int64_t>(wall_s())}, {"data", data}}));
    }
    if (path == "/v1/audio/speech") {
        const std::string fmt = body["response_format"].truthy() ? py_str(body["response_format"]) : "mp3";
        return raw_reply(fake_wav(), fmt == "wav" ? "audio/wav" : "audio/mpeg");
    }
    if (path == "/v1/embeddings") {
        Json texts = body["input"].truthy() ? body["input"] : Json::array();
        if (texts.is_string()) texts = arr({texts});
        Json data = Json::array();
        std::size_t i = 0;
        for (const auto& t : texts.items()) {
            const double len = static_cast<double>(py_len(py_str(t)) % 7 + 1);
            data.push_back(obj({{"index", i}, {"embedding", arr({len, 1.0, static_cast<double>(i + 1)})}}));
            ++i;
        }
        return json_reply(obj({{"data", data}}));
    }
    if (path == "/v1/chat/completions") {
        if (kind == "custom") {
            std::vector<std::string> extra;
            for (const auto& [k, v] : body.members())
                if (std::find(STANDARD.begin(), STANDARD.end(), k) == STANDARD.end()) extra.push_back(k);
            if (!extra.empty()) {
                std::sort(extra.begin(), extra.end());
                Json list = Json::array();
                for (const auto& e : extra) list.push_back(e);
                return json_reply(obj({{"error", obj({{"message", "unknown fields: " + py_str(list)}})}}), 400);
            }
        }
        return openai_chat(kind, body);
    }
    return json_reply(obj({{"error", "not found"}}), 404);
}

}   // namespace

std::string fake_wav(double seconds, int rate) {
    const auto frames = static_cast<std::uint32_t>(seconds * rate);
    const std::uint32_t data_len = frames * 2;
    std::string out;
    auto u32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xffu));
    };
    auto u16 = [&](std::uint16_t v) {
        out.push_back(static_cast<char>(v & 0xffu));
        out.push_back(static_cast<char>(v >> 8));
    };
    out += "RIFF";
    u32(36 + data_len);
    out += "WAVEfmt ";
    u32(16);
    u16(1);
    u16(1);
    u32(static_cast<std::uint32_t>(rate));
    u32(static_cast<std::uint32_t>(rate) * 2);
    u16(2);
    u16(16);
    out += "data";
    u32(data_len);
    out.append(data_len, '\0');
    return out;
}

std::unique_ptr<FakeHttpServer> start(std::string_view kind_in, std::uint16_t port) {
    const std::string kind(kind_in);
    if (kind != "ollama" && kind != "lmstudio" && kind != "custom") throw std::runtime_error("fake kind must be ollama, lmstudio or custom");
    return std::make_unique<FakeHttpServer>("openai-" + kind, [kind](http::Request& q) -> http::Response {
        if (kind == "custom" && q.header("authorization").value_or("") != "Bearer test-key")
            return json_reply(obj({{"error", obj({{"message", "invalid api key"}})}}), 401);
        const std::string path = path_of(q);
        if (q.method() == "GET") return handle_get(kind, path);
        if (q.method() == "POST") return handle_post(kind, path, body_of(q));
        return json_reply(obj({{"error", "not found"}}), 501);
    }, port);
}

std::vector<Json> LOG() {
    std::scoped_lock lock(S().mu);
    return S().log;
}
std::vector<Json> BODIES() {
    std::scoped_lock lock(S().mu);
    return S().bodies;
}
std::size_t bodies_size() {
    std::scoped_lock lock(S().mu);
    return S().bodies.size();
}
std::vector<Json> bodies_since(std::size_t n0) {
    std::scoped_lock lock(S().mu);
    if (n0 >= S().bodies.size()) return {};
    return {S().bodies.begin() + static_cast<std::ptrdiff_t>(n0), S().bodies.end()};
}
Json loaded(std::string_view kind) {
    std::scoped_lock lock(S().mu);
    // A plain read, like reading the Python LOADED dict: expiry happens only where the fake server itself expires.
    Json out = Json::object();
    for (const auto& [m, st] : S().loaded[std::string(kind)]) out.set(m, st);
    return out;
}
void set_loaded(std::string_view kind, std::string_view model, const Json& state) {
    std::scoped_lock lock(S().mu);
    S().loaded[std::string(kind)][std::string(model)] = state;
}
void clear_loaded(std::string_view kind) {
    std::scoped_lock lock(S().mu);
    S().loaded[std::string(kind)].clear();
}
void set_caps(std::string_view model, const Json& caps) {
    std::scoped_lock lock(S().mu);
    S().caps[std::string(model)] = caps;
}
void set_delay(double s) {
    std::scoped_lock lock(S().mu);
    S().delay = s;
}
double delay() {
    std::scoped_lock lock(S().mu);
    return S().delay;
}
void set_has_unload_api(bool on) {
    std::scoped_lock lock(S().mu);
    S().has_unload_api = on;
}
void reset() {
    std::scoped_lock lock(S().mu);
    S().log.clear();
    S().bodies.clear();
    for (auto& [k, m] : S().loaded) m.clear();
    S().reset_caps();
    S().delay = 0.01;
    S().has_unload_api = true;
}

}   // namespace astrala::kit::fake
