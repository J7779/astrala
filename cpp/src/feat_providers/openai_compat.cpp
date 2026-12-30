// Ports astrala/providers/openai_compat.py (normalize_base, to_openai_messages, build_payload, request_options,
// _sampling_payload, _reduced, chat_stream, _error_text, ollama_payload, ollama_stream, OpenAICompatProvider) and
// astrala/store.py file_to_data_url.
#include "astrala/feat_providers/openai_compat.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <format>
#include <map>

#include "astrala/base/clock.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_providers/modelinfo.hpp"
#include "astrala/feat_providers/parser.hpp"
#include "astrala/netclient/jsonhttp.hpp"
#include "astrala/netclient/sse.hpp"
#include "internal.hpp"

namespace astrala::feat_providers {

using app::ProviderEvent;
using netclient::Header;

namespace {

constexpr std::array<std::string_view, 5> kStandardSampling{"temperature", "top_p", "presence_penalty", "frequency_penalty", "seed"};
constexpr std::array<std::string_view, 3> kExtendedSampling{"top_k", "min_p", "repeat_penalty"};
constexpr std::array<std::string_view, 13> kReducedKeep{"model", "messages", "stream", "tools", "temperature", "top_p",
                                                        "max_tokens", "options", "keep_alive", "seed", "stop",
                                                        "response_format", "grammar"};

bool present(const Json& params, std::string_view key) {   // params.get(key) is not None
    const Json* v = params.find(key);
    return v != nullptr && !v->is_null();
}
bool truthy(const Json& params, std::string_view key) {
    const Json* v = params.find(key);
    return v != nullptr && v->truthy();
}
std::int64_t as_int(const Json& v) {   // int(x) for numbers and numeric strings
    if (v.is_number()) return v.is_int() ? v.int_or(0) : static_cast<std::int64_t>(std::trunc(v.double_or(0)));
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_string()) {
        std::int64_t n = 0;
        const auto& s = v.str();
        const auto* b = s.data();
        if (std::from_chars(b, b + s.size(), n).ec == std::errc()) return n;
    }
    return 0;
}
Json string_list(const Json& v) {   // list(params["stop"])
    if (v.is_array()) return v;
    if (v.is_string()) {   // list("ab") in Python is ["a", "b"]; keep the whole string, which is what was meant
        Json a = Json::array();
        a.push_back(v);
        return a;
    }
    return Json::array();
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

}   // namespace

double round_to(double x, int digits) {
    const double f = std::pow(10.0, digits);
    const double r = std::nearbyint(x * f) / f;   // round-half-even on the scaled value, as Python's round()
    return r;
}

// ---------------------------------------------------------------------------------------------- endpoint policy

Result<netclient::Policy> endpoint_policy(std::string_view base_url) {
    auto u = parse_url(base_url);
    if (!u || (u->scheme != "http" && u->scheme != "https") || u->host.empty() || u->has_userinfo)
        return fail("invalid", "Enter a full http(s) URL, e.g. http://127.0.0.1:8000", 400);
    const std::uint16_t port = u->port.value_or(u->scheme == "https" ? 443 : 80);
    const std::string host = u->host_is_ipv6 ? "[" + u->host + "]" : u->host;
    auto origin = netclient::parse_origin(std::format("{}://{}:{}", u->scheme, host, port));
    if (!origin) return fail("invalid", "Enter a full http(s) URL, e.g. http://127.0.0.1:8000", 400);
    netclient::Policy p = netclient::Policy::public_only();
    p.trusted_origins.push_back(*origin);
    if (std::ranges::find(p.allowed_ports, port) == p.allowed_ports.end()) p.allowed_ports.push_back(port);
    p.allowed_methods = {"GET", "POST"};
    return p;
}

Result<std::shared_ptr<const netclient::Client>> endpoint_client(std::string_view base_url, netclient::ClientOptions options) {
    auto p = endpoint_policy(base_url);
    if (!p) return std::unexpected(p.error());
    if (options.user_agent == netclient::kDefaultUserAgent) options.user_agent = "Astrala/3";
    return std::shared_ptr<const netclient::Client>(std::make_shared<netclient::Client>(std::move(*p), std::move(options)));
}

// ---------------------------------------------------------------------------------------------- payloads

std::string normalize_base(std::string_view url_in) {
    std::string url(text_strip(url_in));
    while (!url.empty() && url.back() == '/') url.pop_back();
    for (const std::string_view suffix : {"/v1/chat/completions", "/chat/completions", "/v1"}) {
        if (url.size() >= suffix.size() && std::string_view(url).substr(url.size() - suffix.size()) == suffix)
            url.resize(url.size() - suffix.size());
    }
    while (!url.empty() && url.back() == '/') url.pop_back();
    return url;
}

std::optional<std::string> file_to_data_url(std::string_view path) {
    const std::filesystem::path p{std::string(path)};
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec)) return std::nullopt;
    std::string ext = p.extension().string();
    if (!ext.empty()) ext.erase(0, 1);
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static const std::map<std::string, std::string, std::less<>> kMime{
        {"jpg", "jpeg"}, {"jpeg", "jpeg"}, {"png", "png"}, {"webp", "webp"}, {"gif", "gif"}};
    const auto it = kMime.find(ext);
    if (it == kMime.end()) return std::nullopt;
    auto bytes = read_file(p, kMaxImageBytes);
    if (!bytes) return std::nullopt;
    return std::format("data:image/{};base64,{}", it->second, base64_encode(*bytes));
}

namespace {
std::mutex g_media_mu;
std::string g_media_root;   // guarded by g_media_mu

bool b64_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
}
}   // namespace

void set_media_root(std::string path) {
    std::lock_guard lock(g_media_mu);
    g_media_root = std::move(path);
}

std::string media_root() {
    std::lock_guard lock(g_media_mu);
    return g_media_root;
}

std::optional<Json> audio_part(std::string_view item, std::string_view root) {
    for (const auto [prefix, format] : {std::pair<std::string_view, std::string_view>{"data:audio/wav;base64,", "wav"},
                                        {"data:audio/x-wav;base64,", "wav"}, {"data:audio/mpeg;base64,", "mp3"},
                                        {"data:audio/mp3;base64,", "mp3"}}) {
        if (!item.starts_with(prefix)) continue;
        const std::string_view data = item.substr(prefix.size());
        if (data.empty() || !std::ranges::all_of(data, b64_char)) return std::nullopt;
        if (data.size() / 4 * 3 > kMaxAudioPartBytes) return std::nullopt;
        return Json::object({{"type", "input_audio"}, {"input_audio", Json::object({{"data", std::string(data)}, {"format", std::string(format)}})}});
    }
    if (root.empty() || item.empty()) return std::nullopt;
    std::error_code ec;
    const auto base = std::filesystem::weakly_canonical(std::filesystem::path(root), ec);
    if (ec) return std::nullopt;
    const auto p = std::filesystem::weakly_canonical(std::filesystem::path(item), ec);
    if (ec) return std::nullopt;
    const auto rel = p.lexically_relative(base);
    if (rel.empty() || rel.native().starts_with(std::filesystem::path("..").native()) || rel.is_absolute()) return std::nullopt;   // Path.is_relative_to
    std::string ext = std::filesystem::path(item).extension().string();
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if ((ext != ".wav" && ext != ".mp3") || !std::filesystem::is_regular_file(p, ec)) return std::nullopt;
    auto bytes = read_file(p, kMaxAudioPartBytes);
    if (!bytes) return std::nullopt;
    return Json::object({{"type", "input_audio"}, {"input_audio", Json::object({{"data", base64_encode(*bytes)}, {"format", ext.substr(1)}})}});
}

