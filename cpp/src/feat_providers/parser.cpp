// Ports astrala/parser.py (StreamParser, _partial_suffix, parse_tool_call, _coerce, StopCutter) and
// astrala/providers/base.py (TagParser, new_call_id, parse_arguments) plus the free functions of
// cpp/include/astrala/app/provider.hpp (parse_model_id, format_model_id, GenerationStats/ProviderEvent::to_json).
#include "astrala/feat_providers/parser.hpp"

#include <algorithm>
#include <array>

#include "astrala/base/ids.hpp"

namespace astrala::app {

Result<ModelId> parse_model_id(std::string_view id) {
    const auto pos = id.find("::");
    if (pos == std::string_view::npos) return fail("invalid", "A model id is \"<provider>::<name>\".", 400);
    return ModelId{std::string(id.substr(0, pos)), std::string(id.substr(pos + 2))};
}

std::string format_model_id(const ModelId& id) { return id.provider + "::" + id.name; }

namespace {
Json opt_int(const std::optional<std::int64_t>& v) { return v ? Json(static_cast<long long>(*v)) : Json(); }
Json opt_real(const std::optional<double>& v) { return v ? Json(*v) : Json(); }
}   // namespace

Json GenerationStats::to_json() const {
    return Json::object({{"prompt_tokens", opt_int(prompt_tokens)},
                         {"cached_tokens", opt_int(cached_tokens)},
                         {"output_tokens", opt_int(output_tokens)},
                         {"tps", opt_real(tps)},
                         {"prompt_tps", opt_real(prompt_tps)},
                         {"ttft", opt_real(ttft)},
                         {"elapsed", opt_real(elapsed)},
                         {"finish_reason", finish_reason.empty() ? Json() : Json(finish_reason)},
                         {"cancelled", cancelled}});
}

Json ProviderEvent::to_json() const {
    switch (kind) {
    case Kind::reasoning: return Json::object({{"type", "reasoning"}, {"text", text}});
    case Kind::text: return Json::object({{"type", "text"}, {"text", text}});
    case Kind::tool_call:
        return Json::object({{"type", "tool_call"}, {"id", call_id}, {"name", call_name},
                             {"arguments", arguments.is_object() ? arguments : Json::object()}});
    case Kind::progress: return Json::object({{"type", "progress"}, {"tokens", static_cast<long long>(tokens)}, {"tps", tps}});
    case Kind::done: return Json::object({{"type", "done"}, {"stats", stats.to_json()}});
    case Kind::error: return Json::object({{"type", "error"}, {"message", text}});
    }
    return Json::object();
}

Json parse_arguments(const Json& raw) {
    if (raw.is_object()) return raw;
    if (!raw.truthy()) return Json::object();
    if (!raw.is_string()) return Json::object({{"_raw", raw.dump()}});   // json.loads(non-str) raises
    auto obj = Json::parse(raw.str());
    if (!obj) return Json::object({{"_raw", raw.str()}});
    if (obj->is_string()) {   // double-encoded
        auto inner = Json::parse(obj->str());
        if (!inner) return Json::object({{"input", *obj}});
        obj = std::move(inner);
    }
    if (obj->is_object()) return *obj;
    return Json::object({{"value", *obj}});
}

std::string new_call_id() { return "call_" + ids::uuid4_hex().substr(0, 12); }

}   // namespace astrala::app

