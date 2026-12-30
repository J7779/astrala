// Pure converters between the public API shapes and Astrala's internal chat format.
// Python matched: astrala/api_anthropic.py (all), astrala/api_ollama.py (all), astrala/api_responses.py
// (to_internal, ResponseBuilder), server.py (_openai_messages, EFFORT, v1_chat's tool_obj/usage/finish_of),
// astrala/features/apicompat.py (surface_of, model_allowed), astrala/media.py (split_sentences, _safe_user,
// MEDIA_TYPES, ID_RE), astrala/features/media.py (_subtitles), astrala/audioin.py (estimate_tokens).
#include <algorithm>
#include <cmath>
#include <format>

#include "astrala/base/clock.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/feat_apicompat/apicompat.hpp"
#include "apicompat_internal.hpp"

namespace astrala::feat_apicompat {

std::u32string to_u32(std::string_view s) {
    auto r = text::decode_utf8_all(text::is_valid_utf8(s) ? s : std::string_view(text::repair_utf8(s)));
    if (r) return std::move(*r);
    auto again = text::decode_utf8_all(text::repair_utf8(s));
    return again ? std::move(*again) : std::u32string();
}

std::string from_u32(std::u32string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char32_t c : s) text::append_utf8(out, c);
    return out;
}

bool py_space(char32_t c) noexcept {
    return c == U' ' || (c >= U'\t' && c <= U'\r') || (c >= 0x1C && c <= 0x1F) || c == 0x85 || c == 0xA0 ||
           c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F ||
           c == 0x3000;
}

std::string py_strip(std::string_view s, bool left, bool right) {
    std::u32string u = to_u32(s);
    std::size_t b = 0, e = u.size();
    if (left) {
        while (b < e && py_space(u[b])) ++b;
    }
    if (right) {
        while (e > b && py_space(u[e - 1])) --e;
    }
    if (b == 0 && e == u.size()) return std::string(s);
    return from_u32(std::u32string_view(u).substr(b, e - b));
}

std::string py_str(const Json& v) {
    if (v.is_string()) return v.str();
    if (v.is_null()) return "None";
    if (v.is_bool()) return v.bool_or(false) ? "True" : "False";
    if (v.is_int()) return std::to_string(v.int_or(0));
    if (v.is_number()) return python_float_repr(v.double_or(0), false);
    return python_json_dumps(v, PythonDumpOptions{.ensure_ascii = false});
}

std::string new_hex_id(std::string_view prefix, std::size_t hex_chars) {
    std::string hex = ids::uuid4_hex();
    while (hex.size() < hex_chars) hex += ids::uuid4_hex();
    return std::string(prefix) + hex.substr(0, hex_chars);
}

std::string dumps(const Json& v, bool ensure_ascii) {
    return python_json_dumps(v, PythonDumpOptions{.ensure_ascii = ensure_ascii});
}

Json stats_json(const app::GenerationStats& s) { return s.to_json(); }