Json to_openai_messages(const Json& messages, bool vision, bool keep_reasoning) {
    return to_openai_messages(messages, vision, keep_reasoning, std::string_view());
}

Json to_openai_messages(const Json& messages, bool vision, bool keep_reasoning, std::string_view media_root_in) {
    const std::string root = media_root_in.empty() ? media_root() : std::string(media_root_in);
    Json out = Json::array();
    for (const auto& m : messages.items()) {
        const Json& role = m["role"];
        Json msg = Json::object({{"role", role}});
        const bool user = role.is_string() && role.str() == "user";
        if (user && ((m["images"].truthy() && vision) || m["audio"].truthy())) {
            Json parts = Json::array();
            const Json images = vision ? m["images"] : Json::array();
            for (const auto& path : images.items()) {
                if (!path.is_string()) continue;
                std::optional<std::string> url;
                if (path.str().starts_with("data:")) url = path.str();
                else url = file_to_data_url(path.str());
                if (url) parts.push_back(Json::object({{"type", "image_url"}, {"image_url", Json::object({{"url", *url}})}}));
            }
            for (const auto& a : m["audio"].items()) {   // audioin: set only for models that hear audio
                if (auto part = audio_part(a.is_string() ? std::string_view(a.str()) : std::string_view(), root)) parts.push_back(std::move(*part));
            }
            const Json& c = m["content"];
            parts.push_back(Json::object({{"type", "text"}, {"text", c.truthy() ? c : Json("")}}));
            msg.set("content", std::move(parts));
        } else {
            const Json& c = m["content"];
            msg.set("content", c.truthy() ? c : Json(""));
        }
        if (role.is_string() && role.str() == "assistant") {
            if (m["tool_calls"].truthy()) {
                Json calls = Json::array();
                for (const auto& c : m["tool_calls"].items()) {
                    const Json& fn = c["function"];
                    const Json& args = fn["arguments"];
                    calls.push_back(Json::object(
                        {{"id", c["id"]}, {"type", "function"},
                         {"function", Json::object({{"name", fn["name"]},
                                                    {"arguments", python_json_dumps(args.truthy() ? args : Json::object(),
                                                                                    {.ensure_ascii = false})}})}}));
                }
                msg.set("tool_calls", std::move(calls));
            }
            if (keep_reasoning && m["reasoning_content"].truthy()) msg.set("reasoning_content", m["reasoning_content"]);
        }
        if (role.is_string() && role.str() == "tool") msg.set("tool_call_id", m["tool_call_id"]);
        out.push_back(std::move(msg));
    }
    return out;
}

namespace {

Json sampling_payload(std::string_view kind, std::string_view model, const Json& messages, const Json& tools, const Json& params) {
    Json payload = Json::object({{"model", std::string(model)}, {"messages", messages}, {"stream", true},
                                 {"stream_options", Json::object({{"include_usage", true}})}});
    if (tools.truthy()) payload.set("tools", tools);
    for (const auto key : kStandardSampling)
        if (present(params, key)) payload.set(key, params[key]);
    if (kind != "custom")
        for (const auto key : kExtendedSampling)
            if (present(params, key)) payload.set(key, params[key]);
    if (truthy(params, "max_tokens")) payload.set("max_tokens", static_cast<long long>(as_int(params["max_tokens"])));
    const std::string reasoning = truthy(params, "reasoning") && params["reasoning"].is_string() ? params["reasoning"].str() : "high";
    const Json& plan = params["reasoning_plan"];
    if (kind == "llamacpp") payload.set("timings_per_token", true);
    if (kind == "lmstudio" && present(params, "keep_alive") && params["keep_alive"].double_or(-1) >= 0)
        payload.set("ttl", static_cast<long long>(std::max<std::int64_t>(1, as_int(params["keep_alive"]))));
    if (plan.is_object()) {
        Json kwargs = params["template_kwargs"].is_object() ? params["template_kwargs"] : Json::object();
        if (plan["send"].truthy()) {
            if (present(plan, "enable_thinking")) kwargs.set("enable_thinking", plan["enable_thinking"].truthy());
            if (plan["reasoning_effort"].truthy()) payload.set("reasoning_effort", plan["reasoning_effort"]);
        }
        if (kwargs.size() > 0 && kind != "ollama") payload.set("chat_template_kwargs", std::move(kwargs));
        return payload;
    }
    if (kind == "llamacpp") {
        Json kwargs = params["template_kwargs"].is_object() ? params["template_kwargs"] : Json::object();
        kwargs.set("enable_thinking", reasoning != "off");
        payload.set("chat_template_kwargs", std::move(kwargs));
        // Nothing is known about the template: "max" goes out as "xhigh", as it did before it was a setting.
        if (reasoning != "off") payload.set("reasoning_effort", reasoning == "max" ? "xhigh" : reasoning);
    } else if (kind == "ollama") {
        payload.set("reasoning_effort", reasoning == "off" ? "none" : (reasoning == "low" || reasoning == "medium" ? reasoning : "high"));
    } else if (reasoning == "off") {
        payload.set("chat_template_kwargs", Json::object({{"enable_thinking", false}}));
    } else {
        payload.set("reasoning_effort", reasoning == "low" || reasoning == "medium" ? reasoning : "high");
    }
    return payload;
}

}   // namespace

void request_options(std::string_view kind, Json& payload, const Json& params) {
    if (truthy(params, "stop")) payload.set("stop", string_list(params["stop"]));
    const Json& rf_in = params["response_format"];
    if (rf_in.is_object()) {
        Json rf = rf_in;
        if (kind == "lmstudio" && rf["type"].is_string() && rf["type"].str() == "json_object")
            rf = Json::object({{"type", "json_schema"},
                               {"json_schema", Json::object({{"name", "json"}, {"schema", Json::object({{"type", "object"}})}})}});
        payload.set("response_format", std::move(rf));
    }
    if (kind == "llamacpp" && truthy(params, "grammar")) {
        const Json& g = params["grammar"];
        payload.set("grammar", g.is_string() ? g.str() : g.dump());
        payload.erase("response_format");
    }
    if (kind == "llamacpp" && truthy(params, "continue_final")) {
        Json kw = payload["chat_template_kwargs"].is_object() ? payload["chat_template_kwargs"] : Json::object();
        kw.set("enable_thinking", false);
        payload.set("chat_template_kwargs", std::move(kw));
        payload.erase("reasoning_effort");
    }
}

Json build_payload(std::string_view kind, std::string_view model, const Json& messages, const Json& tools, const Json& params) {
    Json payload = sampling_payload(kind, model, messages, tools, params);
    request_options(kind, payload, params);
    return payload;
}

Json reduced_payload(const Json& payload) {
    Json out = Json::object();
    for (const auto& [k, v] : payload.members())
        if (std::ranges::find(kReducedKeep, std::string_view(k)) != kReducedKeep.end()) out.set(k, v);
    return out;
}