namespace astrala::feat_providers {
namespace {

constexpr std::string_view kThinkOpen = "<think>", kThinkClose = "</think>";
constexpr std::string_view kToolOpen = "<tool_call>", kToolClose = "</tool_call>";

bool ends_with(std::string_view s, std::string_view suffix) noexcept {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

// _partial_suffix: length of the longest tail of buf that could start one of tags.
std::size_t partial_suffix(std::string_view buf, std::span<const std::string_view> tags) {
    std::size_t best = 0;
    for (const auto tag : tags) {
        for (std::size_t n = std::min(tag.size() - 1, buf.size()); n > 0; --n) {
            if (ends_with(buf, tag.substr(0, n))) {
                best = std::max(best, n);
                break;
            }
        }
    }
    return best;
}

bool is_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

std::string_view strip(std::string_view s) noexcept {
    while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
    return s;
}

// _coerce(value, schema)
Json coerce(const std::string& value, const Json* schema) {
    const Json* typ = (schema != nullptr && schema->is_object()) ? schema->find("type") : nullptr;
    const bool none = typ == nullptr || typ->is_null();
    if (!none) {
        if (!typ->is_string()) return Json(value);
        static constexpr std::array<std::string_view, 6> kParsed{"integer", "number", "boolean", "array", "object", "null"};
        if (typ->str() == "string") return Json(value);
        if (std::ranges::find(kParsed, std::string_view(typ->str())) == kParsed.end()) return Json(value);
    }
    auto parsed = Json::parse(value);
    if (!parsed) return Json(value);
    if (none && parsed->is_string()) return Json(value);   // without a schema only unambiguous non-string JSON
    return *parsed;
}

}   // namespace

std::vector<StreamParser::Piece> StreamParser::feed(std::string_view chunk) {
    buf_.append(chunk);
    std::vector<Piece> out;
    while (true) {
        if (mode_ == Mode::tool) {
            const auto i = buf_.find(kToolClose);
            if (i == std::string::npos) {
                if (buf_.size() > kMaxTagBuffer) {   // never closed: give it out as text instead of growing forever
                    out.push_back({Kind::text, std::string(kToolOpen) + buf_});
                    buf_.clear();
                    mode_ = Mode::text;
                }
                return out;
            }
            out.push_back({Kind::tool_call, buf_.substr(0, i)});
            buf_.erase(0, i + kToolClose.size());
            mode_ = Mode::text;
            continue;
        }
        static constexpr std::array<std::string_view, 1> kThinkTags{kThinkClose};
        static constexpr std::array<std::string_view, 2> kTextTags{kThinkOpen, kToolOpen};
        const std::span<const std::string_view> tags =
            mode_ == Mode::think ? std::span<const std::string_view>(kThinkTags) : std::span<const std::string_view>(kTextTags);
        std::size_t best = std::string::npos;
        std::string_view hit;
        for (const auto t : tags) {   // min((index, tag)): lowest index, ties by tag text
            const auto i = buf_.find(t);
            if (i == std::string::npos) continue;
            if (best == std::string::npos || i < best || (i == best && t < hit)) {
                best = i;
                hit = t;
            }
        }
        const Kind here = mode_ == Mode::think ? Kind::think : Kind::text;
        if (best == std::string::npos) {
            const std::size_t keep = partial_suffix(buf_, tags);
            const std::size_t emit = buf_.size() - keep;
            if (emit > 0) out.push_back({here, buf_.substr(0, emit)});
            buf_.erase(0, emit);
            return out;
        }
        if (best > 0) out.push_back({here, buf_.substr(0, best)});
        buf_.erase(0, best + hit.size());
        mode_ = hit == kThinkClose ? Mode::text : (hit == kThinkOpen ? Mode::think : Mode::tool);
    }
}

std::vector<StreamParser::Piece> StreamParser::flush() {
    std::vector<Piece> out;
    if (!buf_.empty()) {
        const Kind k = mode_ == Mode::tool ? Kind::tool_call : (mode_ == Mode::think ? Kind::think : Kind::text);
        out.push_back({k, std::move(buf_)});
    }
    buf_.clear();
    return out;
}

ToolSchemas tool_schemas(const Json& tools) {
    ToolSchemas out;
    for (const auto& t : tools.items()) {
        const Json* fn = t.find("function");
        if (fn == nullptr || !fn->is_object()) continue;
        const Json& params = (*fn)["parameters"];
        out[std::string((*fn)["name"].str())] = params.truthy() ? params : Json::object();
    }
    return out;
}

std::optional<std::pair<std::string, Json>> parse_tool_call(std::string_view raw_in, const ToolSchemas& schemas) {
    const std::string_view raw = strip(raw_in);
    // _FUNC_RE: <function=([^>\n]+)>(.*?)(?:</function>|\Z)
    for (std::size_t from = 0;;) {
        const auto at = raw.find("<function=", from);
        if (at == std::string_view::npos) break;
        const std::size_t name_start = at + 10;
        std::size_t j = name_start;
        while (j < raw.size() && raw[j] != '>' && raw[j] != '\n') ++j;
        if (j == name_start || j >= raw.size() || raw[j] != '>') {
            from = at + 1;
            continue;
        }
        const std::string name(strip(raw.substr(name_start, j - name_start)));
        const std::size_t body_start = j + 1;
        const auto close = raw.find("</function>", body_start);
        const std::string_view body = raw.substr(body_start, close == std::string_view::npos ? std::string_view::npos : close - body_start);
        const Json* props = nullptr;
        if (const auto it = schemas.find(name); it != schemas.end() && it->second.is_object()) {
            if (const Json* p = it->second.find("properties"); p != nullptr && p->is_object()) props = p;
        }
        Json args = Json::object();
        // _PARAM_RE: <parameter=([^>\n]+)>\n?(.*?)\n?</parameter>
        for (std::size_t p = 0;;) {
            const auto pa = body.find("<parameter=", p);
            if (pa == std::string_view::npos) break;
            const std::size_t ks = pa + 11;
            std::size_t k = ks;
            while (k < body.size() && body[k] != '>' && body[k] != '\n') ++k;
            if (k == ks || k >= body.size() || body[k] != '>') {
                p = pa + 1;
                continue;
            }
            std::size_t vs = k + 1;
            if (vs < body.size() && body[vs] == '\n') ++vs;
            const auto ve = body.find("</parameter>", vs);
            if (ve == std::string_view::npos) {
                // the leading \n? may also be given back: "<parameter=x>\n</parameter>" is handled above; no close at all
                break;
            }
            std::string_view value = body.substr(vs, ve - vs);
            if (!value.empty() && value.back() == '\n') value.remove_suffix(1);
            const std::string key(strip(body.substr(ks, k - ks)));
            const Json* schema = props != nullptr ? props->find(key) : nullptr;
            args.set(key, coerce(std::string(value), schema));
            p = ve + 12;
        }
        return std::make_pair(name, std::move(args));
    }
    auto obj = Json::parse(raw);
    if (!obj || !obj->is_object() || !obj->contains("name")) return std::nullopt;
    Json args = obj->contains("arguments") ? (*obj)["arguments"] : (obj->contains("parameters") ? (*obj)["parameters"] : Json::object());
    if (args.is_string()) {
        auto parsed = Json::parse(args.str());
        args = parsed ? std::move(*parsed) : Json::object({{"input", args}});
    }
    const Json& n = (*obj)["name"];
    std::string name = n.is_string() ? n.str() : n.dump();
    return std::make_pair(std::move(name), args.is_object() ? std::move(args) : Json::object());
}

std::vector<app::ProviderEvent> TagParser::convert(std::vector<StreamParser::Piece> pieces) {
    std::vector<app::ProviderEvent> out;
    out.reserve(pieces.size());
    for (auto& piece : pieces) {
        app::ProviderEvent ev;
        switch (piece.kind) {
        case StreamParser::Kind::think:
            ev.kind = app::ProviderEvent::Kind::reasoning;
            ev.text = std::move(piece.text);
            break;
        case StreamParser::Kind::text:
            ev.kind = app::ProviderEvent::Kind::text;
            ev.text = std::move(piece.text);
            break;
        case StreamParser::Kind::tool_call: {
            auto parsed = parse_tool_call(piece.text, schemas_);
            if (!parsed) {
                ev.kind = app::ProviderEvent::Kind::text;
                ev.text = std::string(kToolOpen) + piece.text + std::string(kToolClose);
            } else {
                ++n_calls_;
                ev.kind = app::ProviderEvent::Kind::tool_call;
                ev.call_id = app::new_call_id();
                ev.call_name = std::move(parsed->first);
                ev.arguments = std::move(parsed->second);
            }
            break;
        }
        }
        out.push_back(std::move(ev));
    }
    return out;
}

std::vector<app::ProviderEvent> TagParser::feed(std::string_view text) { return convert(parser_.feed(text)); }
std::vector<app::ProviderEvent> TagParser::flush() { return convert(parser_.flush()); }

StopCutter::StopCutter(const std::vector<std::string>& stops) {
    for (const auto& s : stops)
        if (!s.empty()) stops_.push_back(s);
}

std::string StopCutter::feed(std::string_view text) {
    if (hit_) return {};
    buf_.append(text);
    std::size_t first = std::string::npos;
    for (const auto& s : stops_) first = std::min(first, buf_.find(s));
    if (first != std::string::npos) {
        std::string out = buf_.substr(0, first);
        buf_.clear();
        hit_ = true;
        return out;
    }
    std::size_t keep = 0;
    for (const auto& s : stops_) {
        for (std::size_t k = std::min(s.size() - 1, buf_.size()); k > keep; --k) {
            if (ends_with(buf_, std::string_view(s).substr(0, k))) {
                keep = k;
                break;
            }
        }
    }
    std::string out = buf_.substr(0, buf_.size() - keep);
    buf_.erase(0, buf_.size() - keep);
    return out;
}

std::string StopCutter::flush() {
    std::string out = hit_ ? std::string() : std::move(buf_);
    buf_.clear();
    return out;
}

}   // namespace astrala::feat_providers