namespace shapes {

namespace {


std::string text_of_blocks(const Json& content) {
    if (content.is_string()) return content.str();
    std::string out;
    if (content.is_array()) {
        for (const auto& b : content.items()) {
            if (b.is_object() && b["type"].is_string() && b["type"].str() == "text") out += b["text"].str();
        }
    }
    return out;
}

bool in_list(std::string_view v, std::initializer_list<std::string_view> list) {
    return std::ranges::find(list, v) != list.end();
}

std::vector<std::string> clean_stops(std::vector<std::string> stops) {
    std::erase_if(stops, [](const std::string& s) { return s.empty(); });
    return stops;
}

bool fnmatch_u32(std::u32string_view n, std::u32string_view p) {
    std::size_t ni = 0, pi = 0, star_p = std::u32string_view::npos, star_n = 0;
    auto match_class = [&](std::size_t at, char32_t c, std::size_t& next) -> std::optional<bool> {
        // p[at] == '['; returns nullopt when the class is not closed (then '[' is a literal)
        std::size_t i = at + 1;
        bool negate = false;
        if (i < p.size() && p[i] == U'!') {
            negate = true;
            ++i;
        }
        const std::size_t first = i;
        bool hit = false;
        while (i < p.size() && (p[i] != U']' || i == first)) {
            if (i + 2 < p.size() && p[i + 1] == U'-' && p[i + 2] != U']') {
                if (p[i] <= c && c <= p[i + 2]) hit = true;
                i += 3;
            } else {
                if (p[i] == c) hit = true;
                ++i;
            }
        }
        if (i >= p.size()) return std::nullopt;
        next = i + 1;
        return hit != negate;
    };
    while (ni < n.size()) {
        if (pi < p.size()) {
            const char32_t pc = p[pi];
            if (pc == U'*') {
                star_p = pi++;
                star_n = ni;
                continue;
            }
            if (pc == U'?') {
                ++pi;
                ++ni;
                continue;
            }
            if (pc == U'[') {
                std::size_t next = 0;
                auto m = match_class(pi, n[ni], next);
                if (!m) {
                    if (n[ni] == U'[') {
                        ++pi;
                        ++ni;
                        continue;
                    }
                } else if (*m) {
                    pi = next;
                    ++ni;
                    continue;
                }
            } else if (pc == n[ni]) {
                ++pi;
                ++ni;
                continue;
            }
        }
        if (star_p != std::u32string_view::npos) {
            pi = star_p + 1;
            ni = ++star_n;
            continue;
        }
        return false;
    }
    while (pi < p.size() && p[pi] == U'*') ++pi;
    return pi == p.size();
}

}   // namespace

// ------------------------------------------------------------------------------------------------ helpers
std::string_view surface_of(std::string_view path) noexcept {
    if (path == "/ollama" || path.starts_with("/ollama/")) return "ollama";
    if (path.starts_with("/v1/messages")) return "anthropic";
    if (path.starts_with("/v1/responses")) return "responses";
    if (path == "/v1/mcp" || path.starts_with("/v1/mcp/")) return "mcp";
    if (path.starts_with("/v1/")) return "openai";
    return "";
}

bool fnmatch_case(std::string_view name, std::string_view pattern) {
    return fnmatch_u32(to_u32(name), to_u32(pattern));
}

bool model_allowed(const Json& key, std::string_view model_id) {
    const Json& pats = key["models"];
    if (!pats.truthy()) return true;
    if (model_id.empty()) return false;
    const auto sep = model_id.find("::");
    const std::string_view bare = sep == std::string_view::npos ? model_id : model_id.substr(sep + 2);
    for (const auto& p : pats.items()) {
        if (!p.is_string()) continue;
        if (fnmatch_case(model_id, p.str()) || fnmatch_case(bare, p.str())) return true;
    }
    return false;
}

std::string openai_effort(std::string_view value) {
    const std::string v = text::to_lower_ascii(value);
    if (v == "none" || v == "minimal" || v == "off") return "off";
    if (v == "low") return "low";
    if (v == "medium" || v == "xhigh" || v == "max") return v;
    return "high";
}

std::expected<Json, std::string> openai_response_format(const Json& value) {
    if (value.is_null()) return Json();
    const std::string_view type = value.is_object() ? value["type"].string_or("") : std::string_view();
    if (type == "text") return Json();
    if (type == "json_object") return Json::object({{"type", "json_object"}});
    if (type == "json_schema" && value["json_schema"].is_object() && value["json_schema"]["schema"].is_object()) return value;
    return std::unexpected(std::string("response_format must be {\"type\": \"text\"}, {\"type\": \"json_object\"} or "
                                       "{\"type\": \"json_schema\", \"json_schema\": {\"schema\": {...}}}."));
}

std::expected<Json, std::string> openai_stop(const Json& value) {
    if (value.is_null()) return Json();
    if (value.is_string()) return value.str().empty() ? Json() : Json(Json::Array{value});
    if (value.is_array() && value.size() <= 4) {
        Json out = Json::array();
        for (const auto& s : value.items()) {
            if (!s.is_string()) return std::unexpected(std::string("stop must be a string or a list of up to 4 strings."));
            if (!s.str().empty()) out.push_back(s);
        }
        return out.size() > 0 ? out : Json();
    }
    return std::unexpected(std::string("stop must be a string or a list of up to 4 strings."));
}

std::string responses_effort(std::string_view value) {
    const std::string v = text::to_lower_ascii(value);
    if (v == "off") return "high";   // not in api_responses.EFFORT
    return openai_effort(v);
}

// ------------------------------------------------------------------------------------------------ StopScanner
StopScanner::StopScanner(std::vector<std::string> stops) {
    std::size_t longest = 1;
    for (auto& s : clean_stops(std::move(stops))) {
        stops_.push_back(to_u32(s));
        longest = std::max(longest, stops_.back().size());
    }
    if (stops_.empty()) longest = 1;
    keep_ = longest - 1;
}

std::pair<std::string, std::optional<std::string>> StopScanner::feed(std::string_view text) {
    if (hit_) return {"", hit_};
    if (stops_.empty()) return {std::string(text), std::nullopt};
    buf_ += to_u32(text);
    std::optional<std::pair<std::size_t, std::size_t>> first;   // (position, stop index)
    for (std::size_t k = 0; k < stops_.size(); ++k) {
        const auto i = buf_.find(stops_[k]);
        if (i != std::u32string::npos && (!first || i < first->first)) first = {i, k};
    }
    if (first) {
        std::string out = from_u32(std::u32string_view(buf_).substr(0, first->first));
        buf_.clear();
        hit_ = from_u32(stops_[first->second]);
        return {out, hit_};
    }
    if (buf_.size() <= keep_) return {"", std::nullopt};
    const std::size_t cut = buf_.size() - keep_;
    std::string out = from_u32(std::u32string_view(buf_).substr(0, cut));
    buf_.erase(0, cut);
    return {out, std::nullopt};
}

std::string StopScanner::flush() {
    std::string out = hit_ ? std::string() : from_u32(buf_);
    buf_.clear();
    return out;
}

// ------------------------------------------------------------------------------------------------ OpenAI
Json openai_messages(const Json& raw, bool vision, const SaveImage& save) {
    Json out = Json::array();
    for (const auto& m : raw.items()) {
        Json msg = Json::object({{"role", m.contains("role") ? m["role"] : Json("user")}});
        Json content = m["content"];
        if (content.is_array()) {
            std::string texts;
            Json images = Json::array();
            for (const auto& part : content.items()) {
                const std::string_view type = part["type"].string_or("");
                if (type == "text") {
                    texts += part["text"].string_or("");
                } else if (type == "image_url") {
                    const std::string_view url = part["image_url"]["url"].string_or("");
                    std::optional<std::string> path = url.starts_with("data:") && save ? save(url) : std::nullopt;
                    if (path && vision) images.push_back(*path);
                } else if (type == "input_audio") {
                    Json clip = part["input_audio"].truthy() ? part["input_audio"] : Json::object();
                    Json* list = msg.find_mutable("audio_in");
                    if (list == nullptr) msg.set("audio_in", jarr({clip}));
                    else list->push_back(clip);
                }
            }
            content = Json(texts);
            if (images.size() > 0) msg.set("images", images);
        }
        msg.set("content", content.truthy() ? content : Json(""));
        if (m["tool_calls"].truthy()) {
            Json calls = Json::array();
            for (const auto& c : m["tool_calls"].items()) {
                const Json& fn = c["function"].truthy() ? c["function"] : Json::object();
                Json args = fn["arguments"].truthy() ? fn["arguments"] : Json::object();
                if (args.is_string()) {
                    auto parsed = Json::parse(args.str().empty() ? std::string_view("{}") : std::string_view(args.str()));
                    args = parsed ? std::move(*parsed) : Json::object();
                }
                calls.push_back(Json::object({{"id", c["id"]}, {"type", "function"},
                                              {"function", Json::object({{"name", fn["name"]}, {"arguments", args}})}}));
            }
            msg.set("tool_calls", calls);
        }
        if (m["tool_call_id"].truthy()) msg.set("tool_call_id", m["tool_call_id"]);
        if (m["reasoning_content"].truthy()) msg.set("reasoning_content", m["reasoning_content"]);
        out.push_back(std::move(msg));
    }
    return out;
}

Json openai_usage(const app::GenerationStats& stats) {
    const std::int64_t p = stats.prompt_tokens.value_or(0), c = stats.output_tokens.value_or(0);
    return Json::object({{"prompt_tokens", p}, {"completion_tokens", c}, {"total_tokens", p + c}});
}

std::string openai_finish(const app::GenerationStats& stats, std::int64_t n_tools) {
    return n_tools ? "tool_calls" : (stats.finish_reason == "length" ? "length" : "stop");
}

Json openai_tool_obj(const app::ProviderEvent& ev, std::int64_t index) {
    return Json::object({{"index", index}, {"id", ev.call_id}, {"type", "function"},
                         {"function", Json::object({{"name", ev.call_name}, {"arguments", dumps(ev.arguments, false)}})}});
}

// ------------------------------------------------------------------------------------------------ Anthropic
std::string anthropic_effort(const Json& thinking) {
    if (!thinking.is_object()) return "off";
    const std::string_view kind = thinking["type"].string_or("");
    if (kind == "disabled") return "off";
    if (kind == "adaptive") return "high";
    if (kind == "enabled") {
        const Json& b = thinking["budget_tokens"];
        if (!b.truthy() || !b.is_number() || b.is_bool()) return "low";
        const double budget = b.double_or(0);
        if (budget <= 4096) return "low";
        return budget <= 24000 ? "high" : "xhigh";
    }
    return "off";
}

Result<Internal> anthropic_to_internal(const Json& body, bool vision, const SaveImage& save) {
    if (!body["messages"].is_array() || body["messages"].size() == 0)
        return fail("invalid", "messages: a non-empty list is required", 400);
    Internal r;
    const Json& system = body["system"];
    if (system.truthy()) {
        const std::string text = text_of_blocks(system);
        if (!text.empty()) r.messages.push_back(Json::object({{"role", "system"}, {"content", text}}));
    }
    for (const auto& m : body["messages"].items()) {
        const std::string_view role = m["role"].string_or("");
        if (!m.is_object() || (role != "user" && role != "assistant"))
            return fail("invalid", "messages: each message needs role 'user' or 'assistant'", 400);
        const Json& content = m["content"];
        if (content.is_string()) {
            r.messages.push_back(Json::object({{"role", role}, {"content", content}}));
            continue;
        }
        if (!content.is_array()) return fail("invalid", "messages: content must be a string or a list of content blocks", 400);
        if (role == "assistant") {
            Json msg = Json::object({{"role", "assistant"}, {"content", ""}});
            std::string texts, thinking;
            bool any_thinking = false;
            Json calls = Json::array();
            for (const auto& b : content.items()) {
                const std::string_view kind = b["type"].string_or("");
                if (kind == "text") {
                    texts += b["text"].string_or("");
                } else if (kind == "thinking") {
                    thinking += b["thinking"].string_or("");
                    any_thinking = true;
                } else if (kind == "tool_use") {
                    calls.push_back(Json::object({{"id", b["id"]}, {"type", "function"},
                                                  {"function", Json::object({{"name", b["name"]},
                                                                             {"arguments", b["input"].truthy() ? b["input"] : Json::object()}})}}));
                }
            }
            msg.set("content", texts);
            if (any_thinking) msg.set("reasoning_content", thinking);
            if (calls.size() > 0) msg.set("tool_calls", calls);
            r.messages.push_back(std::move(msg));
            continue;
        }
        std::vector<std::string> texts;
        Json images = Json::array();
        for (const auto& b : content.items()) {
            const std::string_view kind = b["type"].string_or("");
            if (kind == "tool_result") {
                const Json& result = b["content"];
                std::string t = result.is_string() ? result.str() : text_of_blocks(result);
                if (b["is_error"].truthy()) t = "Error: " + t;
                r.messages.push_back(Json::object({{"role", "tool"}, {"tool_call_id", b["tool_use_id"]}, {"content", t}}));
            } else if (kind == "text") {
                texts.push_back(std::string(b["text"].string_or("")));
            } else if (kind == "image") {
                const Json& src = b["source"];
                if (src["type"].string_or("") == "base64" && src["data"].truthy() && vision && save) {
                    const std::string_view mt = src["media_type"].truthy() ? src["media_type"].string_or("image/png") : "image/png";
                    if (auto path = save(std::format("data:{};base64,{}", mt, src["data"].string_or("")))) images.push_back(*path);
                }
            }
        }
        if (!texts.empty() || images.size() > 0) {
            std::string joined;
            bool first = true;
            for (const auto& t : texts) {
                if (t.empty()) continue;
                if (!first) joined += "\n";
                joined += t;
                first = false;
            }
            Json msg = Json::object({{"role", "user"}, {"content", joined}});
            if (images.size() > 0) msg.set("images", images);
            r.messages.push_back(std::move(msg));
        }
    }
    const Json& choice = body["tool_choice"].truthy() ? body["tool_choice"] : Json::object();
    if (body["tools"].truthy() && (!choice.is_object() || choice["type"].string_or("") != "none")) {
        Json tools = Json::array();
        for (const auto& t : body["tools"].items()) {
            if (!t.is_object() || !t["name"].truthy() || !t.contains("input_schema")) continue;
            tools.push_back(Json::object({{"type", "function"},
                                          {"function", Json::object({{"name", t["name"]},
                                                                     {"description", t["description"].truthy() ? t["description"] : Json("")},
                                                                     {"parameters", t["input_schema"].truthy() ? t["input_schema"] : Json::object({{"type", "object"}})}})}}));
        }
        if (choice.is_object() && choice["type"].string_or("") == "tool" && choice["name"].truthy()) {
            Json only = Json::array();
            for (const auto& t : tools.items()) {
                if (t["function"]["name"] == choice["name"]) only.push_back(t);
            }
            if (only.size() > 0) tools = std::move(only);
        }
        if (tools.size() > 0) r.tools = std::move(tools);
    }
    Json stops = Json::array();
    for (const auto& s : body["stop_sequences"].items()) {
        if (s.is_string() && !s.str().empty() && stops.size() < kMaxStops) stops.push_back(s);
    }
    r.extra = Json::object({{"reasoning", anthropic_effort(body["thinking"])}, {"stop", stops}});
    for (std::string_view k : {"temperature", "top_p", "top_k", "max_tokens"}) {
        if (body.contains(k) && !body[k].is_null()) r.extra.set(k, body[k]);
    }
    return r;
}

std::int64_t anthropic_count_tokens(const Json& messages, const Json& tools) {
    std::size_t chars = 0;
    for (const auto& m : messages.items()) {
        const Json& c = m["content"];
        chars += c.truthy() ? text::utf8_length(py_str(c)) : 0;
        chars += dumps(m["tool_calls"].truthy() ? m["tool_calls"] : Json(""), true).size() + 8;
    }
    if (tools.truthy()) chars += dumps(tools, true).size();
    return std::max<std::int64_t>(1, static_cast<std::int64_t>(chars / 4));
}

Json anthropic_usage(const app::GenerationStats& s) {
    return Json::object({{"input_tokens", s.prompt_tokens.value_or(0)}, {"output_tokens", s.output_tokens.value_or(0)},
                         {"cache_read_input_tokens", s.cached_tokens.value_or(0)}, {"cache_creation_input_tokens", 0}});
}

Json anthropic_error_body(int status, std::string_view message) {
    std::string_view type = "api_error";
    switch (status) {
    case 400: type = "invalid_request_error"; break;
    case 401: type = "authentication_error"; break;
    case 403: type = "permission_error"; break;
    case 404: type = "not_found_error"; break;
    case 413: type = "request_too_large"; break;
    case 429: type = "rate_limit_error"; break;
    case 503:
    case 529: type = "overloaded_error"; break;
    default: break;
    }
    return Json::object({{"type", "error"}, {"error", Json::object({{"type", type}, {"message", message}})}});
}

std::string anthropic_sse(std::string_view event, const Json& data) {
    return std::format("event: {}\ndata: {}\n\n", event, dumps(data, false));
}

MessageStream::MessageStream(std::string model, bool thinking, std::vector<std::string> stop, std::string id)
    : id_(id.empty() ? new_hex_id("msg_", 24) : std::move(id)), model_(std::move(model)), thinking_(thinking),
      stop_(std::move(stop)) {}

MessageStream::Out MessageStream::start() const {
    Json msg = Json::object({{"id", id_}, {"type", "message"}, {"role", "assistant"}, {"model", model_},
                             {"content", Json::array()}, {"stop_reason", Json()}, {"stop_sequence", Json()},
                             {"usage", anthropic_usage({})}});
    return {{"message_start", Json::object({{"type", "message_start"}, {"message", msg}})},
            {"ping", Json::object({{"type", "ping"}})}};
}

MessageStream::Out MessageStream::close_open() {
    if (open_.empty()) return {};
    open_.clear();
    return {{"content_block_stop", Json::object({{"type", "content_block_stop"},
                                                 {"index", static_cast<std::int64_t>(blocks_.size()) - 1}})}};
}

MessageStream::Out MessageStream::ensure(std::string_view kind) {
    if (open_ == kind) return {};
    Out out = close_open();
    Json block = kind == "text" ? Json::object({{"type", "text"}, {"text", ""}})
                                : Json::object({{"type", "thinking"}, {"thinking", ""}, {"signature", ""}});
    blocks_.push_back(block);
    open_ = std::string(kind);
    out.emplace_back("content_block_start", Json::object({{"type", "content_block_start"},
                                                          {"index", static_cast<std::int64_t>(blocks_.size()) - 1},
                                                          {"content_block", block}}));
    return out;
}

MessageStream::Out MessageStream::text(const std::string& value) {
    if (value.empty()) return {};
    Out out = ensure("text");
    Json& last = blocks_.mutable_items()->back();
    last.set("text", last["text"].str() + value);
    out.emplace_back("content_block_delta", Json::object({{"type", "content_block_delta"},
                                                          {"index", static_cast<std::int64_t>(blocks_.size()) - 1},
                                                          {"delta", Json::object({{"type", "text_delta"}, {"text", value}})}}));
    return out;
}

MessageStream::Out MessageStream::feed(const app::ProviderEvent& ev) {
    using K = app::ProviderEvent::Kind;
    if (stopped_) return {};
    if (ev.kind == K::text) {
        std::string value = ev.text;
        if (!started_) {
            value = py_strip(value, true, false);
            if (value.empty()) return {};
            started_ = true;
        }
        auto [emit, hit] = stop_.feed(value);
        Out out = text(emit);
        if (hit) stopped_ = true;
        return out;
    }
    if (ev.kind == K::reasoning) {
        if (!thinking_ || ev.text.empty()) return {};
        Out out = ensure("thinking");
        Json& last = blocks_.mutable_items()->back();
        last.set("thinking", last["thinking"].str() + ev.text);
        out.emplace_back("content_block_delta", Json::object({{"type", "content_block_delta"},
                                                              {"index", static_cast<std::int64_t>(blocks_.size()) - 1},
                                                              {"delta", Json::object({{"type", "thinking_delta"}, {"thinking", ev.text}})}}));
        return out;
    }
    if (ev.kind == K::tool_call) {
        Out out = text(stop_.flush());
        for (auto& e : close_open()) out.push_back(std::move(e));
        const std::string tid = ev.call_id.empty() ? new_hex_id("toolu_", 24) : ev.call_id;
        Json block = Json::object({{"type", "tool_use"}, {"id", tid}, {"name", ev.call_name}, {"input", Json::object()}});
        const Json args = ev.arguments.is_object() ? ev.arguments : Json::object();
        Json stored = block;
        stored.set("input", args);
        blocks_.push_back(stored);
        ++n_tools_;
        const auto i = static_cast<std::int64_t>(blocks_.size()) - 1;
        out.emplace_back("content_block_start", Json::object({{"type", "content_block_start"}, {"index", i}, {"content_block", block}}));
        out.emplace_back("content_block_delta", Json::object({{"type", "content_block_delta"}, {"index", i},
                                                              {"delta", Json::object({{"type", "input_json_delta"},
                                                                                      {"partial_json", dumps(args, false)}})}}));
        out.emplace_back("content_block_stop", Json::object({{"type", "content_block_stop"}, {"index", i}}));
        return out;
    }
    if (ev.kind == K::done) stats_ = ev.stats;
    return {};
}

std::string MessageStream::stop_reason() const {
    if (stop_.hit()) return "stop_sequence";
    if (n_tools_) return "tool_use";
    return stats_.finish_reason == "length" ? "max_tokens" : "end_turn";
}

MessageStream::Out MessageStream::finish() {
    Out out = stopped_ ? Out{} : text(stop_.flush());
    for (auto& e : close_open()) out.push_back(std::move(e));
    out.emplace_back("message_delta", Json::object({{"type", "message_delta"},
                                                    {"delta", Json::object({{"stop_reason", stop_reason()},
                                                                            {"stop_sequence", stop_.hit() ? Json(*stop_.hit()) : Json()}})},
                                                    {"usage", anthropic_usage(stats_)}}));
    out.emplace_back("message_stop", Json::object({{"type", "message_stop"}}));
    return out;
}

Json MessageStream::message() {
    if (!stopped_) (void)text(stop_.flush());
    open_.clear();
    Json blocks = Json::array();
    for (const auto& b : blocks_.items()) {
        if (b["type"].str() == "text" && b["text"].str().empty()) continue;
        blocks.push_back(b);
    }
    return Json::object({{"id", id_}, {"type", "message"}, {"role", "assistant"}, {"model", model_}, {"content", blocks},
                         {"stop_reason", stop_reason()}, {"stop_sequence", stop_.hit() ? Json(*stop_.hit()) : Json()},
                         {"usage", anthropic_usage(stats_)}});
}

// ------------------------------------------------------------------------------------------------ Ollama
std::string ollama_now_iso() { return clock::format_iso_utc(clock::now_micros(), clock::Timespec::auto_, "Z"); }

Json ollama_images(const Json& raw, bool vision, const SaveImage& save) {
    Json out = Json::array();
    for (const auto& item : raw.items()) {
        if (!vision || !item.is_string() || item.str().empty() || !save) continue;
        std::string_view b64 = item.str();
        if (b64.starts_with("data:")) {
            const auto comma = b64.find(',');
            if (comma == std::string_view::npos) continue;   // Python: IndexError (500); refused quietly here
            b64 = b64.substr(comma + 1);
        }
        std::string head(b64.substr(0, 24));
        while (head.size() % 4 != 0) head += '=';
        std::string_view mime = "image/png";
        if (auto dec = encoding::base64_decode(head, encoding::Padding::required)) {
            const std::vector<std::uint8_t> bytes(dec->begin(), dec->end());
            mime = media::ollama_image_mime(bytes);
        }
        if (auto path = save(std::format("data:{};base64,{}", mime, b64))) out.push_back(*path);
    }
    return out;
}

Result<Json> ollama_chat_messages(const Json& raw, bool vision, const SaveImage& save) {
    if (!raw.is_array()) return fail("invalid", "messages must be a list", 400);
    Json out = Json::array();
    std::vector<std::pair<Json, Json>> pending;   // (id, name)
    std::int64_t n = 0;
    for (const auto& m : raw.items()) {
        const std::string_view role = m["role"].string_or("");
        if (!m.is_object() || !in_list(role, {"system", "user", "assistant", "tool"}))
            return fail("invalid", "each message needs a role: system, user, assistant or tool", 400);
        Json msg = Json::object({{"role", role}, {"content", m["content"].truthy() ? m["content"] : Json("")}});
        if (role == "assistant") {
            if (m["thinking"].truthy()) msg.set("reasoning_content", m["thinking"]);
            Json calls = Json::array();
            for (const auto& c : m["tool_calls"].items()) {
                const Json& fn = c["function"];
                ++n;
                Json cid = c["id"].truthy() ? c["id"] : Json(std::format("call_{}", n));
                calls.push_back(Json::object({{"id", cid}, {"type", "function"},
                                              {"function", Json::object({{"name", fn["name"]},
                                                                         {"arguments", fn["arguments"].truthy() ? fn["arguments"] : Json::object()}})}}));
            }
            if (calls.size() > 0) {
                pending.clear();
                for (const auto& c : calls.items()) pending.emplace_back(c["id"], c["function"]["name"]);
                msg.set("tool_calls", calls);
            }
        } else if (role == "tool") {
            const Json name = m["tool_name"].truthy() ? m["tool_name"] : m["name"];
            std::optional<std::size_t> match;
            if (name.truthy()) {
                for (std::size_t i = 0; i < pending.size(); ++i) {
                    if (pending[i].second == name) {
                        match = i;
                        break;
                    }
                }
            }
            if (!match && !pending.empty()) match = 0;
            Json id = m["tool_call_id"].truthy() ? m["tool_call_id"]
                      : match                    ? pending[*match].first
                                                 : Json(std::format("call_{}", n));
            if (match) pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(*match));
            msg.set("tool_call_id", id);
        } else if (m["images"].truthy()) {
            Json imgs = ollama_images(m["images"], vision, save);
            if (imgs.size() > 0) msg.set("images", imgs);
        }
        out.push_back(std::move(msg));
    }
    return out;
}