Json ollama_payload(std::string_view model, const Json& messages, const Json& tools, const Json& params) {
    Json msgs = Json::array();
    for (const auto& m : messages.items()) {
        const Json& role = m["role"];
        const std::string r = role.is_string() ? role.str() : (m.contains("role") ? role.dump() : "user");
        Json msg = Json::object({{"role", m.contains("role") ? role : Json("user")},
                                 {"content", m["content"].truthy() ? m["content"] : Json("")}});
        if (r == "user" && m["images"].truthy()) {
            Json images = Json::array();
            for (const auto& path : m["images"].items()) {
                if (!path.is_string()) continue;
                if (auto url = file_to_data_url(path.str())) {
                    const auto comma = url->find(',');
                    images.push_back(url->substr(comma + 1));
                }
            }
            if (images.size() > 0) msg.set("images", std::move(images));
        }
        if (r == "assistant" && m["tool_calls"].truthy()) {
            Json calls = Json::array();
            for (const auto& c : m["tool_calls"].items()) {
                const Json& fn = c["function"];
                calls.push_back(Json::object({{"function", Json::object({{"name", fn["name"]},
                                                                         {"arguments", fn["arguments"].truthy() ? fn["arguments"] : Json::object()}})}}));
            }
            msg.set("tool_calls", std::move(calls));
        }
        if (r == "tool") msg.set("tool_call_id", m["tool_call_id"]);
        msgs.push_back(std::move(msg));
    }
    Json options = Json::object();
    for (const std::string_view k : {"temperature", "top_p", "top_k", "min_p", "repeat_penalty", "presence_penalty",
                                     "frequency_penalty", "seed"})
        if (present(params, k)) options.set(k, params[k]);
    if (truthy(params, "max_tokens")) options.set("num_predict", static_cast<long long>(as_int(params["max_tokens"])));
    if (truthy(params, "context")) options.set("num_ctx", static_cast<long long>(as_int(params["context"])));
    if (truthy(params, "stop")) options.set("stop", string_list(params["stop"]));
    Json payload = Json::object({{"model", std::string(model)}, {"messages", std::move(msgs)}, {"stream", true},
                                 {"options", std::move(options)}});
    const Json& rf = params["response_format"];
    if (rf.is_object()) {
        const bool js = rf["type"].is_string() && rf["type"].str() == "json_schema";
        const Json& schema = js ? rf["json_schema"]["schema"] : Json();
        payload.set("format", schema.is_object() ? schema : Json("json"));
    }
    if (tools.truthy()) payload.set("tools", tools);
    if (present(params, "keep_alive")) payload.set("keep_alive", static_cast<long long>(as_int(params["keep_alive"])));
    const Json& plan = params["reasoning_plan"];
    if (plan.is_object() && plan["send"].truthy()) {
        if (plan["reasoning_effort"].truthy()) payload.set("think", plan["reasoning_effort"]);
        else if (present(plan, "enable_thinking")) payload.set("think", plan["enable_thinking"].truthy());
    }
    if (truthy(params, "continue_final") && payload.contains("think")) payload.set("think", false);
    return payload;
}

// ---------------------------------------------------------------------------------------------- streaming

namespace {

// Python exception class names for the failure, as the messages show them.
std::string exc_name(const Error& e, bool after_head) {
    if (e.code == "timeout") return after_head ? "ReadTimeout" : "ConnectTimeout";
    if (e.code == "stalled") return "ReadTimeout";
    if (e.code == "blocked") return "Blocked";
    if (e.code == "limit") return "LimitExceeded";
    if (after_head) return e.message.find("could not be read") != std::string::npos ? "RemoteProtocolError" : "ReadError";
    return "ConnectError";
}

bool is_connect_error(const Error& e) {
    return e.code == "io" && e.message.find("could not be reached") != std::string::npos;
}

// Shared state of one streamed reply (the counters chat_stream keeps).
struct Run {
    const app::ProviderSink& sink;
    std::stop_token stop;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    std::optional<std::chrono::steady_clock::time_point> first;
    std::optional<std::chrono::steady_clock::time_point> last_progress;
    std::int64_t n_out = 0;
    bool consumer_gone = false;
    std::size_t bytes = 0;

    void mark() {
        if (!first) first = std::chrono::steady_clock::now();
    }
    // Pushes one event; false once the consumer is gone.
    bool emit(const ProviderEvent& ev) {
        if (consumer_gone) return false;
        if (!sink(ev)) consumer_gone = true;
        return !consumer_gone;
    }
    bool progress_due() {
        const auto now = std::chrono::steady_clock::now();
        if (!first) return false;
        if (last_progress && std::chrono::duration<double>(now - *last_progress).count() <= kProgressInterval) return false;
        last_progress = now;
        return true;
    }
    [[nodiscard]] bool stopped() const { return consumer_gone || stop.stop_requested(); }
};

void emit_error(Run& run, std::string message) {
    ProviderEvent ev;
    ev.kind = ProviderEvent::Kind::error;
    ev.text = std::move(message);
    (void)run.emit(ev);   // the last event: delivered even if the consumer said stop earlier
}

void emit_cancelled(Run& run) {
    ProviderEvent ev;
    ev.kind = ProviderEvent::Kind::done;
    ev.stats.cancelled = true;
    ev.stats.finish_reason = "cancelled";
    ev.stats.output_tokens = run.n_out;
    ev.stats.elapsed = round_to(seconds_since(run.t0), 2);
    if (run.first) ev.stats.ttft = round_to(std::chrono::duration<double>(*run.first - run.t0).count(), 3);
    run.consumer_gone = false;
    (void)run.emit(ev);
}

netclient::Limits stream_limits(const StreamConfig& c) {
    netclient::Limits l;
    l.follow_redirects = false;
    l.max_redirects = 0;
    l.connect_timeout = c.connect_timeout;
    l.total_timeout = std::chrono::milliseconds{0};
    l.stall = {kStreamStallMinBytes, c.stall_window};
    return l;
}

// One POST attempt: head status and either the error body (status >= 300) or every body chunk to on_chunk.
struct Attempt {
    int status = 0;
    std::string error_body;
    bool head = false;
    std::optional<Error> transport;   // transport failure (none when the handler stopped it)
    std::optional<std::string> abort; // our own reason to stop (size, line limit)
};

Attempt post_stream(const StreamConfig& cfg, std::string_view url, const std::vector<Header>& headers, const Json& body,
                    Run& run, const std::function<bool(std::string_view)>& on_chunk) {
    Attempt a;
    netclient::Request req;
    req.method = "POST";
    req.url = std::string(url);
    req.headers = headers;
    req.headers.push_back({"Content-Type", "application/json"});
    req.body = body.dump();
    netclient::StreamHandlers h;
    h.on_head = [&](const netclient::ResponseHead& head) {
        a.head = true;
        a.status = head.status;
        return true;
    };
    h.on_data = [&](std::span<const char> chunk) {
        if (run.stop.stop_requested()) return false;
        const std::string_view piece(chunk.data(), chunk.size());
        if (a.status >= 300) {
            if (a.error_body.size() < kMaxErrorBody) a.error_body.append(piece.substr(0, kMaxErrorBody - a.error_body.size()));
            return true;
        }
        run.bytes += piece.size();
        if (run.bytes > cfg.max_bytes) {
            a.abort = std::format("The model server sent more than {} MB in one reply.", cfg.max_bytes / (1024 * 1024));
            return false;
        }
        return on_chunk(piece);
    };
    if (!cfg.client) {
        a.transport = Error{"invalid", "The model server's URL is not usable.", 400};
        return a;
    }
    auto r = cfg.client->stream(req, stream_limits(cfg), h, run.stop);
    if (!r) a.transport = r.error();
    return a;
}

}   // namespace