OllamaParams ollama_params_of(const Json& body) {
    OllamaParams r;
    const Json& opts = body["options"].is_object() ? body["options"] : Json::object();
    static constexpr std::pair<std::string_view, std::string_view> kMap[] = {
        {"temperature", "temperature"}, {"top_p", "top_p"}, {"top_k", "top_k"}, {"seed", "seed"}, {"min_p", "min_p"},
        {"repeat_penalty", "repeat_penalty"}, {"presence_penalty", "presence_penalty"},
        {"frequency_penalty", "frequency_penalty"}, {"num_predict", "max_tokens"}};
    for (const auto& [src, dst] : kMap) {
        if (opts.contains(src) && !opts[src].is_null()) r.extra.set(dst, opts[src]);
    }
    if (r.extra["max_tokens"].is_int() && r.extra["max_tokens"].int_or(0) < 0) r.extra.erase("max_tokens");
    if (body.contains("think") && !body["think"].is_null()) {
        const Json& t = body["think"];
        std::string v = "high";
        if (t.is_bool()) v = t.bool_or(false) ? "high" : "off";
        else if (t.is_string() && (t.str() == "low" || t.str() == "medium" || t.str() == "max")) v = t.str();
        r.extra.set("reasoning", v);
    }
    const Json& stop = opts["stop"];
    if (stop.is_string()) r.stops.push_back(stop.str());
    else {
        for (const auto& s : stop.items()) {
            if (s.is_string() && !s.str().empty()) r.stops.push_back(s.str());
        }
    }
    if (r.stops.size() > kMaxStops) r.stops.resize(kMaxStops);
    const Json& ctx = opts["num_ctx"];
    if (ctx.is_number() && !ctx.is_bool() && ctx.double_or(0) > 0) {
        const double d = ctx.double_or(0);
        if (d < 9.0e18) r.num_ctx = static_cast<std::int64_t>(d);
    }
    return r;
}