void chat_stream(const StreamConfig& config, std::string_view url, const std::vector<Header>& headers, const Json& payload,
                 const Json& tools, const app::ProviderSink& sink, std::stop_token stop) {
    Run run{.sink = sink, .stop = stop, .t0 = std::chrono::steady_clock::now(), .first = std::nullopt, .last_progress = std::nullopt, .n_out = 0, .consumer_gone = false, .bytes = 0};
    TagParser tags(tools);
    struct Call {
        std::string id, name;
        Json arguments = Json("");
    };
    std::map<std::int64_t, Call> calls;
    Json usage = Json::object(), timings = Json::object();
    std::string finish;
    bool saw_any = false;
    std::optional<std::string> fatal;   // a stream-level error event (chunk "error")

    auto on_line = [&](std::string_view raw) -> bool {
        const std::string data = repair_utf8(raw);
        auto parsed = Json::parse(data);
        if (!parsed || !parsed->is_object()) return true;   // json.loads failure: skipped (a non-object: .get fails)
        const Json& chunk = *parsed;
        if (chunk["error"].truthy()) {
            const Json& err = chunk["error"];
            fatal = err.is_object() ? (err["message"].is_string() ? err["message"].str() : err["message"].dump())
                                    : (err.is_string() ? err.str() : err.dump());
            return false;
        }
        if (chunk["usage"].truthy()) usage = chunk["usage"];
        if (chunk["timings"].truthy()) timings = chunk["timings"];
        for (const auto& choice : chunk["choices"].items()) {
            const Json& delta = choice["delta"].is_object() ? choice["delta"] : Json::object();
            const Json& rc = delta["reasoning_content"].truthy() ? delta["reasoning_content"] : delta["reasoning"];
            if (rc.is_string() && !rc.str().empty()) {
                run.mark();
                ++run.n_out;
                ProviderEvent ev;
                ev.kind = ProviderEvent::Kind::reasoning;
                ev.text = rc.str();
                if (!run.emit(ev)) return false;
            }
            const Json& content = delta["content"];
            if (content.is_string() && !content.str().empty()) {
                run.mark();
                ++run.n_out;
                for (const auto& ev : tags.feed(content.str()))
                    if (!run.emit(ev)) return false;
            }
            for (const auto& tc : delta["tool_calls"].items()) {
                run.mark();
                const std::int64_t idx = tc.contains("index") && tc["index"].is_int()
                                             ? tc["index"].int_or(0)
                                             : (calls.empty() ? 0 : static_cast<std::int64_t>(calls.size()) - 1);
                Call& slot = calls[idx];
                if (tc["id"].truthy() && tc["id"].is_string()) slot.id = tc["id"].str();
                const Json& fn = tc["function"];
                if (fn["name"].truthy() && fn["name"].is_string() && slot.name.empty()) slot.name = fn["name"].str();
                const Json& args = fn["arguments"];
                if (args.is_object()) slot.arguments = args;
                else if (args.truthy() && args.is_string()) {
                    std::string acc = slot.arguments.is_string() ? slot.arguments.str() : std::string();
                    if (acc.size() + args.str().size() > kMaxTagBuffer) {
                        fatal = "The model server sent tool-call arguments larger than 4 MB.";
                        return false;
                    }
                    slot.arguments = Json(acc + args.str());
                }
            }
            if (choice["finish_reason"].truthy() && choice["finish_reason"].is_string()) finish = choice["finish_reason"].str();
        }
        saw_any = true;
        if (run.progress_due()) {
            const double el = std::max(std::chrono::duration<double>(std::chrono::steady_clock::now() - *run.first).count(), 1e-6);
            const std::int64_t tokens = timings["predicted_n"].truthy() ? timings["predicted_n"].int_or(run.n_out) : run.n_out;
            const double tps = timings["predicted_per_second"].truthy() ? timings["predicted_per_second"].double_or(0)
                                                                         : (run.n_out > 1 ? static_cast<double>(run.n_out) / el : 0.0);
            ProviderEvent ev;
            ev.kind = ProviderEvent::Kind::progress;
            ev.tokens = tokens;
            ev.tps = round_to(tps, 1);
            if (!run.emit(ev)) return false;
        }
        return true;
    };

    Json attempt = payload;
    bool reduced = false;
    for (int tries = 0; tries < 2; ++tries) {
        netclient::SseDataLines sse;
        std::optional<std::string> line_error;
        auto on_chunk = [&](std::string_view piece) {
            auto r = sse.feed(piece, on_line);
            if (!r) {
                line_error = "The model server sent a line longer than 4 MB.";
                return false;
            }
            return *r;
        };
        Attempt a = post_stream(config, url, headers, attempt, run, on_chunk);
        if (run.stop.stop_requested() || run.consumer_gone) return emit_cancelled(run);
        if (a.transport && !a.head) {
            if (is_connect_error(*a.transport)) return emit_error(run, "Could not connect to the model server. Is it running?");
            return emit_error(run, std::format("{}: {}", exc_name(*a.transport, false), a.transport->message));
        }
        if (a.status >= 300) {
            if ((a.status == 400 || a.status == 422) && tries == 0 && !reduced) {
                attempt = reduced_payload(payload);
                reduced = true;
                continue;
            }
            if (a.status < 400) return emit_error(run, std::format("{} from the model server: redirects are not followed.", a.status));
            return emit_error(run, std::format("{} from the model server: {}", a.status, netclient::error_text(repair_utf8(a.error_body))));
        }
        if (fatal) return emit_error(run, *fatal);
        if (line_error) return emit_error(run, *line_error);
        if (a.abort) return emit_error(run, *a.abort);
        if (a.transport) {
            if (saw_any) return emit_error(run, std::format("The model server dropped the connection ({}).", exc_name(*a.transport, true)));
            return emit_error(run, std::format("{}: {}", exc_name(*a.transport, true), a.transport->message));
        }
        if (!sse.done()) {
            if (auto fin = sse.finish(on_line); !fin) return emit_error(run, "The model server sent a line longer than 4 MB.");
            if (fatal) return emit_error(run, *fatal);
            if (run.stopped()) return emit_cancelled(run);
        }
        break;
    }
    for (const auto& ev : tags.flush())
        if (!run.emit(ev)) return emit_cancelled(run);
    for (auto& [idx, c] : calls) {
        if (c.name.empty()) continue;
        ProviderEvent ev;
        ev.kind = ProviderEvent::Kind::tool_call;
        ev.call_id = c.id.empty() ? app::new_call_id() : c.id;
        ev.call_name = c.name;
        ev.arguments = app::parse_arguments(c.arguments);
        if (!run.emit(ev)) return emit_cancelled(run);
    }
    const auto end = std::chrono::steady_clock::now();
    ProviderEvent done;
    done.kind = ProviderEvent::Kind::done;
    auto& s = done.stats;
    std::int64_t out_tokens = usage["completion_tokens"].truthy() ? usage["completion_tokens"].int_or(0)
                              : timings["predicted_n"].truthy()     ? timings["predicted_n"].int_or(0)
                                                                    : run.n_out;
    s.output_tokens = out_tokens;
    const Json& cached = usage["prompt_tokens_details"]["cached_tokens"];
    if (!cached.is_null()) s.cached_tokens = cached.int_or(0);
    else if (timings.contains("cache_n") && !timings["cache_n"].is_null()) s.cached_tokens = timings["cache_n"].int_or(0);
    if (usage.contains("prompt_tokens") && !usage["prompt_tokens"].is_null()) s.prompt_tokens = usage["prompt_tokens"].int_or(0);
    else if (timings.size() > 0) s.prompt_tokens = timings["prompt_n"].int_or(0) + timings["cache_n"].int_or(0);
    double tps = timings["predicted_per_second"].double_or(0);
    if (tps == 0 && run.first && out_tokens != 0)
        tps = static_cast<double>(out_tokens) / std::max(std::chrono::duration<double>(end - *run.first).count(), 1e-6);
    if (tps != 0) s.tps = round_to(tps, 2);
    if (timings["prompt_per_second"].truthy()) s.prompt_tps = round_to(timings["prompt_per_second"].double_or(0), 2);
    if (run.first) s.ttft = round_to(std::chrono::duration<double>(*run.first - run.t0).count(), 3);
    s.elapsed = round_to(std::chrono::duration<double>(end - run.t0).count(), 2);
    s.finish_reason = (!calls.empty() || tags.calls() > 0) ? "tool_calls" : (finish.empty() ? "stop" : finish);
    run.consumer_gone = false;
    (void)run.emit(done);
}