Json ollama_model_details(const Json& e) {
    return Json::object({{"parent_model", ""}, {"format", e["format"].truthy() ? e["format"] : Json("gguf")},
                         {"family", e["family"].truthy() ? e["family"] : Json("")},
                         {"families", e["family"].truthy() ? jarr({e["family"]}) : Json()},
                         {"parameter_size", e["params"].truthy() ? py_str(e["params"]) : std::string()},
                         {"quantization_level", e["quant"].truthy() ? py_str(e["quant"]) : std::string()}});
}

Collector::Collector(std::string model, std::string kind, std::vector<std::string> stop, Now now, Clock clock)
    : model_(std::move(model)), kind_(std::move(kind)), stop_(std::move(stop)),
      now_(now ? std::move(now) : Now(ollama_now_iso)),
      clock_(clock ? std::move(clock) : Clock([] { return clock::now_unix(); })) {
    t0_ = clock_();
}

Json Collector::chunk(const std::string& content, const std::string& thinking, const Json& calls) const {
    auto tool_calls = [](const Json& cs) {
        Json out = Json::array();
        for (const auto& c : cs.items())
            out.push_back(Json::object({{"function", Json::object({{"name", c["name"]},
                                                                   {"arguments", c["arguments"].truthy() ? c["arguments"] : Json::object()}})}}));
        return out;
    };
    if (kind_ == "chat") {
        Json msg = Json::object({{"role", "assistant"}, {"content", content}});
        if (!thinking.empty()) msg.set("thinking", thinking);
        if (calls.size() > 0) msg.set("tool_calls", tool_calls(calls));
        return Json::object({{"model", model_}, {"created_at", now_()}, {"message", msg}, {"done", false}});
    }
    Json out = Json::object({{"model", model_}, {"created_at", now_()}, {"response", content}, {"done", false}});
    if (!thinking.empty()) out.set("thinking", thinking);
    return out;
}