void ollama_stream(const StreamConfig& config, std::string_view base_url, const std::vector<Header>& headers, const Json& payload,
                   const Json& tools, const app::ProviderSink& sink, std::stop_token stop) {
    Run run{.sink = sink, .stop = stop, .t0 = std::chrono::steady_clock::now(), .first = std::nullopt, .last_progress = std::nullopt, .n_out = 0, .consumer_gone = false, .bytes = 0};
    TagParser tags(tools);
    int n_calls = 0;
    Json final_chunk = Json::object();
    std::optional<std::string> fatal;
    bool finished = false;
    auto on_line = [&](std::string_view raw) -> bool {
        if (text_strip(raw).empty()) return true;
        auto parsed = Json::parse(repair_utf8(raw));
        if (!parsed || !parsed->is_object()) return true;
        const Json& chunk = *parsed;
        if (chunk["error"].truthy()) {
            const Json& e = chunk["error"];
            fatal = cut_utf8(e.is_string() ? e.str() : e.dump(), 500);
            return false;
        }
        const Json& msg = chunk["message"].is_object() ? chunk["message"] : Json::object();
        if (msg["thinking"].truthy()) {
            run.mark();
            ++run.n_out;
            ProviderEvent ev;
            ev.kind = ProviderEvent::Kind::reasoning;
            ev.text = msg["thinking"].is_string() ? msg["thinking"].str() : msg["thinking"].dump();
            if (!run.emit(ev)) return false;
        }
        if (msg["content"].truthy()) {
            run.mark();
            ++run.n_out;
            for (const auto& ev : tags.feed(msg["content"].is_string() ? msg["content"].str() : msg["content"].dump()))
                if (!run.emit(ev)) return false;
        }
        for (const auto& tc : msg["tool_calls"].items()) {
            const Json& fn = tc["function"];
            if (!fn["name"].truthy()) continue;
            ++n_calls;
            ProviderEvent ev;
            ev.kind = ProviderEvent::Kind::tool_call;
            ev.call_id = tc["id"].truthy() && tc["id"].is_string() ? tc["id"].str() : app::new_call_id();
            ev.call_name = fn["name"].is_string() ? fn["name"].str() : fn["name"].dump();
            ev.arguments = app::parse_arguments(fn["arguments"]);
            if (!run.emit(ev)) return false;
        }
        if (chunk["done"].truthy()) {
            final_chunk = chunk;
            finished = true;
            return false;
        }
        if (run.progress_due()) {
            const double el = std::max(seconds_since(*run.first) , 1e-6);
            ProviderEvent ev;
            ev.kind = ProviderEvent::Kind::progress;
            ev.tokens = run.n_out;
            ev.tps = run.n_out > 1 ? round_to(static_cast<double>(run.n_out) / el, 1) : 0.0;
            if (!run.emit(ev)) return false;
        }
        return true;
    };
    Json attempt = payload;
    const std::string url = std::string(base_url) + "/api/chat";
    for (int tries = 0; tries < 2; ++tries) {
        netclient::LineSplitter lines;
        std::optional<std::string> line_error;
        auto on_chunk = [&](std::string_view piece) {
            auto r = lines.feed(piece, on_line);
            if (!r) {
                line_error = "Ollama sent a line longer than 4 MB.";
                return false;
            }
            return *r;
        };
        Attempt a = post_stream(config, url, headers, attempt, run, on_chunk);
        if (run.stop.stop_requested() || run.consumer_gone) return emit_cancelled(run);
        if (a.transport && !a.head) {
            if (is_connect_error(*a.transport)) return emit_error(run, "Could not connect to Ollama. Is it running?");
            return emit_error(run, std::format("{}: {}", exc_name(*a.transport, false), a.transport->message));
        }
        if (a.status >= 300) {
            if (a.status == 400 && tries == 0 && attempt.contains("think")) {
                attempt = payload;
                attempt.erase("think");   // this model does not think
                continue;
            }
            if (a.status < 400) return emit_error(run, std::format("{} from Ollama: redirects are not followed.", a.status));
            return emit_error(run, std::format("{} from Ollama: {}", a.status, netclient::error_text(repair_utf8(a.error_body))));
        }
        if (fatal) return emit_error(run, *fatal);
        if (line_error) return emit_error(run, *line_error);
        if (a.abort) return emit_error(run, *a.abort);
        if (a.transport && !finished) return emit_error(run, std::format("{}: {}", exc_name(*a.transport, true), a.transport->message));
        if (!finished) {
            if (auto fin = lines.finish(on_line); !fin) return emit_error(run, "Ollama sent a line longer than 4 MB.");
            if (fatal) return emit_error(run, *fatal);
            if (run.stopped()) return emit_cancelled(run);
        }
        break;
    }
    for (const auto& ev : tags.flush())
        if (!run.emit(ev)) return emit_cancelled(run);
    const double end_el = seconds_since(run.t0);
    const std::int64_t out_tokens = final_chunk["eval_count"].truthy() ? final_chunk["eval_count"].int_or(0) : run.n_out;
    const double eval_ns = final_chunk["eval_duration"].double_or(0), prompt_ns = final_chunk["prompt_eval_duration"].double_or(0);
    std::optional<double> tps;
    if (eval_ns != 0) tps = static_cast<double>(out_tokens) / (eval_ns / 1e9);
    else if (run.first && out_tokens != 0) tps = static_cast<double>(out_tokens) / std::max(seconds_since(*run.first), 1e-6);
    ProviderEvent done;
    done.kind = ProviderEvent::Kind::done;
    auto& s = done.stats;
    if (final_chunk.contains("prompt_eval_count") && !final_chunk["prompt_eval_count"].is_null())
        s.prompt_tokens = final_chunk["prompt_eval_count"].int_or(0);
    s.output_tokens = out_tokens;
    if (tps && *tps != 0) s.tps = round_to(*tps, 2);
    if (prompt_ns != 0) s.prompt_tps = round_to(static_cast<double>(final_chunk["prompt_eval_count"].int_or(0)) / (prompt_ns / 1e9), 2);
    if (run.first) s.ttft = round_to(std::chrono::duration<double>(*run.first - run.t0).count(), 3);
    s.elapsed = round_to(end_el, 2);
    const bool length = final_chunk["done_reason"].is_string() && final_chunk["done_reason"].str() == "length";
    s.finish_reason = (n_calls > 0 || tags.calls() > 0) ? "tool_calls" : (length ? "length" : "stop");
    run.consumer_gone = false;
    (void)run.emit(done);
}