std::vector<Json> Collector::feed(const app::ProviderEvent& ev) {
    using K = app::ProviderEvent::Kind;
    if (stop_.hit()) return {};
    if (ev.kind == K::text) {
        std::string value = ev.text;
        if (!started_) {
            value = py_strip(value, true, false);
            started_ = !value.empty();
        }
        auto [emit, hit] = stop_.feed(value);
        text_ += emit;
        if (emit.empty()) return {};
        return {chunk(emit, "", Json::array())};
    }
    if (ev.kind == K::reasoning && !ev.text.empty()) {
        think_ += ev.text;
        return {chunk("", ev.text, Json::array())};
    }
    if (ev.kind == K::tool_call && kind_ == "chat") {
        Json call = Json::object({{"name", ev.call_name}, {"arguments", ev.arguments.is_object() ? ev.arguments : Json::object()}});
        calls_.push_back(call);
        return {chunk("", "", jarr({call}))};
    }
    if (ev.kind == K::done) stats_ = ev.stats;
    return {};
}

Json Collector::final_fields() const {
    const double elapsed = clock_() - t0_;
    const auto total = static_cast<std::int64_t>(elapsed * 1e9);
    const std::string reason = (calls_.size() > 0 || stop_.hit()) ? "stop" : (stats_.finish_reason == "length" ? "length" : "stop");
    const auto ttft_ns = static_cast<std::int64_t>(stats_.ttft.value_or(0) * 1e9);
    return Json::object({{"done", true}, {"done_reason", reason}, {"total_duration", total}, {"load_duration", 0},
                         {"prompt_eval_count", stats_.prompt_tokens.value_or(0)}, {"prompt_eval_duration", ttft_ns},
                         {"eval_count", stats_.output_tokens.value_or(0)},
                         {"eval_duration", std::max<std::int64_t>(total - ttft_ns, 0)}});
}

Json Collector::finish() {
    const std::string rest = stop_.flush();
    text_ += rest;
    Json last = chunk(rest, "", Json::array());
    for (const auto& [k, v] : final_fields().members()) last.set(k, v);
    return last;
}

Json Collector::whole() {
    Json last = finish();
    if (kind_ == "chat") {
        Json msg = Json::object({{"role", "assistant"}, {"content", text_}});
        if (!think_.empty()) msg.set("thinking", think_);
        if (calls_.size() > 0) {
            Json tc = Json::array();
            for (const auto& c : calls_.items())
                tc.push_back(Json::object({{"function", Json::object({{"name", c["name"]},
                                                                      {"arguments", c["arguments"].truthy() ? c["arguments"] : Json::object()}})}}));
            msg.set("tool_calls", tc);
        }
        last.set("message", msg);
    } else {
        last.set("response", text_);
        if (!think_.empty()) last.set("thinking", think_);
    }
    return last;
}

// ------------------------------------------------------------------------------------------------ Responses
Result<Internal> responses_to_internal(const Json& body, bool vision, const SaveImage& save) {
    if (body["previous_response_id"].truthy())
        return fail("invalid", "previous_response_id is not supported: send the whole conversation in `input`", 400);
    Internal r;
    if (body["instructions"].truthy()) r.messages.push_back(Json::object({{"role", "system"}, {"content", py_str(body["instructions"])}}));
    Json items = body["input"];
    if (items.is_string()) items = jarr({Json::object({{"role", "user"}, {"content", items}})});
    if (!items.is_array() || items.size() == 0) return fail("invalid", "input: a string or a non-empty list is required", 400);
    for (const auto& it : items.items()) {
        if (!it.is_object()) return fail("invalid", "input: each item must be an object", 400);
        const std::string kind = it["type"].truthy() ? py_str(it["type"]) : "message";
        if (kind == "message") {
            const std::string_view role0 = it["role"].string_or("");
            const std::string_view role = in_list(role0, {"system", "developer", "user", "assistant"}) ? role0 : "user";
            std::string text;
            std::vector<std::string> urls;
            const Json& content = it["content"];
            if (content.is_string()) {
                text = content.str();
            } else {
                for (const auto& part : content.items()) {
                    if (!part.is_object()) continue;
                    const std::string_view t = part["type"].string_or("");
                    if (t == "input_text" || t == "output_text" || t == "text") text += part["text"].string_or("");
                    else if (t == "input_image" && part["image_url"].is_string()) urls.push_back(part["image_url"].str());
                }
            }
            Json msg = Json::object({{"role", role == "developer" ? "system" : role}, {"content", text}});
            Json imgs = Json::array();
            for (const auto& u : urls) {
                if (vision && u.starts_with("data:") && save) {
                    if (auto p = save(u)) imgs.push_back(*p);
                }
            }
            if (imgs.size() > 0) msg.set("images", imgs);
            r.messages.push_back(std::move(msg));
        } else if (kind == "function_call") {
            Json args = Json::object();
            const Json& a = it["arguments"];
            const std::string_view text = a.truthy() && a.is_string() ? std::string_view(a.str()) : std::string_view("{}");
            if (auto parsed = Json::parse(text)) args = std::move(*parsed);
            Json call = Json::object({{"id", it["call_id"]}, {"type", "function"},
                                      {"function", Json::object({{"name", it["name"]}, {"arguments", args}})}});
            Json* last = r.messages.size() > 0 ? &r.messages.mutable_items()->back() : nullptr;
            if (last != nullptr && (*last)["role"].str() == "assistant" && !(*last)["content"].truthy() && (*last)["tool_calls"].truthy()) {
                last->find_mutable("tool_calls")->push_back(call);
            } else {
                r.messages.push_back(Json::object({{"role", "assistant"}, {"content", ""}, {"tool_calls", jarr({call})}}));
            }
        } else if (kind == "function_call_output") {
            const Json& out = it["output"];
            r.messages.push_back(Json::object({{"role", "tool"}, {"tool_call_id", it["call_id"]},
                                               {"content", out.is_string() ? out.str() : dumps(out, true)}}));
        }
    }
    Json tools = Json::array();
    for (const auto& t : body["tools"].items()) {
        if (!t.is_object() || t["type"].string_or("") != "function" || !t["name"].truthy()) continue;
        tools.push_back(Json::object({{"type", "function"},
                                      {"function", Json::object({{"name", t["name"]},
                                                                 {"description", t["description"].truthy() ? t["description"] : Json("")},
                                                                 {"parameters", t["parameters"].truthy() ? t["parameters"] : Json::object({{"type", "object"}})}})}}));
    }
    if (body["tool_choice"].is_string() && body["tool_choice"].str() == "none") tools = Json::array();
    if (tools.size() > 0) r.tools = std::move(tools);
    if (body["reasoning"].is_object()) {
        const Json& effort = body["reasoning"]["effort"];
        if (effort.truthy()) r.extra.set("reasoning", responses_effort(effort.is_string() ? effort.str() : py_str(effort)));
    }
    for (const auto& [src, dst] : {std::pair<std::string_view, std::string_view>{"temperature", "temperature"},
                                   {"top_p", "top_p"}, {"max_output_tokens", "max_tokens"}}) {
        if (body.contains(src) && !body[src].is_null()) r.extra.set(dst, body[src]);
    }
    return r;
}