// ---------------------------------------------------------------------------------------------- the provider

OpenAICompatProvider::OpenAICompatProvider(Options options) : o_(std::move(options)) {
    o_.base_url = normalize_base(o_.base_url);
    if (!o_.clock) o_.clock = [] { return now_unix(); };
    if (!o_.base_url.empty()) {
        auto c = endpoint_client(o_.base_url, o_.client);
        if (c) client_ = std::move(*c);
        else client_error_ = c.error().message;
    }
    if (!o_.stream.client) o_.stream.client = client_;
}

std::vector<Header> OpenAICompatProvider::headers() const {
    if (o_.api_key.empty()) return {};
    return {Header{"Authorization", "Bearer " + o_.api_key}};
}

Result<Json> OpenAICompatProvider::get_json(std::string_view path, std::chrono::milliseconds timeout, std::stop_token stop) const {
    if (!client_) return fail("invalid", client_error_.empty() ? "No URL is configured." : client_error_);
    netclient::Limits l;
    l.follow_redirects = false;
    l.max_redirects = 0;
    l.total_timeout = timeout;
    l.connect_timeout = std::min(timeout, kConnectTimeout);
    l.max_body = kMaxJsonBody;
    l.truncate_oversize = false;
    auto r = client_->fetch({.method = "GET", .url = o_.base_url + std::string(path), .headers = headers()}, l, stop);
    if (!r) return std::unexpected(r.error());
    if (r->status < 200 || r->status >= 300) return fail("http_status", std::format("HTTP {}", r->status), 502);
    auto j = Json::parse(repair_utf8(r->body));
    if (!j) return fail("json", "The answer is not JSON.", 502);
    return std::move(*j);
}

Result<netclient::Response> OpenAICompatProvider::post_json(std::string_view path, const Json& body, std::chrono::milliseconds timeout,
                                                            std::stop_token stop, std::size_t max_body) const {
    if (!client_) return fail("invalid", client_error_.empty() ? "No URL is configured." : client_error_);
    netclient::Limits l;
    l.follow_redirects = false;
    l.max_redirects = 0;
    l.total_timeout = timeout;
    l.connect_timeout = std::min(timeout, kConnectTimeout);
    l.max_body = max_body;
    l.truncate_oversize = false;
    auto hs = headers();
    hs.push_back({"Content-Type", "application/json"});
    return client_->fetch({.method = "POST", .url = o_.base_url + std::string(path), .headers = std::move(hs), .body = body.dump()}, l, stop);
}

namespace {
std::string py_exc(const Error& e) {
    if (e.code == "http_status") return "HTTPStatusError";
    if (e.code == "json") return "JSONDecodeError";
    if (e.code == "invalid") return "UnsupportedProtocol";
    return exc_name(e, false);
}
}   // namespace

namespace {
Error rerank_error(std::string message) { return Error{"unavailable", std::move(message), 502}; }

// s[:n] counting code points (Python str slicing).
std::string cut_chars(std::string_view s, std::size_t n) {
    std::size_t cps = 0, i = 0;
    for (; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0U) != 0x80U) {
            if (cps == n) break;
            ++cps;
        }
    }
    return std::string(s.substr(0, i));
}
}   // namespace

Result<std::vector<double>> parse_rerank(const Json& payload, std::size_t n) {
    const Json* items = payload.is_object() ? payload.find("results") : &payload;
    if ((items == nullptr || items->is_null()) && payload.is_object()) items = payload.find("data");
    if (items == nullptr || !items->is_array()) return std::unexpected(rerank_error("the rerank answer has no results"));
    std::vector<std::optional<double>> scores(n);
    for (const auto& it : items->items()) {
        if (!it.is_object()) continue;
        const Json& i = it["index"];
        const Json& sc = it.contains("relevance_score") ? it["relevance_score"] : it["score"];
        if (!(i.is_int() || i.is_bool()) || !sc.is_number()) continue;   // isinstance(i, int); bool is an int in Python
        const std::int64_t idx = i.is_bool() ? (i.bool_or(false) ? 1 : 0) : i.int_or(-1);
        const double v = sc.is_bool() ? (sc.bool_or(false) ? 1.0 : 0.0) : sc.double_or(0);
        if (idx >= 0 && static_cast<std::size_t>(idx) < n && std::isfinite(v)) scores[static_cast<std::size_t>(idx)] = v;
    }
    std::vector<double> out;
    for (const auto& v : scores) {
        if (!v) return std::unexpected(rerank_error("the rerank answer does not score every document"));
        out.push_back(*v);
    }
    return out;
}

Result<std::vector<double>> OpenAICompatProvider::rerank(std::string_view name, std::string_view query,
                                                         const std::vector<std::string>& texts, std::stop_token stop) {
    if (o_.base_url.empty())
        return std::unexpected(rerank_error("This provider has no HTTP endpoint for reranking (add the rerank server as a custom provider)."));
    Json docs = Json::array();
    for (std::size_t i = 0; i < texts.size() && i < kRerankMaxDocs; ++i) docs.push_back(cut_chars(texts[i], kRerankMaxDocChars));
    const auto n = docs.size();
    const Json body = Json::object({{"model", std::string(name)}, {"query", cut_chars(query, kRerankMaxQueryChars)},
                                    {"documents", std::move(docs)}, {"top_n", static_cast<long long>(n)}});
    std::string last = "None";
    const auto timeout = std::chrono::milliseconds(static_cast<std::int64_t>(kRerankTimeout * 1000));
    for (const std::string_view path : {"/v1/rerank", "/rerank"}) {
        auto r = post_json(path, body, timeout, stop);
        if (!r) {   // httpx.HTTPError: try the next path; the message names only the exception class
            last = py_exc(r.error());
            continue;
        }
        if (r->status == 404) {
            last = "no rerank endpoint (404)";
            continue;
        }
        if (r->status >= 400) return std::unexpected(rerank_error(std::format("the rerank endpoint answered HTTP {}", r->status)));
        auto j = Json::parse(repair_utf8(r->body));
        if (!j) return std::unexpected(rerank_error("the rerank answer is not JSON"));
        return parse_rerank(*j, n);
    }
    return std::unexpected(rerank_error(std::format("reranking is not available from this provider ({})", last)));
}

Json OpenAICompatProvider::detect(std::stop_token stop) {
    if (!o_.enabled || o_.base_url.empty()) {
        std::lock_guard lock(mu_);
        available_ = false;
        detail_ = "disabled";
        return Json::object({{"available", false}, {"detail", detail_}});
    }
    bool ok = false;
    std::string detail;
    if (o_.kind == "ollama") {
        auto v = get_json("/api/version", std::chrono::milliseconds{1500}, stop);
        if (v) {
            ok = true;
            const Json& ver = (*v)["version"];
            detail = std::string(text_strip(std::format("Ollama {}", ver.is_string() ? ver.str() : (ver.is_null() ? "" : ver.dump()))));
        } else {
            detail = std::format("not running ({})", py_exc(v.error()));
        }
    } else {
        auto v = get_json("/v1/models", std::chrono::milliseconds{1500}, stop);
        if (v) {
            ok = true;
            detail = "running";
        } else {
            detail = std::format("not running ({})", py_exc(v.error()));
        }
    }
    std::lock_guard lock(mu_);
    available_ = ok;
    detail_ = detail;
    return Json::object({{"available", ok}, {"detail", detail}});
}

Result<Json> OpenAICompatProvider::list_models(std::stop_token stop) {
    {
        std::lock_guard lock(mu_);
        if (!available_) {
            models_ = Json::array();
            return Json::array();
        }
    }
    Json out = Json::array();
    std::optional<std::string> problem;
    std::map<std::string, Json, std::less<>> new_meta;
    std::map<std::string, std::int64_t, std::less<>> new_ctx, new_ctx_max;
    auto lower = [](std::string s) {
        std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    };
    if (o_.kind == "ollama") {
        auto tags = get_json("/api/tags", std::chrono::milliseconds{2500}, stop);
        if (!tags) problem = py_exc(tags.error());
        else {
            std::set<std::string> running;
            if (auto ps = get_json("/api/ps", std::chrono::milliseconds{2500}, stop)) {
                for (const auto& m : (*ps)["models"].items())
                    if (m["name"].is_string()) running.insert(m["name"].str());
            }
            for (const auto& m : (*tags)["models"].items()) {
                const Json& d = m["details"].is_object() ? m["details"] : Json::object();
                bool clip = false;
                for (const auto& f : d["families"].items())
                    if (f.is_string() && lower(f.str()) == "clip") clip = true;
                const Json& nm = m["name"].truthy() ? m["name"] : m["model"];
                if (!nm.is_string()) {
                    problem = "TypeError";
                    break;
                }
                const std::string name = nm.str(), lname = lower(name);
                const bool emb = lower(std::string(d["family"].string_or(""))).find("bert") != std::string::npos ||
                                 lname.find("embed") != std::string::npos;
                // A guess, for servers too old to tell in /api/show (show() has the answer of the others).
                const bool vision = clip || lname.find("vision") != std::string::npos || lname.find("llava") != std::string::npos ||
                                    lname.find("-vl") != std::string::npos;
                out.push_back(Json::object({{"name", name}, {"label", name}, {"type", "remote"},
                                            {"format", d["format"].truthy() ? d["format"] : Json("gguf")},
                                            {"size", m["size"]}, {"quant", d["quantization_level"]},
                                            {"params", d["parameter_size"]}, {"vision", vision},
                                            {"loaded", running.contains(name)}, {"embedding", emb}}));
            }
        }
    } else {
        std::optional<Json> rich;
        if (o_.kind == "lmstudio") {
            if (auto r = get_json("/api/v0/models", std::chrono::milliseconds{2500}, stop)) {
                const Json& data = (*r)["data"];
                if (!data.is_null()) rich = data;
            }
        }
        if (rich) {
            for (const auto& m : rich->items()) {
                if (!m["id"].is_string()) {
                    problem = "KeyError";
                    break;
                }
                const std::string id = m["id"].str();
                new_meta[id] = m;
                if (m["max_context_length"].truthy()) {
                    new_ctx_max[id] = m["max_context_length"].int_or(0);
                    new_ctx[id] = m["loaded_context_length"].truthy() ? m["loaded_context_length"].int_or(0)
                                                                       : m["max_context_length"].int_or(0);
                }
                const std::string type(m["type"].string_or(""));
                out.push_back(Json::object({{"name", id}, {"label", id}, {"type", "remote"},
                                            {"format", m["compatibility_type"]}, {"quant", m["quantization"]},
                                            {"vision", type == "vlm"}, {"loaded", m["state"].string_or("") == "loaded"},
                                            {"embedding", type == "embeddings"}, {"size", Json()}}));
            }
        } else {
            auto r = get_json("/v1/models", std::chrono::milliseconds{2500}, stop);
            if (!r) problem = py_exc(r.error());
            else {
                for (const auto& m : (*r)["data"].items()) {
                    const Json& mid = m["id"];
                    if (!mid.truthy() || !mid.is_string()) continue;
                    new_meta[mid.str()] = m;
                    out.push_back(Json::object({{"name", mid}, {"label", mid}, {"type", "remote"}, {"size", Json()},
                                                {"vision", false}, {"loaded", false},
                                                {"embedding", lower(mid.str()).find("embed") != std::string::npos}}));
                }
            }
        }
    }
    std::lock_guard lock(mu_);
    if (problem) detail_ = std::format("could not list models ({})", *problem);
    for (auto& [k, v] : new_meta) meta_[k] = std::move(v);
    for (auto& [k, v] : new_ctx) ctx_[k] = v;
    for (auto& [k, v] : new_ctx_max) ctx_max_[k] = v;
    if (!vision_.empty() && out.is_array())
        for (auto& m : *out.mutable_items())
            if (const auto it = vision_.find(m["name"].string_or("")); it != vision_.end()) m.set("vision", it->second);
    models_ = out;
    return out;
}