ResponseBuilder::ResponseBuilder(std::string model, std::int64_t created, NewId new_id)
    : model_(std::move(model)), created_(created),
      new_id_(new_id ? std::move(new_id) : NewId([](std::string_view p, std::size_t n) { return new_hex_id(p, n); })) {
    id_ = new_id_("resp_", 24);
}

std::pair<std::string, Json> ResponseBuilder::ev(std::string_view kind, Json data) {
    Json out = Json::object({{"type", kind}, {"sequence_number", seq_}});
    ++seq_;
    for (const auto& [k, v] : data.members()) out.set(k, v);
    return {std::string(kind), std::move(out)};
}

Json ResponseBuilder::response(std::string_view status) const {
    const std::int64_t p = stats_.prompt_tokens.value_or(0), c = stats_.output_tokens.value_or(0);
    const bool incomplete = status == "completed" && stats_.finish_reason == "length";
    const bool progress = status == "in_progress";
    return Json::object({
        {"id", id_}, {"object", "response"}, {"created_at", created_}, {"model", model_},
        {"status", incomplete ? std::string_view("incomplete") : status}, {"error", Json()},
        {"incomplete_details", incomplete ? Json::object({{"reason", "max_output_tokens"}}) : Json()},
        {"output", progress ? Json::array() : output_}, {"parallel_tool_calls", true}, {"tool_choice", "auto"},
        {"tools", Json::array()}, {"text", Json::object({{"format", Json::object({{"type", "text"}})}})},
        {"usage", progress ? Json()
                           : Json::object({{"input_tokens", p}, {"output_tokens", c}, {"total_tokens", p + c},
                                           {"input_tokens_details", Json::object({{"cached_tokens", stats_.cached_tokens.value_or(0)}})},
                                           {"output_tokens_details", Json::object({{"reasoning_tokens", 0}})}})},
    });
}

ResponseBuilder::Out ResponseBuilder::start() {
    Out out;
    out.push_back(ev("response.created", Json::object({{"response", response("in_progress")}})));
    out.push_back(ev("response.in_progress", Json::object({{"response", response("in_progress")}})));
    return out;
}

ResponseBuilder::Out ResponseBuilder::close_msg() {
    if (!msg_) return {};
    const std::size_t i = *msg_;
    Json& m = (*output_.mutable_items())[i];
    const std::string text = m["content"][0]["text"].str();
    m.set("status", "completed");
    const Json item = m;
    const Json item_id = m["id"];
    msg_.reset();
    const auto idx = static_cast<std::int64_t>(i);
    Out out;
    out.push_back(ev("response.output_text.done", Json::object({{"item_id", item_id}, {"output_index", idx},
                                                                 {"content_index", 0}, {"text", text}})));
    out.push_back(ev("response.content_part.done", Json::object({{"item_id", item_id}, {"output_index", idx}, {"content_index", 0},
                                                                  {"part", Json::object({{"type", "output_text"}, {"text", text},
                                                                                         {"annotations", Json::array()}})}})));
    out.push_back(ev("response.output_item.done", Json::object({{"output_index", idx}, {"item", item}})));
    return out;
}