Status OpenAICompatProvider::load(std::string_view name, std::optional<std::int64_t> context) {
    bool need_show = false;
    {
        std::lock_guard lock(mu_);
        const double now = o_.clock();
        auto it = std::ranges::find_if(used_, [&](const auto& p) { return p.first == name; });
        if (it != used_.end()) it->second = now;
        else used_.emplace_back(std::string(name), now);
        if (context && *context != 0) requested_ctx_[std::string(name)] = *context;
        else if (auto r = requested_ctx_.find(name); r != requested_ctx_.end()) requested_ctx_.erase(r);
        need_show = o_.kind == "ollama" && !meta_.contains(name);
    }
    if (need_show) (void)show(name, {});
    if (o_.kind == "lmstudio" && context && *context != 0) {
        (void)post_json("/api/v1/models/load", Json::object({{"model", std::string(name)}, {"context_length", static_cast<long long>(*context)}}),
                        std::chrono::milliseconds{600'000}, {});
    }
    return {};
}

Json OpenAICompatProvider::show(std::string_view name, std::stop_token stop) {
    {
        std::lock_guard lock(mu_);
        if (meta_.contains(name) || o_.kind != "ollama") {
            auto it = meta_.find(name);
            return it != meta_.end() ? it->second : Json::object();
        }
    }
    Json obj = Json::object();
    if (auto r = post_json("/api/show", Json::object({{"model", std::string(name)}}), std::chrono::milliseconds{5000}, stop); r && r->status == 200) {
        if (auto j = Json::parse(repair_utf8(r->body)); j && j->is_object()) obj = std::move(*j);
    }
    if (obj.size() > 0) {
        const auto vision = from_ollama_show(obj).vision;
        std::lock_guard lock(mu_);
        meta_[std::string(name)] = obj;
        if (vision) vision_[std::string(name)] = *vision;
        for (const auto& [k, v] : obj["model_info"].members()) {
            if (k.ends_with(".context_length") && v.is_int()) {
                ctx_max_[std::string(name)] = v.int_or(0);
                ctx_.try_emplace(std::string(name), v.int_or(0));
            }
        }
    }
    return obj;
}

std::optional<std::vector<std::string>> OpenAICompatProvider::running(std::stop_token stop) {
    std::vector<std::string> out;
    if (o_.kind == "ollama") {
        auto r = get_json("/api/ps", std::chrono::milliseconds{2500}, stop);
        if (!r) return std::nullopt;
        for (const auto& m : (*r)["models"].items()) {
            const Json& n = m["name"].truthy() ? m["name"] : m["model"];
            out.push_back(n.is_string() ? n.str() : std::string());
        }
        return out;
    }
    if (o_.kind == "lmstudio") {
        auto r = get_json("/api/v0/models", std::chrono::milliseconds{2500}, stop);
        if (!r) return std::nullopt;
        for (const auto& m : (*r)["data"].items())
            if (m["state"].string_or("") == "loaded" && m["id"].is_string()) out.push_back(m["id"].str());
        return out;
    }
    return std::nullopt;
}

Status OpenAICompatProvider::unload(std::string_view name) {
    std::vector<std::string> names;
    {
        std::lock_guard lock(mu_);
        if (!name.empty()) names.emplace_back(name);
        else
            for (const auto& [n, t] : used_) names.push_back(n);
        unload_note_.clear();
    }
    for (const auto& n : names) {
        {
            std::lock_guard lock(mu_);
            std::erase_if(used_, [&](const auto& p) { return p.first == n; });
            requested_ctx_.erase(n);
        }
        std::string note;
        if (o_.kind == "ollama") {
            auto r = post_json("/api/generate", Json::object({{"model", n}, {"keep_alive", 0}}), std::chrono::milliseconds{8000}, {});
            if (!r) note = std::format("Could not reach {} to unload {} ({}).", o_.label, n, py_exc(r.error()));
        } else if (o_.kind == "lmstudio") {
            auto r = post_json("/api/v1/models/unload", Json::object({{"instance_id", n}}), std::chrono::milliseconds{8000}, {});
            if (!r) note = std::format("Could not reach {} to unload {} ({}).", o_.label, n, py_exc(r.error()));
            else if (r->status >= 400)
                note = "This LM Studio version has no unload API; the model stays loaded until its idle timer (TTL) expires or you eject it in LM Studio.";
        }
        if (!note.empty()) {
            std::lock_guard lock(mu_);
            unload_note_ = std::move(note);
        }
    }
    return {};
}

std::vector<std::string> OpenAICompatProvider::loaded() const {
    std::lock_guard lock(mu_);
    std::vector<std::string> out;
    for (const auto& [n, t] : used_) out.push_back(n);
    return out;
}

bool OpenAICompatProvider::verify_unloaded(std::string_view name) {
    auto r = running({});
    if (!r) return true;
    return std::ranges::find(*r, name) == r->end();
}

Json OpenAICompatProvider::status(std::string_view name) const {
    std::lock_guard lock(mu_);
    Json current;
    const bool in = std::ranges::any_of(used_, [&](const auto& p) { return p.first == name; });
    if (in) current = std::string(name);
    else if (name.empty() && !used_.empty()) current = used_.front().first;
    return Json::object({{"state", current.is_null() ? "idle" : "ready"}, {"model", current}, {"error", Json()}, {"progress", Json()}});
}

std::optional<std::int64_t> OpenAICompatProvider::context_size(std::string_view name) const {
    std::lock_guard lock(mu_);
    if (auto it = requested_ctx_.find(name); it != requested_ctx_.end() && it->second != 0) return it->second;
    if (auto it = ctx_.find(name); it != ctx_.end()) return it->second;
    return std::nullopt;
}

std::optional<std::int64_t> OpenAICompatProvider::context_max(std::string_view name) const {
    std::lock_guard lock(mu_);
    if (auto it = ctx_max_.find(name); it != ctx_max_.end()) return it->second;
    return std::nullopt;
}

bool OpenAICompatProvider::supports_vision(std::string_view name) const {
    std::lock_guard lock(mu_);
    if (const auto it = vision_.find(name); it != vision_.end()) return it->second;
    return std::ranges::any_of(models_.items(), [&](const Json& m) { return m["name"].string_or("") == name && m["vision"].truthy(); });
}

std::set<std::string> OpenAICompatProvider::request_features(std::string_view) const {
    if (o_.kind == "ollama") return {"seed", "stop", "json", "json_schema", "prefill"};
    return {"seed", "stop", "json", "json_schema"};
}

Json OpenAICompatProvider::meta(std::string_view name) const {
    std::lock_guard lock(mu_);
    auto it = meta_.find(name);
    return it != meta_.end() ? it->second : Json();
}

std::optional<double> OpenAICompatProvider::last_used(std::string_view name) const {
    std::lock_guard lock(mu_);
    for (const auto& [n, t] : used_)
        if (n == name) return t;
    return std::nullopt;
}

std::string OpenAICompatProvider::unload_note() const {
    std::lock_guard lock(mu_);
    return unload_note_;
}

void OpenAICompatProvider::stream(std::string_view name, const app::ChatRequest& request, const app::ProviderSink& sink,
                                  std::stop_token stop) {
    std::optional<std::int64_t> requested;
    {
        std::lock_guard lock(mu_);
        const double now = o_.clock();
        auto it = std::ranges::find_if(used_, [&](const auto& p) { return p.first == name; });
        if (it != used_.end()) it->second = now;
        else used_.emplace_back(std::string(name), now);
        if (auto r = requested_ctx_.find(name); r != requested_ctx_.end()) requested = r->second;
    }
    if (o_.kind == "ollama") {
        Json p = request.params.is_object() ? request.params : Json::object();
        if (!p["context"].truthy() && requested && *requested != 0) p.set("context", static_cast<long long>(*requested));
        return ollama_stream(o_.stream, o_.base_url, headers(), ollama_payload(name, request.messages, request.tools, p),
                             request.tools, sink, stop);
    }
    const Json msgs = to_openai_messages(request.messages, true, false);
    const Json params = request.params.is_object() ? request.params : Json::object();
    chat_stream(o_.stream, o_.base_url + "/v1/chat/completions", headers(), build_payload(o_.kind, name, msgs, request.tools, params),
                request.tools, sink, stop);
}

Result<std::vector<std::vector<float>>> OpenAICompatProvider::embed(std::string_view name, const std::vector<std::string>& texts,
                                                                    std::stop_token stop) {
    {
        std::lock_guard lock(mu_);
        const double now = o_.clock();
        auto it = std::ranges::find_if(used_, [&](const auto& p) { return p.first == name; });
        if (it != used_.end()) it->second = now;
        else used_.emplace_back(std::string(name), now);
    }
    Json input = Json::array();
    for (const auto& t : texts) input.push_back(t);
    auto r = post_json("/v1/embeddings", Json::object({{"model", std::string(name)}, {"input", std::move(input)}}),
                       std::chrono::milliseconds{120'000}, stop, kMaxEmbeddingBody);
    if (!r) return std::unexpected(r.error());
    if (r->status < 200 || r->status >= 300) return fail("upstream", std::format("{} from {}", r->status, o_.label), 502);
    auto j = Json::parse(r->body);
    if (!j || !(*j)["data"].is_array()) return fail("upstream", "The embedding answer is not valid.", 502);
    std::vector<std::pair<std::int64_t, const Json*>> rows;
    for (const auto& d : (*j)["data"].items()) rows.emplace_back(d["index"].int_or(0), &d);
    std::ranges::stable_sort(rows, {}, &std::pair<std::int64_t, const Json*>::first);
    std::vector<std::vector<float>> out;
    for (const auto& [i, d] : rows) {
        std::vector<float> v;
        for (const auto& x : (*d)["embedding"].items()) v.push_back(static_cast<float>(x.double_or(0)));
        out.push_back(std::move(v));
    }
    return out;
}

Json OpenAICompatProvider::public_json() const {
    std::lock_guard lock(mu_);
    return Json::object({{"id", o_.id}, {"kind", o_.kind}, {"label", o_.label}, {"url", o_.base_url}, {"enabled", o_.enabled},
                         {"available", available_}, {"detail", detail_}, {"has_key", !o_.api_key.empty()}, {"managed", false},
                         {"models", static_cast<long long>(models_.size())}});
}

}   // namespace astrala::feat_providers