ResponseBuilder::Out ResponseBuilder::feed(const app::ProviderEvent& e) {
    using K = app::ProviderEvent::Kind;
    if (e.kind == K::text) {
        std::string value = e.text;
        if (!started_) value = py_strip(value, true, false);
        if (value.empty()) return {};
        started_ = true;
        Out out;
        if (!msg_) {
            Json msg = Json::object({{"type", "message"}, {"id", new_id_("msg_", 24)}, {"status", "in_progress"},
                                     {"role", "assistant"},
                                     {"content", jarr({Json::object({{"type", "output_text"}, {"text", ""},
                                                                            {"annotations", Json::array()}})})}});
            output_.push_back(msg);
            msg_ = output_.size() - 1;
            const auto i = static_cast<std::int64_t>(*msg_);
            Json added = msg;
            added.set("content", Json::array());
            out.push_back(ev("response.output_item.added", Json::object({{"output_index", i}, {"item", added}})));
            out.push_back(ev("response.content_part.added", Json::object({{"item_id", msg["id"]}, {"output_index", i}, {"content_index", 0},
                                                                           {"part", Json::object({{"type", "output_text"}, {"text", ""},
                                                                                                  {"annotations", Json::array()}})}})));
        }
        Json& m = (*output_.mutable_items())[*msg_];
        Json& part = (*m.find_mutable("content")->mutable_items())[0];
        part.set("text", part["text"].str() + value);
        out.push_back(ev("response.output_text.delta", Json::object({{"item_id", m["id"]}, {"output_index", static_cast<std::int64_t>(*msg_)},
                                                                      {"content_index", 0}, {"delta", value}})));
        return out;
    }
    if (e.kind == K::tool_call) {
        Out out = close_msg();
        const std::string args = dumps(e.arguments.is_object() ? e.arguments : Json::object(), false);
        Json item = Json::object({{"type", "function_call"}, {"id", new_id_("fc_", 24)},
                                  {"call_id", e.call_id.empty() ? new_id_("call_", 16) : e.call_id}, {"name", e.call_name},
                                  {"arguments", args}, {"status", "completed"}});
        output_.push_back(item);
        const auto i = static_cast<std::int64_t>(output_.size()) - 1;
        Json added = item;
        added.set("arguments", "");
        added.set("status", "in_progress");
        out.push_back(ev("response.output_item.added", Json::object({{"output_index", i}, {"item", added}})));
        out.push_back(ev("response.function_call_arguments.delta", Json::object({{"item_id", item["id"]}, {"output_index", i}, {"delta", args}})));
        out.push_back(ev("response.function_call_arguments.done", Json::object({{"item_id", item["id"]}, {"output_index", i}, {"arguments", args}})));
        out.push_back(ev("response.output_item.done", Json::object({{"output_index", i}, {"item", item}})));
        return out;
    }
    if (e.kind == K::done) stats_ = e.stats;
    return {};
}

ResponseBuilder::Out ResponseBuilder::finish() {
    Out out = close_msg();
    out.push_back(ev("response.completed", Json::object({{"response", response()}})));
    return out;
}

// ------------------------------------------------------------------------------------------------ media
std::vector<std::string> split_sentences(std::string_view text_in, std::size_t limit) {
    const std::u32string t = to_u32(text_in);
    auto punct = [](char32_t c) { return c == U'.' || c == U'!' || c == U'?' || c == U';' || c == U':'; };
    std::vector<std::u32string> raw;
    std::size_t start = 0, i = 0;
    while (i < t.size()) {
        std::size_t end = i;
        if (i > 0 && punct(t[i - 1]) && py_space(t[i])) {
            while (end < t.size() && py_space(t[end])) ++end;
        } else if (t[i] == U'\n' && i + 1 < t.size() && t[i + 1] == U'\n') {
            while (end < t.size() && t[end] == U'\n') ++end;
        }
        if (end > i) {
            raw.push_back(t.substr(start, i - start));
            start = i = end;
        } else {
            ++i;
        }
    }
    raw.push_back(t.substr(start));
    auto strip = [](std::u32string s) {
        std::size_t b = 0, e = s.size();
        while (b < e && py_space(s[b])) ++b;
        while (e > b && py_space(s[e - 1])) --e;
        return s.substr(b, e - b);
    };
    std::vector<std::u32string> out;
    for (auto& r : raw) {
        std::u32string p = strip(r);
        if (p.empty()) continue;
        while (p.size() > limit) {
            std::size_t cut = std::u32string::npos;
            if (limit > 0) {
                const auto pos = std::u32string_view(p).substr(0, limit).rfind(U' ');
                cut = pos;
            }
            cut = (cut != std::u32string::npos && cut > limit / 2) ? cut : limit;
            out.push_back(strip(p.substr(0, cut)));
            p = strip(p.substr(cut));
        }
        if (!out.empty() && out.back().size() + p.size() + 1 <= limit / 2) {
            out.back() += U' ';
            out.back() += p;
        } else if (!p.empty()) {
            out.push_back(p);
        }
    }
    std::vector<std::string> result;
    result.reserve(out.size());
    for (const auto& s : out) result.push_back(from_u32(s));
    return result;
}

std::string subtitles(const Json& segments, std::string_view fmt) {
    auto ts = [&](const Json& v) {
        double t = v.truthy() && v.is_number() ? v.double_or(0) : 0.0;
        t = std::max(0.0, t);
        const auto h = static_cast<std::int64_t>(std::floor(t / 3600));
        const auto m = static_cast<std::int64_t>(std::floor(std::fmod(t, 3600) / 60));
        const double s = std::fmod(t, 60);
        const auto si = static_cast<std::int64_t>(s);
        const auto ms = static_cast<std::int64_t>(std::nearbyint((s - static_cast<double>(si)) * 1000));
        return std::format("{:02d}:{:02d}:{:02d}{}{:03d}", h, m, si, fmt == "vtt" ? "." : ",", ms);
    };
    std::vector<std::string> lines;
    if (fmt == "vtt") lines = {"WEBVTT", ""};
    std::int64_t n = 0;
    for (const auto& s : segments.items()) {
        ++n;
        if (fmt == "srt") lines.push_back(std::to_string(n));
        lines.push_back(std::format("{} --> {}", ts(s["start"]), ts(s["end"])));
        lines.push_back(py_strip(s["text"].truthy() ? py_str(s["text"]) : std::string(), true, true));
        lines.emplace_back();
    }
    return text::join(lines, "\n");
}

std::string safe_user(std::string_view user) {
    const std::string u = user.empty() ? std::string("owner") : std::string(user);
    const bool ok = !u.empty() && u.size() <= 80 && u != "." && u != ".." &&
                    std::ranges::all_of(u, [](char c) {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
                    });
    if (ok) return u;
    return "u-" + crypto::sha256_hex(u).substr(0, 24);
}

std::string_view media_type(std::string_view ext) noexcept {
    if (ext == "png") return "image/png";
    if (ext == "jpg") return "image/jpeg";
    if (ext == "webp") return "image/webp";
    if (ext == "wav") return "audio/wav";
    if (ext == "mp3") return "audio/mpeg";
    if (ext == "webm") return "video/webm";
    return "";
}

bool valid_file_id(std::string_view fid) noexcept {
    if (fid.size() < 16 || fid.size() > 64) return false;
    return std::ranges::all_of(fid, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

std::int64_t stt_tokens(double seconds) noexcept {
    if (!(seconds > 0)) return 0;
    const double t = std::ceil(seconds * static_cast<double>(kSttTokensPerSecond));
    return t >= 9.0e18 ? std::numeric_limits<std::int64_t>::max() : static_cast<std::int64_t>(t);
}

}   // namespace shapes
}   // namespace astrala::feat_apicompat
