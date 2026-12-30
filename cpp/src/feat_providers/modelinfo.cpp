// Ports astrala/modelinfo.py (Reasoning, ModelInfo + merge, detect_from_template and its regular expressions as
// hand-written matchers, _detect_from_go_template, the GGUF reader, _arch_from_kv, from_gguf, from_mlx_dir,
// _pick_template, from_ollama_show, from_llamacpp_props, from_lmstudio_model, from_openai_model, observe,
// reasoning_params, estimate_context_memory, clamp_context, fingerprint_path, InfoCache).
// \w and \b follow Python's str semantics for ASCII; every byte >= 0x80 counts as a word character.
#include "astrala/feat_providers/modelinfo.hpp"

#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <set>

#include "internal.hpp"

namespace astrala::feat_providers {
namespace {

constexpr std::array<std::string_view, 3> kDefaultLevels{"low", "medium", "high"};

bool is_word(unsigned char c) noexcept { return std::isalnum(c) != 0 || c == '_' || c >= 0x80; }
bool is_ws(unsigned char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
bool word_at_start(std::string_view s, std::size_t i) noexcept { return i == 0 || !is_word(static_cast<unsigned char>(s[i - 1])); }
bool boundary_after(std::string_view s, std::size_t end) noexcept {
    return end >= s.size() || !is_word(static_cast<unsigned char>(s[end]));
}
// \bword\b (word starts and ends with word characters)
bool has_word(std::string_view s, std::string_view w) {
    for (std::size_t i = s.find(w); i != std::string_view::npos; i = s.find(w, i + 1))
        if (word_at_start(s, i) && boundary_after(s, i + w.size())) return true;
    return false;
}
// literal + \b after (the literal starts with a non-word character)
bool has_then_boundary(std::string_view s, std::string_view lit) {
    for (std::size_t i = s.find(lit); i != std::string_view::npos; i = s.find(lit, i + 1))
        if (boundary_after(s, i + lit.size())) return true;
    return false;
}

std::vector<std::string> default_levels() { return {std::string(kDefaultLevels[0]), std::string(kDefaultLevels[1]), std::string(kDefaultLevels[2])}; }

Reasoning make(bool sup, std::string mode, std::vector<std::string> levels, std::string control, std::string evidence) {
    return Reasoning{sup, std::move(mode), std::move(levels), std::move(control), std::move(evidence)};
}

// _int: None for bool/None/unparsable/<=0.
std::optional<std::int64_t> to_int(const Json& v) {
    if (v.is_bool() || v.is_null()) return std::nullopt;
    std::int64_t n = 0;
    if (v.is_int()) n = v.int_or(0);
    else if (v.is_number()) {
        const double d = v.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) > 9.0e18) return std::nullopt;
        n = static_cast<std::int64_t>(std::trunc(d));
    } else if (v.is_string()) {
        const std::string s(text_strip(v.str()));
        std::string_view sv(s);
        if (!sv.empty() && sv.front() == '+') sv.remove_prefix(1);
        if (std::from_chars(sv.data(), sv.data() + sv.size(), n).ec != std::errc() || sv.empty()) return std::nullopt;
        if (sv.find_first_not_of("-0123456789") != std::string_view::npos) return std::nullopt;
    } else {
        return std::nullopt;
    }
    return n > 0 ? std::optional(n) : std::nullopt;
}

Json opt_int(const std::optional<std::int64_t>& v) { return v ? Json(static_cast<long long>(*v)) : Json(); }
Json opt_bool(const std::optional<bool>& v) { return v ? Json(*v) : Json(); }

std::string lower(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string group_thousands(std::int64_t n) {
    std::string d = std::to_string(n < 0 ? -n : n), out;
    for (std::size_t i = 0; i < d.size(); ++i) {
        if (i != 0 && (d.size() - i) % 3 == 0) out.push_back(',');
        out.push_back(d[i]);
    }
    return n < 0 ? "-" + out : out;
}

}   // namespace

// ---------------------------------------------------------------------------------------------- data

Json Reasoning::to_json() const {
    Json lv = Json::array();
    for (const auto& l : levels) lv.push_back(l);
    return Json::object({{"supported", supported}, {"mode", mode}, {"levels", std::move(lv)}, {"control", control}, {"evidence", evidence}});
}

bool ModelInfo::has_source(std::string_view s) const noexcept { return std::ranges::find(sources, s) != sources.end(); }

Json ModelInfo::to_dict() const {
    Json src = Json::array();
    for (const auto& s : sources) src.push_back(s);
    return Json::object({{"context_max", opt_int(context_max)}, {"context_default", opt_int(context_default)},
                         {"template", template_ ? Json(*template_) : Json()}, {"reasoning", reasoning.to_json()},
                         {"tools", opt_bool(tools)}, {"vision", opt_bool(vision)}, {"audio", opt_bool(audio)},
                         {"arch", arch.is_object() ? arch : Json::object()}, {"sources", std::move(src)}});
}

Json ModelInfo::to_public() const {
    Json d = to_dict();
    d.erase("template");
    return d;
}

ModelInfo ModelInfo::from_dict(const Json& d) {
    ModelInfo info;
    auto oint = [](const Json& v) -> std::optional<std::int64_t> { return v.is_number() ? std::optional(v.int_or(0)) : std::nullopt; };
    auto obool = [](const Json& v) -> std::optional<bool> { return v.is_bool() ? std::optional(v.bool_or(false)) : std::nullopt; };
    info.context_max = oint(d["context_max"]);
    info.context_default = oint(d["context_default"]);
    if (d["template"].is_string()) info.template_ = d["template"].str();
    info.tools = obool(d["tools"]);
    info.vision = obool(d["vision"]);
    info.audio = obool(d["audio"]);
    info.arch = d["arch"].is_object() ? d["arch"] : Json::object();
    for (const auto& s : d["sources"].items())
        if (s.is_string()) info.sources.push_back(s.str());
    const Json& r = d["reasoning"];
    info.reasoning.supported = r["supported"].truthy();
    if (r["mode"].is_string()) info.reasoning.mode = r["mode"].str();
    for (const auto& l : r["levels"].items())
        if (l.is_string()) info.reasoning.levels.push_back(l.str());
    info.reasoning.control = std::string(r["control"].string_or(""));
    info.reasoning.evidence = std::string(r["evidence"].string_or(""));
    return info;
}

ModelInfo ModelInfo::merge(const ModelInfo& other) const {
    ModelInfo out = *this;
    if (!out.context_max) out.context_max = other.context_max;
    if (other.context_default) out.context_default = other.context_default;
    if ((!out.template_ || out.template_->empty()) && other.template_ && !other.template_->empty()) out.template_ = other.template_;
    for (auto [mine, theirs] : {std::pair{&out.tools, &other.tools}, std::pair{&out.vision, &other.vision}, std::pair{&out.audio, &other.audio}}) {
        if (!mine->has_value() || (**mine == false && theirs->has_value() && **theirs == true)) *mine = *theirs;
    }
    const Reasoning& r = out.reasoning;
    const Reasoning& o = other.reasoning;
    const bool observed = other.has_source("observed");
    if (o.supported && (!r.supported || (r.mode == "toggle" && o.mode == "effort"))) out.reasoning = o;
    else if (!r.supported && !o.supported && r.mode == "none" && r.evidence.empty() && !o.evidence.empty()) out.reasoning = o;
    if (observed && o.supported) {
        out.reasoning.supported = true;
        if (out.reasoning.mode == "none") out.reasoning.mode = o.mode.empty() ? "toggle" : o.mode;
    }
    if (!out.arch.is_object()) out.arch = Json::object();
    for (const auto& [k, v] : other.arch.members())
        if (!out.arch.contains(k)) out.arch.set(k, v);
    for (const auto& s : other.sources)
        if (!out.has_source(s)) out.sources.push_back(s);
    return out;
}

// ---------------------------------------------------------------------------------------------- templates

namespace {

std::string jinja_code(std::string_view t) {   // _RE_JINJA_BLOCK: \{[%{](.*?)[%}]\}  (DOTALL), groups joined by "\n"
    std::string out;
    bool first = true;
    std::size_t i = 0;
    while (i + 1 < t.size()) {
        if (t[i] == '{' && (t[i + 1] == '%' || t[i + 1] == '{')) {
            std::size_t j = i + 2;
            for (; j + 1 < t.size(); ++j)
                if ((t[j] == '%' || t[j] == '}') && t[j + 1] == '}') break;
            if (j + 1 < t.size()) {
                if (!first) out.push_back('\n');
                out.append(t.substr(i + 2, j - (i + 2)));
                first = false;
                i = j + 2;
                continue;
            }
        }
        ++i;
    }
    return out;
}

// (?<![\w.'"])thinking\b(?!['"])
bool bare_thinking(std::string_view code) {
    constexpr std::string_view w = "thinking";
    for (std::size_t i = code.find(w); i != std::string_view::npos; i = code.find(w, i + 1)) {
        if (i > 0) {
            const auto c = static_cast<unsigned char>(code[i - 1]);
            if (is_word(c) || c == '.' || c == '\'' || c == '"') continue;
        }
        const std::size_t e = i + w.size();
        if (!boundary_after(code, e)) continue;
        if (e < code.size() && (code[e] == '\'' || code[e] == '"')) continue;
        return true;
    }
    return false;
}

bool soft_switch(std::string_view t) { return has_then_boundary(t, "/no_think") || has_then_boundary(t, "/nothink"); }

std::optional<std::string> first_marker(std::string_view t) {
    static constexpr std::array<std::string_view, 10> kMarkers{"<think>", "</think>", "<|begin_of_thought|>", "<|end_of_thought|>",
                                                               "<reasoning>", "</reasoning>", "<|channel|>analysis", "<seed:think>",
                                                               "<|START_THINKING|>", "\xE2\x97\x81think\xE2\x96\xB7"};
    for (std::size_t i = 0; i < t.size(); ++i)
        for (const auto m : kMarkers)
            if (t.substr(i, m.size()) == m) return std::string(m);
    return std::nullopt;
}

constexpr std::array<std::string_view, 7> kEffortWords{"none", "minimal", "low", "medium", "high", "xhigh", "max"};

// Level words in quotes anywhere in a piece of text.
std::set<std::string> quoted_levels(std::string_view t) {
    std::set<std::string> found;
    for (std::size_t i = 0; i < t.size(); ++i) {   // ['"](word)['"]
        if (t[i] != '\'' && t[i] != '"') continue;
        for (const auto w : kEffortWords) {
            const std::size_t e = i + 1 + w.size();
            if (t.substr(i + 1, w.size()) == w && e < t.size() && (t[e] == '\'' || t[e] == '"')) {
                found.emplace(w);
                i = e;   // non-overlapping
                break;
            }
        }
    }
    return found;
}

// "Reasoning: <level>" anywhere in a piece of text.
std::set<std::string> stated_levels(std::string_view t) {
    std::set<std::string> found;
    constexpr std::string_view lead = "Reasoning:";
    for (std::size_t i = t.find(lead); i != std::string_view::npos; i = t.find(lead, i + 1)) {   // Reasoning:\s*(word)\b
        std::size_t j = i + lead.size();
        while (j < t.size() && is_ws(static_cast<unsigned char>(t[j]))) ++j;
        for (const auto w : kEffortWords) {
            if (t.substr(j, w.size()) == w && boundary_after(t, j + w.size())) {
                found.emplace(w);
                break;
            }
        }
    }
    return found;
}

// One {% ... %} or {{ ... }} of a template.
struct JinjaTag {
    bool statement = false;
    std::string code;                    // with every string literal emptied, so quoted words never count as names
    std::vector<std::string> literals;   // the string literals
};

// The tags of a template (comments left out) and the plain text between them.
std::pair<std::vector<JinjaTag>, std::string> split_template(std::string_view t) {
    std::vector<JinjaTag> tags;
    std::string plain;
    for (std::size_t i = 0; i < t.size();) {
        const char kind = t[i] == '{' && i + 1 < t.size() ? t[i + 1] : '\0';
        if (kind == '#') {
            const auto end = t.find("#}", i + 2);
            if (end == std::string_view::npos) break;
            i = end + 2;
            continue;
        }
        if (kind != '%' && kind != '{') {
            plain.push_back(t[i++]);
            continue;
        }
        JinjaTag tag;
        tag.statement = kind == '%';
        int depth = 0;   // dictionaries inside an expression: "}}" may close two of them
        for (i += 2; i < t.size(); ++i) {
            const char c = t[i];
            if (c == '\'' || c == '"') {
                std::string lit;
                for (++i; i < t.size() && t[i] != c; ++i) {
                    if (t[i] == '\\' && i + 1 < t.size()) ++i;
                    lit.push_back(t[i]);
                }
                tag.literals.push_back(std::move(lit));
                tag.code += "''";
                continue;
            }
            if (i + 1 < t.size() && t[i + 1] == '}' && (tag.statement ? c == '%' : c == '}' && depth == 0)) break;
            if (c == '{') ++depth;
            else if (c == '}' && depth > 0) --depth;
            tag.code.push_back(c);
        }
        i = std::min(t.size(), i + 2);
        tags.push_back(std::move(tag));
    }
    return {std::move(tags), std::move(plain)};
}

// "set NAME = expression" -> NAME and the expression; an empty name for anything else (also for ns.attribute).
std::pair<std::string, std::string_view> assignment(const JinjaTag& tag) {
    std::string_view c = text_strip(tag.code);
    if (!tag.statement) return {};
    while (!c.empty() && (c.front() == '-' || c.front() == '+' || is_ws(static_cast<unsigned char>(c.front())))) c.remove_prefix(1);
    if (!c.starts_with("set") || c.size() < 4 || !is_ws(static_cast<unsigned char>(c[3]))) return {};
    c = text_strip(c.substr(3));
    std::size_t n = 0;
    while (n < c.size() && is_word(static_cast<unsigned char>(c[n]))) ++n;
    const std::string_view rest = text_strip(c.substr(n));
    if (n == 0 || !rest.starts_with('=')) return {};
    return {std::string(c.substr(0, n)), text_strip(rest.substr(1))};
}

// The effort levels a template knows. Only words in tags that work with the effort count: its comparisons, the list or
// map it is looked up in, and a variable set from it. The same words elsewhere ('high' as an image detail, 'none' as a
// tool choice) are not levels. A template whose tags name fewer than two says what it can in its text.
std::set<std::string> effort_found(std::string_view t, const std::vector<JinjaTag>& tags, std::string_view plain) {
    std::vector<std::string> names;   // variables set from the effort
    const auto mentions = [&](std::string_view code) {
        return code.find("effort") != std::string_view::npos ||
               std::ranges::any_of(names, [&](const std::string& n) { return has_word(code, n); });
    };
    for (const auto& tag : tags) {
        const auto [name, value] = assignment(tag);
        std::size_t n = 0;
        while (n < value.size() && is_word(static_cast<unsigned char>(value[n]))) ++n;
        if (!name.empty() && n > 0 && mentions(value.substr(0, n)) && name.find("effort") == std::string::npos) names.push_back(name);
    }
    std::set<std::string> found;
    const auto add = [&](const JinjaTag& tag) {
        for (const auto& lit : tag.literals)
            if (std::ranges::find(kEffortWords, std::string_view(lit)) != kEffortWords.end()) found.insert(lit);
    };
    for (const auto& tag : tags) {
        if (mentions(tag.code)) {
            add(tag);
            continue;
        }
        const auto name = assignment(tag).first;   // {% set budgets = {'low': 1, ...} %} ... budgets[reasoning_effort]
        if (!name.empty() && std::ranges::any_of(tags, [&](const JinjaTag& o) { return mentions(o.code) && has_word(o.code, name); })) add(tag);
    }
    if (std::ranges::count_if(found, [](const auto& l) { return l != "none"; }) < 2) {
        found.merge(quoted_levels(plain));
        found.merge(stated_levels(t));
    }
    return found;
}

// The template tests enable_thinking (rather than only printing it): enable_thinking = false turns reasoning off.
bool tests_enable_thinking(const std::vector<JinjaTag>& tags) {
    return std::ranges::any_of(tags, [](const JinjaTag& t) {
        return has_word(t.code, "enable_thinking") && (has_word(t.code, "if") || has_word(t.code, "elif"));
    });
}

bool tools_in(std::string_view t) {
    if (has_word(t, "tools") || has_word(t, "tool_call") || has_word(t, "tool_calls") || has_word(t, "functions") || has_word(t, "ipython"))
        return true;
    for (const std::string_view lit : {"<tool_call>", "[TOOL_CALLS]", "<|tool_call|>", "[AVAILABLE_TOOLS]", "<|python_tag|>"})
        if (t.find(lit) != std::string_view::npos) return true;
    if (has_then_boundary(t, ".function")) return true;
    for (std::size_t i = t.find("function"); i != std::string_view::npos; i = t.find("function", i + 1)) {
        const std::size_t e = i + 8;
        if (i > 0 && (t[i - 1] == '\'' || t[i - 1] == '"') && e < t.size() && (t[e] == '\'' || t[e] == '"')) return true;
    }
    for (std::size_t i = t.find("<function"); i != std::string_view::npos; i = t.find("<function", i + 1)) {
        const std::size_t e = i + 9;
        if (e < t.size() && (t[e] == '=' || t[e] == '_' || t[e] == ' ')) return true;
    }
    return false;
}

std::pair<std::optional<Reasoning>, std::optional<bool>> detect_go(std::string_view tpl) {
    if (tpl.empty()) return {std::nullopt, std::nullopt};
    const bool tools = has_then_boundary(tpl, ".Tools") || has_then_boundary(tpl, ".ToolCalls");
    if (tpl.find(".ThinkLevel") != std::string_view::npos)
        return {make(true, "effort", default_levels(), "think", "template uses .ThinkLevel"), tools};
    if (has_then_boundary(tpl, ".Think") || has_then_boundary(tpl, ".IsThinkSet"))
        return {make(true, "toggle", {}, "think", "template uses .Think"), tools};
    return {std::nullopt, tools};
}

}   // namespace

std::pair<Reasoning, std::optional<bool>> detect_from_template(const std::optional<std::string>& tpl_in) {
    if (!tpl_in || text_strip(*tpl_in).empty()) return {make(false, "none", {}, "", "no chat template"), std::nullopt};
    const std::string_view tpl(*tpl_in);
    const bool tools = tools_in(tpl);
    const std::string code = jinja_code(tpl);
    const bool has_effort = has_word(tpl, "reasoning_effort");
    const bool has_enable = has_word(tpl, "enable_thinking");
    const bool has_soft = soft_switch(tpl);
    const bool has_kwarg = bare_thinking(code);
    const auto marker = first_marker(tpl);
    if (has_effort) {
        const auto [tags, plain] = split_template(tpl);
        const auto found = effort_found(tpl, tags, plain);
        std::vector<std::string> levels;
        for (const auto lv : kEffortWords)
            if (found.contains(std::string(lv)) && lv != "none") levels.emplace_back(lv);
        if (found.contains("none")) levels.insert(levels.begin(), "none");
        const auto non_none = std::ranges::count_if(levels, [](const auto& l) { return l != "none"; });
        if (non_none < 2) {
            std::vector<std::string> keep;
            for (const auto& l : levels)
                if (l == "none") keep.push_back(l);
            for (const auto d : kDefaultLevels) keep.emplace_back(d);
            levels = std::move(keep);
        }
        // Both controls: "off" is enable_thinking = false (such templates refuse an effort they do not know).
        const bool off_flag = has_enable && std::ranges::find(levels, "none") == levels.end() && tests_enable_thinking(tags);
        if (off_flag) levels.insert(levels.begin(), "none");
        std::string joined;
        for (std::size_t i = 0; i < levels.size(); ++i) joined += (i ? "/" : "") + levels[i];
        return {make(true, "effort", levels, off_flag ? "reasoning_effort, enable_thinking" : "reasoning_effort",
                     "template reads reasoning_effort (" + joined + ")" + (off_flag ? " and enable_thinking" : "")), tools};
    }
    if (has_enable)
        return {make(true, "toggle", {}, "enable_thinking", std::string("template reads enable_thinking") + (has_soft ? " and /no_think" : "")),
                tools};
    if (has_kwarg) return {make(true, "toggle", {}, "thinking", "template reads a `thinking` flag"), tools};
    if (has_soft) return {make(true, "toggle", {}, "/no_think", "template mentions the /no_think soft switch"), tools};
    if (marker) return {make(true, "always", {}, "", std::format("template emits {} with no off switch", *marker)), tools};
    return {make(false, "none", {}, "", "no reasoning markers in template"), tools};
}

// ---------------------------------------------------------------------------------------------- GGUF

namespace {

constexpr std::array<std::string_view, 11> kDimSuffixes{".context_length", ".block_count", ".embedding_length", ".attention.head_count",
                                                       ".attention.head_count_kv", ".vocab_size", ".attention.key_length",
                                                       ".attention.value_length", ".attention.sliding_window",
                                                       ".attention.sliding_window_pattern", ".attention.key_length_swa"};
constexpr std::array<std::string_view, 4> kWantPrefixes{"general.", "tokenizer.chat_template", "clip.", "mtmd."};
constexpr std::uint32_t kTString = 8, kTArray = 9;

Error bad(std::string message) { return Error{"invalid", std::move(message), 400}; }

int scalar_size(std::uint32_t t) noexcept {
    switch (t) {
    case 0: case 1: case 7: return 1;
    case 2: case 3: return 2;
    case 4: case 5: case 6: return 4;
    case 10: case 11: case 12: return 8;
    default: return 0;
    }
}

class Reader {
public:
    explicit Reader(std::string_view b) : b_(b) {}
    [[nodiscard]] Status need(std::uint64_t n) const {
        if (n > b_.size() || pos_ > b_.size() - n) return std::unexpected(bad("truncated GGUF header"));
        return {};
    }
    template <class T>
    [[nodiscard]] Result<T> read() {
        if (auto st = need(sizeof(T)); !st) return std::unexpected(st.error());
        T v{};
        std::array<char, sizeof(T)> raw{};
        std::ranges::copy(b_.substr(pos_, sizeof(T)), raw.begin());   // little-endian file, little-endian host
        v = std::bit_cast<T>(raw);
        pos_ += sizeof(T);
        return v;
    }
    [[nodiscard]] Status skip(std::uint64_t n) {
        if (auto st = need(n); !st) return st;
        pos_ += static_cast<std::size_t>(n);
        return {};
    }
    [[nodiscard]] Result<std::string> string(bool keep) {
        auto n = read<std::uint64_t>();
        if (!n) return std::unexpected(n.error());
        if (*n > kGgufMaxString) return std::unexpected(bad(std::format("absurd GGUF string length {}", *n)));
        if (auto st = need(*n); !st) return std::unexpected(st.error());
        std::string s = keep ? repair_utf8(b_.substr(pos_, static_cast<std::size_t>(*n))) : std::string();
        pos_ += static_cast<std::size_t>(*n);
        return s;
    }
    std::size_t pos_ = 0;

private:
    std::string_view b_;
};

Result<Json> scalar(Reader& r, std::uint32_t t) {
    auto wrap = [](auto res) -> Result<Json> {
        if (!res) return std::unexpected(res.error());
        return Json(*res);
    };
    switch (t) {
    case 0: { auto v = r.read<std::uint8_t>(); if (!v) return std::unexpected(v.error()); return Json(static_cast<int>(*v)); }
    case 1: { auto v = r.read<std::int8_t>(); if (!v) return std::unexpected(v.error()); return Json(static_cast<int>(*v)); }
    case 2: { auto v = r.read<std::uint16_t>(); if (!v) return std::unexpected(v.error()); return Json(static_cast<int>(*v)); }
    case 3: { auto v = r.read<std::int16_t>(); if (!v) return std::unexpected(v.error()); return Json(static_cast<int>(*v)); }
    case 4: { auto v = r.read<std::uint32_t>(); if (!v) return std::unexpected(v.error()); return Json(static_cast<long long>(*v)); }
    case 5: { auto v = r.read<std::int32_t>(); if (!v) return std::unexpected(v.error()); return Json(static_cast<long long>(*v)); }
    case 6: { auto v = r.read<float>(); if (!v) return std::unexpected(v.error()); return Json(static_cast<double>(*v)); }
    case 7: { auto v = r.read<std::uint8_t>(); if (!v) return std::unexpected(v.error()); return Json(*v != 0); }
    case 10: { auto v = r.read<std::uint64_t>(); if (!v) return std::unexpected(v.error()); return Json(static_cast<unsigned long long>(*v)); }
    case 11: { auto v = r.read<std::int64_t>(); if (!v) return std::unexpected(v.error()); return Json(static_cast<long long>(*v)); }
    case 12: return wrap(r.read<double>());
    default: return std::unexpected(bad(std::format("unknown GGUF value type {}", t)));
    }
}

Result<Json> value(Reader& r, std::uint32_t vtype, bool keep, std::uint64_t limit, std::size_t depth) {
    if (depth > kGgufMaxNesting) return std::unexpected(bad("GGUF arrays are nested too deeply"));
    if (scalar_size(vtype) != 0) return scalar(r, vtype);
    if (vtype == kTString) {
        auto s = r.string(keep);
        if (!s) return std::unexpected(s.error());
        return keep ? Json(std::move(*s)) : Json();
    }
    if (vtype != kTArray) return std::unexpected(bad(std::format("unknown GGUF value type {}", vtype)));
    auto et = r.read<std::uint32_t>();
    if (!et) return std::unexpected(et.error());
    auto count = r.read<std::uint64_t>();
    if (!count) return std::unexpected(count.error());
    if (*count > kGgufMaxArray) return std::unexpected(bad(std::format("absurd GGUF array length {}", *count)));
    const bool load = keep && *count <= limit;
    if (const int n = scalar_size(*et); n != 0) {
        const std::uint64_t bytes = static_cast<std::uint64_t>(n) * *count;   // <= 8 * 2^28
        if (auto st = r.need(bytes); !st) return std::unexpected(st.error());
        if (load) {
            Json vals = Json::array();
            for (std::uint64_t i = 0; i < *count; ++i) {
                auto v = scalar(r, *et);
                if (!v) return std::unexpected(v.error());
                vals.push_back(std::move(*v));
            }
            return vals;
        }
        if (auto st = r.skip(bytes); !st) return std::unexpected(st.error());
    } else if (*et == kTString) {
        Json vals = Json::array();
        for (std::uint64_t i = 0; i < *count; ++i) {
            auto s = r.string(load);
            if (!s) return std::unexpected(s.error());
            if (load) vals.push_back(std::move(*s));
        }
        if (load) return vals;
    } else if (*et == kTArray) {
        Json vals = Json::array();
        for (std::uint64_t i = 0; i < *count; ++i) {
            auto v = value(r, kTArray, load, limit, depth + 1);
            if (!v) return std::unexpected(v.error());
            if (load) vals.push_back(std::move(*v));
        }
        if (load) return vals;
    } else {
        return std::unexpected(bad(std::format("unknown GGUF array element type {}", *et)));
    }
    if (!keep) return Json();
    return Json::object({{"__array__", static_cast<long long>(*et)}, {"count", static_cast<unsigned long long>(*count)}});
}

// RAII read-only mapping of a file (C API boundary).
#if ASTRALA_WINDOWS
// Windows: a read-only view of a read-only section (CreateFileMappingW PAGE_READONLY + MapViewOfFile FILE_MAP_READ):
// the shared, copy-nothing mapping the POSIX MAP_SHARED / PROT_READ one is. The file is opened shared for read, write
// and delete so a running engine holding it is not disturbed; handles are not inherited.
class Mapping {
public:
    Mapping() = default;
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    ~Mapping() {
        if (addr_ != nullptr) ::UnmapViewOfFile(addr_);
    }
    [[nodiscard]] Status open(const std::filesystem::path& p) {
        const HANDLE f = ::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return fail("io", "The model file could not be opened.");
        BY_HANDLE_FILE_INFORMATION info{};
        if (::GetFileType(f) != FILE_TYPE_DISK || ::GetFileInformationByHandle(f, &info) == 0 ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            ::CloseHandle(f);
            return fail("io", "The model file could not be read.");
        }
        const std::uint64_t size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        size_ = static_cast<std::size_t>(size);
        if (size_ < 24) {
            ::CloseHandle(f);
            return std::unexpected(bad("not a GGUF file (too small)"));
        }
        const HANDLE section = ::CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
        ::CloseHandle(f);
        if (section == nullptr) return fail("io", "The model file could not be mapped.");
        void* a = ::MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
        ::CloseHandle(section);   // the view keeps the section alive
        if (a == nullptr) return fail("io", "The model file could not be mapped.");
        addr_ = a;
        return {};
    }
    [[nodiscard]] std::string_view bytes() const noexcept {
        return {static_cast<const char*>(addr_), size_};   // documented C API boundary: MapViewOfFile returns void*
    }

private:
    void* addr_ = nullptr;
    std::size_t size_ = 0;
};
#else
class Mapping {
public:
    Mapping() = default;
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    ~Mapping() {
        if (addr_ != nullptr) munmap(addr_, size_);
    }
    [[nodiscard]] Status open(const std::filesystem::path& p) {
        const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return fail("io", "The model file could not be opened.");
        struct stat st {};
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            return fail("io", "The model file could not be read.");
        }
        size_ = static_cast<std::size_t>(st.st_size);
        if (size_ < 24) {
            ::close(fd);
            return std::unexpected(bad("not a GGUF file (too small)"));
        }
        // Read-only and SHARED, never MAP_PRIVATE. A running llama-server wires the model's file pages for Metal; a
        // private (copy-on-write) mapping of that same file in another process cannot share wired pages lazily, so
        // macOS copies the whole file into anonymous memory (36 GB for Qwen4-35B Q4_K_M, measured 2026-12-10: the Mac
        // fell to 0.1 GB free a few seconds after the first model-info read). A shared read-only mapping copies nothing.
        void* a = mmap(nullptr, size_, PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (a == MAP_FAILED) return fail("io", "The model file could not be mapped.");
        addr_ = a;
        return {};
    }
    [[nodiscard]] std::string_view bytes() const noexcept {
        return {static_cast<const char*>(addr_), size_};   // documented C API boundary: mmap returns void*
    }

private:
    void* addr_ = nullptr;
    std::size_t size_ = 0;
};
#endif

}   // namespace

Result<Json> parse_gguf_metadata(std::string_view bytes, std::uint64_t max_array) {
    if (bytes.size() < 24) return std::unexpected(bad("not a GGUF file (too small)"));
    if (bytes.substr(0, 4) != "GGUF") return std::unexpected(bad("not a GGUF file (bad magic)"));
    Reader r(bytes);
    r.pos_ = 4;
    auto version = r.read<std::uint32_t>();
    if (!version) return std::unexpected(version.error());
    if (*version != 2 && *version != 3) return std::unexpected(bad(std::format("unsupported GGUF version {}", *version)));
    auto tensors = r.read<std::uint64_t>();
    auto kvs = tensors ? r.read<std::uint64_t>() : Result<std::uint64_t>(std::unexpected(tensors.error()));
    if (!kvs) return std::unexpected(kvs.error());
    if (*kvs > kGgufMaxKv) return std::unexpected(bad(std::format("absurd GGUF kv count {}", *kvs)));
    Json out = Json::object({{"__gguf__", Json::object({{"version", static_cast<long long>(*version)},
                                                         {"tensor_count", static_cast<unsigned long long>(*tensors)},
                                                         {"kv_count", static_cast<unsigned long long>(*kvs)}})}});
    for (std::uint64_t i = 0; i < *kvs; ++i) {
        auto key = r.string(true);
        if (!key) return std::unexpected(key.error());
        auto vt = r.read<std::uint32_t>();
        if (!vt) return std::unexpected(vt.error());
        const bool dim = std::ranges::any_of(kDimSuffixes, [&](auto s) { return key->ends_with(s); });
        const bool keep = dim || *key == "general.architecture" || std::ranges::any_of(kWantPrefixes, [&](auto p) { return key->starts_with(p); });
        const std::uint64_t limit = dim ? std::max(max_array, kGgufDimArrayLimit) : max_array;
        auto v = value(r, *vt, keep, limit, 0);
        if (!v) return std::unexpected(v.error());
        if (keep) out.set(*key, std::move(*v));
    }
    return out;
}

Result<Json> read_gguf_metadata(const std::filesystem::path& path, std::uint64_t max_array) {
    Mapping m;
    if (auto st = m.open(path); !st) return std::unexpected(st.error());
    return parse_gguf_metadata(m.bytes(), max_array);
}

namespace {

// Records the layers whose KV cache is a sliding window: swa[i] for layer i. Nothing is recorded without a window.
void set_sliding(Json& a, const std::vector<bool>& swa, std::optional<std::int64_t> window, std::optional<std::int64_t> head_dim_swa) {
    const auto n = std::ranges::count(swa, true);
    if (n == 0 || !window) return;
    a.set("sliding_window", static_cast<long long>(*window));
    a.set("n_layer_swa", static_cast<long long>(n));
    if (head_dim_swa) a.set("head_dim_swa", static_cast<long long>(*head_dim_swa));
    if (a["n_head_kv"].is_array()) {   // heads per layer: how many of them are in windowed layers
        std::int64_t heads = 0;
        for (std::size_t i = 0; i < std::min(swa.size(), a["n_head_kv"].size()); ++i)
            if (swa[i]) heads += std::max<std::int64_t>(0, a["n_head_kv"][i].int_or(0));
        a.set("n_head_kv_swa", static_cast<long long>(heads));
    }
}

Json arch_from_kv(const Json& kv, const Json& arch_name) {
    Json a = Json::object();
    const bool named = arch_name.truthy() && arch_name.is_string();
    if (arch_name.truthy()) a.set("architecture", arch_name);
    auto pick = [&](std::string_view suffix) -> const Json* {
        if (named) {
            if (const Json* v = kv.find(std::format("{}.{}", arch_name.str(), suffix))) return v;
        }
        const std::string dotted = std::format(".{}", suffix);
        for (const auto& [k, v] : kv.members())
            if (k.ends_with(dotted) && !k.starts_with("clip.") && !k.starts_with("general.")) return &v;
        return nullptr;
    };
    static constexpr std::pair<std::string_view, std::string_view> kFields[] = {
        {"n_layer", "block_count"}, {"n_embd", "embedding_length"}, {"n_head", "attention.head_count"},
        {"n_head_kv", "attention.head_count_kv"}, {"n_ctx_train", "context_length"}, {"head_dim", "attention.key_length"},
        {"n_vocab", "vocab_size"}};
    for (const auto& [name, suffix] : kFields) {
        const Json* v = pick(suffix);
        if (v == nullptr || v->is_null() || v->is_object()) continue;
        Json val = *v;
        if (v->is_array()) {
            Json ints = Json::array();
            for (const auto& x : v->items())
                if (x.is_number() || x.is_bool()) ints.push_back(static_cast<long long>(x.is_bool() ? (x.bool_or(false) ? 1 : 0) : (x.is_int() ? x.int_or(0) : static_cast<std::int64_t>(std::trunc(x.double_or(0))))));
            if (ints.size() == 0) continue;
            const bool same = std::ranges::all_of(ints.items(), [&](const Json& x) { return x == ints[0]; });
            val = same ? ints[0] : ints;
        }
        a.set(name, std::move(val));
    }
    // attention.sliding_window_pattern: true per windowed layer, or a number n (every n-th layer is global). Without a
    // pattern the header does not say which layers are windowed (or whether any is), so all count in full.
    const Json* window = pick("attention.sliding_window");
    const Json* pattern = pick("attention.sliding_window_pattern");
    if (window != nullptr && pattern != nullptr) {
        const auto layers = static_cast<std::size_t>(std::min<std::int64_t>(to_int(a["n_layer"]).value_or(0), 4096));
        std::vector<bool> swa(layers, false);
        if (pattern->is_array()) {
            for (std::size_t i = 0; i < std::min(layers, pattern->size()); ++i) swa[i] = (*pattern)[i].truthy();
        } else if (const auto every = to_int(*pattern); every && *every > 1) {
            for (std::size_t i = 0; i < layers; ++i) swa[i] = static_cast<std::int64_t>(i) % *every != *every - 1;
        }
        const Json* dim = pick("attention.key_length_swa");
        set_sliding(a, swa, to_int(*window), dim != nullptr ? to_int(*dim) : std::nullopt);
    }
    static constexpr std::pair<std::string_view, std::string_view> kGeneral[] = {
        {"general.size_label", "params"}, {"general.parameter_count", "params"}, {"general.name", "name"}};
    for (const auto& [gk, name] : kGeneral) {
        const Json* v = kv.find(gk);
        if (v != nullptr && !a.contains(name) && !v->is_object()) a.set(name, *v);
    }
    return a;
}

}   // namespace

Result<ModelInfo> from_gguf(const std::filesystem::path& path, const std::optional<std::filesystem::path>& mmproj) {
    auto kv = read_gguf_metadata(path);
    if (!kv) return std::unexpected(kv.error());
    ModelInfo info;
    info.sources = {"gguf"};
    info.arch = arch_from_kv(*kv, (*kv)["general.architecture"]);
    if (info.arch["n_head"].is_array() && info.arch["n_layer"].truthy()) {
        std::optional<std::int64_t> best;
        for (const auto& h : info.arch["n_head"].items())
            if (h.truthy()) best = std::max(best.value_or(h.int_or(0)), h.int_or(0));
        info.arch.set("n_head", best ? Json(static_cast<long long>(*best)) : Json());
    }
    info.context_max = to_int(info.arch["n_ctx_train"]);
    if ((*kv)["tokenizer.chat_template"].is_string()) info.template_ = (*kv)["tokenizer.chat_template"].str();
    std::tie(info.reasoning, info.tools) = detect_from_template(info.template_);
    info.vision = false;
    info.audio = false;
    if (mmproj) {
        info.vision = true;
        auto mkv = read_gguf_metadata(*mmproj);
        const Json m = mkv ? *mkv : Json::object();
        if (m["clip.has_vision_encoder"].is_bool() && !m["clip.has_vision_encoder"].bool_or(true)) info.vision = false;
        bool audio = m["clip.has_audio_encoder"].truthy();
        for (const auto& [k, v] : m.members())
            if (k.starts_with("clip.audio.")) audio = true;
        if (audio) info.audio = true;
        info.sources.emplace_back("mmproj");
    }
    return info;
}

// ---------------------------------------------------------------------------------------------- MLX / HF folders

namespace {

std::optional<Json> load_json(const std::filesystem::path& p) {
    auto text = read_file(p, kModelConfigMaxBytes);
    if (!text) return std::nullopt;
    auto j = Json::parse(*text);
    if (!j) return std::nullopt;
    return std::move(*j);
}

std::optional<std::string> pick_template(const Json& t, int depth = 0) {
    if (depth > 8) return std::nullopt;
    if (t.is_string()) return t.str().empty() ? std::nullopt : std::optional(t.str());
    if (t.is_array()) {
        std::vector<std::pair<std::optional<std::string>, Json>> named;   // dict comprehension, insertion ordered
        for (const auto& x : t.items()) {
            if (!x.is_object()) continue;
            std::optional<std::string> key;
            const Json& n = x["name"];
            if (n.is_string()) key = n.str();
            else if (!n.is_null()) key = n.dump();
            auto it = std::ranges::find_if(named, [&](const auto& e) { return e.first == key; });
            if (it != named.end()) it->second = x["template"];
            else named.emplace_back(key, x["template"]);
        }
        for (const std::optional<std::string>& want : {std::optional<std::string>("default"), std::optional<std::string>()}) {
            auto it = std::ranges::find_if(named, [&](const auto& e) { return e.first == want; });
            if (it != named.end() && it->second.is_string()) return it->second.str();
        }
        for (const auto& [k, v] : named)
            if (v.is_string()) return v.str();
    }
    if (t.is_object() && (t["chat_template"].is_string() || t["chat_template"].is_array())) return pick_template(t["chat_template"], depth + 1);
    return std::nullopt;
}

}   // namespace

ModelInfo from_mlx_dir(const std::filesystem::path& d) {
    ModelInfo info;
    info.sources = {"config"};
    Json cfg = load_json(d / "config.json").value_or(Json::object());
    if (!cfg.is_object()) cfg = Json::object();
    const Json text = cfg["text_config"].is_object() ? cfg["text_config"] : Json::object();
    const Json llm = cfg["llm_config"].is_object() ? cfg["llm_config"] : Json::object();
    auto get = [&](std::initializer_list<std::string_view> keys) -> Json {
        for (const Json* src : std::array<const Json*, 3>{&cfg, &text, &llm})
            for (const auto k : keys)
                if (const Json* v = src->find(k); v != nullptr && !v->is_null()) return *v;
        return Json();
    };
    for (const std::string_view k : {"max_position_embeddings", "n_positions", "max_seq_len", "max_sequence_length", "seq_length", "n_ctx"}) {
        if (auto n = to_int(get({k}))) {
            info.context_max = n;
            break;
        }
    }
    Json tok = load_json(d / "tokenizer_config.json").value_or(Json::object());
    if (!tok.is_object()) tok = Json::object();
    if (!info.context_max) {
        const Json& mml = tok["model_max_length"];
        if (mml.is_number() && mml.double_or(0) > 0 && mml.double_or(0) < 1e15)
            info.context_max = static_cast<std::int64_t>(std::trunc(mml.double_or(0)));
    }
    std::optional<std::string> tpl;
    std::error_code ec;
    if (std::filesystem::is_regular_file(d / "chat_template.jinja", ec)) {
        if (auto t = read_file(d / "chat_template.jinja", kModelConfigMaxBytes)) tpl = repair_utf8(*t);
        if (tpl && tpl->empty()) tpl.reset();
    }
    if (!tpl) tpl = pick_template(tok["chat_template"]);
    if (!tpl) {
        if (auto ct = load_json(d / "chat_template.json")) tpl = pick_template(*ct);
    }
    info.template_ = tpl;
    std::tie(info.reasoning, info.tools) = detect_from_template(tpl);
    if (std::filesystem::is_regular_file(d / "generation_config.json", ec)) info.sources.emplace_back("generation_config");
    info.vision = cfg["vision_config"].truthy() || std::filesystem::is_regular_file(d / "preprocessor_config.json", ec) ||
                  std::filesystem::is_regular_file(d / "processor_config.json", ec);
    bool audio = false;
    for (const std::string_view k : {"audio_config", "audio_token_id", "audio_token_index"})
        if ((cfg.contains(k) && !cfg[k].is_null()) || (text.contains(k) && !text[k].is_null())) audio = true;
    info.audio = audio;
    Json a = Json::object();
    const Json& mt = cfg["model_type"].truthy() ? cfg["model_type"] : text["model_type"];
    if (mt.truthy()) a.set("architecture", mt);
    static constexpr std::pair<std::string_view, std::array<std::string_view, 3>> kFields[] = {
        {"n_layer", {"num_hidden_layers", "n_layer", "num_layers"}}, {"n_embd", {"hidden_size", "n_embd", "d_model"}},
        {"n_head", {"num_attention_heads", "n_head", ""}}, {"n_head_kv", {"num_key_value_heads", "n_head_kv", ""}},
        {"head_dim", {"head_dim", "", ""}}, {"n_vocab", {"vocab_size", "", ""}}};
    for (const auto& [name, keys] : kFields) {
        Json v;
        for (const Json* src : std::array<const Json*, 3>{&cfg, &text, &llm}) {
            bool hit = false;
            for (const auto k : keys) {
                if (k.empty()) continue;
                if (const Json* x = src->find(k); x != nullptr && !x->is_null()) {
                    v = *x;
                    hit = true;
                    break;
                }
            }
            if (hit) break;
        }
        if (auto n = to_int(v)) a.set(name, static_cast<long long>(*n));
    }
    if (!a.contains("n_head_kv") && a.contains("n_head")) a.set("n_head_kv", a["n_head"]);
    if (info.context_max) a.set("n_ctx_train", static_cast<long long>(*info.context_max));
    std::vector<bool> swa;
    const Json layer_types = get({"layer_types"});
    for (const auto& t : layer_types.items()) swa.push_back(t.is_string() && t.str() == "sliding_attention");
    set_sliding(a, swa, to_int(get({"sliding_window"})), std::nullopt);
    const Json& q = cfg["quantization"].truthy() ? cfg["quantization"] : cfg["quantization_config"];
    if (q.is_object() && q["bits"].truthy()) a.set("quant_bits", q["bits"]);
    info.arch = std::move(a);
    return info;
}

// ---------------------------------------------------------------------------------------------- servers

namespace {
std::optional<std::int64_t> num_ctx_param(std::string_view p) {   // ^\s*num_ctx\s+(\d+)  (MULTILINE)
    for (std::size_t start = 0; start <= p.size();) {
        std::size_t i = start;
        while (i < p.size() && is_ws(static_cast<unsigned char>(p[i]))) ++i;
        if (p.substr(i, 7) == "num_ctx") {
            std::size_t j = i + 7, ws = 0;
            while (j < p.size() && is_ws(static_cast<unsigned char>(p[j]))) ++j, ++ws;
            std::size_t k = j;
            while (k < p.size() && p[k] >= '0' && p[k] <= '9') ++k;
            std::int64_t n = 0;
            if (ws > 0 && k > j && std::from_chars(p.data() + j, p.data() + k, n).ec == std::errc()) return n;
        }
        const auto nl = p.find('\n', start);
        if (nl == std::string_view::npos) break;
        start = nl + 1;
    }
    return std::nullopt;
}

std::set<std::string> lower_set(const Json& list) {
    std::set<std::string> s;
    for (const auto& c : list.items()) s.insert(lower(c.is_string() ? c.str() : c.dump()));
    return s;
}
}   // namespace

ModelInfo from_ollama_show(const Json& obj) {
    ModelInfo info;
    info.sources = {"ollama-show"};
    const Json mi = obj["model_info"].is_object() ? obj["model_info"] : Json::object();
    const Json details = obj["details"].is_object() ? obj["details"] : Json::object();
    const Json arch_name = mi["general.architecture"].truthy() ? mi["general.architecture"] : details["family"];
    info.arch = arch_from_kv(mi, arch_name);
    info.context_max = to_int(info.arch["n_ctx_train"]);
    if (obj["parameters"].is_string()) info.context_default = num_ctx_param(obj["parameters"].str());
    if (details["parameter_size"].truthy() && !info.arch.contains("params")) info.arch.set("params", details["parameter_size"]);
    if (details["quantization_level"].truthy()) info.arch.set("quant", details["quantization_level"]);
    const std::string tpl = obj["template"].is_string() ? obj["template"].str() : std::string();
    if (!tpl.empty()) info.template_ = tpl;
    auto [tr, ttools] = detect_go(tpl);
    const Json& caps = obj["capabilities"];
    if (caps.is_array()) {
        const auto cs = lower_set(caps);
        info.tools = cs.contains("tools");
        info.vision = cs.contains("vision");
        info.audio = cs.contains("audio");
        if (cs.contains("thinking")) {
            info.reasoning = tr.value_or(make(true, "toggle", {}, "think", "ollama reports the thinking capability"));
            info.reasoning.evidence = std::string("ollama: thinking capability") + (info.reasoning.mode == "effort" ? ", template uses .ThinkLevel" : "");
        } else {
            info.reasoning = make(false, "none", {}, "", "ollama: no thinking capability");
        }
    } else {
        info.tools = ttools;
        info.reasoning = tr.value_or(make(false, "none", {}, "", "ollama template has no .Think"));
    }
    if (obj.contains("projector_info") && !info.vision) info.vision = true;
    return info;
}

ModelInfo from_llamacpp_props(const Json& obj) {
    ModelInfo info;
    info.sources = {"props"};
    const Json& dgs = obj["default_generation_settings"];
    info.context_default = to_int(dgs["n_ctx"].truthy() ? dgs["n_ctx"] : obj["n_ctx"]);
    if (obj["chat_template"].is_string() && !obj["chat_template"].str().empty()) info.template_ = obj["chat_template"].str();
    std::tie(info.reasoning, info.tools) = detect_from_template(info.template_);
    const Json& caps = obj["chat_template_caps"];
    if (caps.is_object()) {
        std::vector<bool> tc;
        for (const std::string_view k : {"supports_tool_calls", "supports_tools"})
            if (caps.contains(k)) tc.push_back(caps[k].truthy());
        if (!tc.empty()) info.tools = std::ranges::any_of(tc, [](bool b) { return b; });
    }
    if (obj["modalities"].is_object()) {
        info.vision = obj["modalities"]["vision"].truthy();
        info.audio = obj["modalities"]["audio"].truthy();
    }
    if (obj["model_path"].truthy()) info.arch.set("model_path", obj["model_path"]);
    if (obj["model_alias"].truthy()) info.arch.set("name", obj["model_alias"]);
    return info;
}

ModelInfo from_lmstudio_model(const Json& obj) {
    ModelInfo info;
    info.sources = {"lmstudio"};
    info.context_max = to_int(obj["max_context_length"]);
    info.context_default = to_int(obj["loaded_context_length"]);
    const Json& kind = obj["type"];
    if (kind.truthy()) info.arch.set("kind", kind);
    if (obj["arch"].truthy()) info.arch.set("architecture", obj["arch"]);
    if (obj["quantization"].truthy()) info.arch.set("quant", obj["quantization"]);
    info.vision = kind.is_string() && kind.str() == "vlm";
    if (obj["capabilities"].is_array()) {
        const auto cs = lower_set(obj["capabilities"]);
        info.tools = cs.contains("tool_use") || cs.contains("tools");
        if (cs.contains("reasoning") || cs.contains("thinking")) info.reasoning = make(true, "toggle", {}, "", "LM Studio reports reasoning");
        if (cs.contains("vision")) info.vision = true;
    }
    if (kind.is_string() && kind.str() == "embeddings") {
        info.tools = false;
        info.vision = false;
        info.reasoning = make(false, "none", {}, "", "embedding model");
    }
    return info;
}

ModelInfo from_openai_model(const Json& obj) {
    ModelInfo info;
    info.sources = {"openai-models"};
    const Json meta = obj["meta"].is_object() ? obj["meta"] : Json::object();
    const Json top = obj["top_provider"].is_object() ? obj["top_provider"] : Json::object();
    if (auto n = to_int(obj["max_model_len"])) info.context_max = info.context_default = n;
    for (const Json* v : {&obj["context_length"], &obj["context_window"], &obj["max_context_length"], &meta["n_ctx_train"], &top["context_length"]})
        if (!info.context_max && to_int(*v)) info.context_max = to_int(*v);
    if (to_int(obj["loaded_context_length"]) || to_int(meta["n_ctx"])) {
        info.context_default = to_int(obj["loaded_context_length"]) ? to_int(obj["loaded_context_length"]) : to_int(meta["n_ctx"]);
    }
    for (const auto& [k, name] : {std::pair<std::string_view, std::string_view>{"n_embd", "n_embd"}, {"n_params", "params"}, {"n_vocab", "n_vocab"}})
        if (meta.contains(k) && !meta[k].is_null()) info.arch.set(name, meta[k]);
    if (meta["n_ctx_train"].truthy()) info.arch.set("n_ctx_train", meta["n_ctx_train"]);
    std::set<std::string> cs;
    const Json& caps = obj["capabilities"];
    if (caps.is_array()) cs = lower_set(caps);
    else if (caps.is_object())
        for (const auto& [k, v] : caps.members())
            if (v.truthy()) cs.insert(lower(k));
    if (obj["supported_parameters"].is_array())
        for (const auto& c : lower_set(obj["supported_parameters"])) cs.insert(c);
    const Json archd = obj["architecture"].is_object() ? obj["architecture"] : Json::object();
    const auto mods = lower_set(archd["input_modalities"]);
    if (!cs.empty() || !mods.empty()) {
        if (!cs.empty())
            info.tools = cs.contains("tools") || cs.contains("tool_use") || cs.contains("function_calling") || cs.contains("tool_calls");
        else
            info.tools = std::nullopt;
        if (cs.contains("vision") || cs.contains("image") || mods.contains("image")) info.vision = true;
        if (cs.contains("audio") || mods.contains("audio")) info.audio = true;
        if (cs.contains("reasoning_effort"))
            info.reasoning = make(true, "effort", default_levels(), "reasoning_effort", "server lists reasoning_effort");
        else if (cs.contains("reasoning") || cs.contains("thinking") || cs.contains("include_reasoning"))
            info.reasoning = make(true, "toggle", {}, "", "server lists reasoning");
    }
    return info;
}

// ---------------------------------------------------------------------------------------------- runtime

ModelInfo observe(const ModelInfo& info, bool saw_reasoning, bool saw_tool_call) {
    ModelInfo out = info;
    bool changed = false;
    if (saw_reasoning && !out.reasoning.supported) {
        const std::string mode = (out.template_ && !out.template_->empty() && out.reasoning.mode == "none") ? "always" : "toggle";
        out.reasoning = make(true, mode, {}, out.reasoning.control,
                             std::string("observed reasoning output") + (mode == "always" ? " (template has no switch)" : ""));
        changed = true;
    }
    if (saw_tool_call && out.tools != std::optional<bool>(true)) {
        out.tools = true;
        changed = true;
    }
    if (changed && !out.has_source("observed")) out.sources.emplace_back("observed");
    return out;
}

namespace {

int rank_of(std::string_view lv) {
    int i = 0;
    for (const std::string_view e : kEffortOrder) {
        if (e == lv) return i;
        ++i;
    }
    return -1;
}

std::string clamp_level(std::string_view req, const std::vector<std::string>& levels) {
    std::vector<std::string> avail;
    for (const auto& l : levels)
        if (rank_of(l) >= 0 && l != "none") avail.push_back(l);
    if (avail.empty()) avail = default_levels();
    if (std::ranges::find(avail, req) != avail.end()) return std::string(req);
    // "xhigh" was the app's highest setting before "max": it stays the most a model has.
    if (req == "xhigh" && std::ranges::find(avail, "max") != avail.end()) return "max";
    const int target = rank_of(req) >= 0 ? rank_of(req) : rank_of("medium");
    return *std::ranges::min_element(avail, [&](const std::string& a, const std::string& b) {
        return std::pair{std::abs(rank_of(a) - target), rank_of(a)} < std::pair{std::abs(rank_of(b) - target), rank_of(b)};
    });
}

}   // namespace

Json reasoning_params(const ModelInfo& info, std::string_view requested_in) {
    static const std::map<std::string, std::string, std::less<>> kAliases{
        {"off", "off"}, {"none", "off"}, {"false", "off"}, {"0", "off"}, {"", "off"}, {"on", "high"}, {"true", "high"},
        {"minimal", "minimal"}, {"low", "low"}, {"medium", "medium"}, {"high", "high"}, {"xhigh", "xhigh"}, {"max", "max"}};
    const std::string requested(requested_in.empty() ? std::string_view("off") : requested_in);
    const auto it = kAliases.find(lower(text_strip(requested)));
    const std::string req = it != kAliases.end() ? it->second : "medium";
    const Reasoning& r = info.reasoning;
    Json res = Json::object({{"send", false}, {"effective", "off"}, {"enable_thinking", Json()}, {"reasoning_effort", Json()}, {"note", ""}});
    if (!r.supported || r.mode == "none") {
        res.set("note", "model does not support reasoning; nothing sent");
        return res;
    }
    if (r.mode == "always") {
        res.set("effective", "on");
        res.set("note", req == "off" ? "this model always reasons; it cannot be turned off" : "this model always reasons; effort is not adjustable");
        return res;
    }
    if (r.mode == "toggle") {
        res.set("send", true);
        if (req == "off") {
            res.set("enable_thinking", false);
            res.set("note", "reasoning off");
        } else {
            res.set("enable_thinking", true);
            res.set("effective", "on");
            res.set("note", std::format("model only supports on/off; '{}' mapped to on", requested));
        }
        return res;
    }
    res.set("send", true);
    if (req == "off") {
        if (std::ranges::find(r.levels, "none") != r.levels.end()) {
            if (r.control.find("enable_thinking") != std::string::npos) res.set("enable_thinking", false);
            else res.set("reasoning_effort", "none");
            res.set("note", "reasoning off");
            return res;
        }
        const std::string lv = clamp_level(std::ranges::find(r.levels, "minimal") != r.levels.end() ? "minimal" : "low", r.levels);
        res.set("reasoning_effort", lv);
        res.set("effective", lv);
        res.set("note", std::format("this model cannot fully disable reasoning; using the lowest level ({})", lv));
        return res;
    }
    const std::string lv = clamp_level(req, r.levels);
    res.set("reasoning_effort", lv);
    res.set("effective", lv);
    const bool top = (req == "max" && lv == "xhigh") || (req == "xhigh" && lv == "max");   // the most either way
    res.set("note", lv == req || top ? std::string() : std::format("'{}' not offered by this model; using {}", requested, lv));
    return res;
}

std::optional<std::int64_t> estimate_context_memory(const ModelInfo& info, std::int64_t n_ctx, int kv_bits) {
    const Json& a = info.arch;
    const auto n_layer = to_int(a["n_layer"]);
    const Json kv = a.contains("n_head_kv") ? a["n_head_kv"] : a["n_head"];
    auto head_dim = to_int(a["head_dim"]);
    if (!head_dim) {
        const auto n_embd = to_int(a["n_embd"]);
        Json nh = a["n_head"];
        if (nh.is_array()) {
            std::optional<std::int64_t> mx;
            for (const auto& x : nh.items()) mx = std::max(mx.value_or(x.int_or(0)), x.int_or(0));
            nh = mx ? Json(static_cast<long long>(*mx)) : Json();
        }
        const auto n_head = to_int(nh);
        if (n_embd && n_head) head_dim = *n_embd / *n_head;
    }
    if (!head_dim || *head_dim == 0 || kv.is_null() || n_ctx <= 0) return std::nullopt;
    double heads_total = 0;
    if (kv.is_array()) {
        for (const auto& x : kv.items())
            if (x.is_number() && x.double_or(0) > 0) heads_total += std::trunc(x.double_or(0));
    } else {
        const auto k = to_int(kv);
        if (!n_layer || !k) return std::nullopt;
        heads_total = static_cast<double>(*n_layer) * static_cast<double>(*k);
    }
    if (heads_total <= 0) return std::nullopt;
    // Windowed layers hold min(n_ctx, window of every slot + one batch) cells (llama_kv_cache_iswa), the others n_ctx.
    double heads_swa = 0, cells_swa = 0, dim_swa = 0;
    if (const auto window = to_int(a["sliding_window"]); window && *window < n_ctx / kSwaSlots) {
        const double layers = static_cast<double>(to_int(a["n_layer_swa"]).value_or(0));
        heads_swa = kv.is_array() ? static_cast<double>(to_int(a["n_head_kv_swa"]).value_or(0)) : layers * static_cast<double>(to_int(kv).value_or(0));
        heads_swa = std::min(heads_swa, heads_total);
        const std::int64_t cells = (*window * kSwaSlots + kSwaBatch + kSwaPad - 1) / kSwaPad * kSwaPad;
        cells_swa = static_cast<double>(std::min(n_ctx, cells));
        dim_swa = static_cast<double>(to_int(a["head_dim_swa"]).value_or(*head_dim));
    }
    const double cells = (heads_total - heads_swa) * static_cast<double>(n_ctx) * static_cast<double>(*head_dim) + heads_swa * cells_swa * dim_swa;
    const double bytes = 2.0 * cells * kv_bits / 8.0;
    if (!std::isfinite(bytes) || bytes > 9.0e18) return std::nullopt;
    return static_cast<std::int64_t>(bytes);
}

std::optional<std::int64_t> default_context_max(const ModelInfo& info) {
    if (!info.context_max) return std::nullopt;
    return std::min(*info.context_max, kDefaultContextCap);
}

std::pair<std::int64_t, std::optional<std::string>> clamp_context(std::int64_t n, const ModelInfo& info) {
    if (n < kMinContext)
        return {kMinContext, std::format("context must be at least {} tokens; using {}", kMinContext, kMinContext)};
    if (info.context_max && n > *info.context_max)
        return {*info.context_max, std::format("{} tokens exceeds this model's maximum context of {}; using {}", group_thousands(n),
                                               group_thousands(*info.context_max), group_thousands(*info.context_max))};
    return {n, std::nullopt};
}

// ---------------------------------------------------------------------------------------------- cache

std::optional<std::string> fingerprint_path(const std::filesystem::path& p) {
#if ASTRALA_WINDOWS
    // Size and last-write time (100 ns ticks as ns) from GetFileAttributesExW; links followed as stat() does.
    struct Attr {
        bool dir = false;
        std::int64_t size = 0;
        std::int64_t mtime_ns = 0;
    };
    auto attr = [](const std::filesystem::path& q) -> std::optional<Attr> {
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (::GetFileAttributesExW(q.c_str(), GetFileExInfoStandard, &fa) == 0) return std::nullopt;
        Attr a;
        a.dir = (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        a.size = static_cast<std::int64_t>((static_cast<std::uint64_t>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow);
        const std::uint64_t ticks = (static_cast<std::uint64_t>(fa.ftLastWriteTime.dwHighDateTime) << 32) | fa.ftLastWriteTime.dwLowDateTime;
        constexpr std::uint64_t kEpochTicks = 116444736000000000ull;
        a.mtime_ns = ticks > kEpochTicks ? static_cast<std::int64_t>(ticks - kEpochTicks) * 100 : 0;
        return a;
    };
    const auto st = attr(p);
    if (!st) return std::nullopt;
    if (st->dir) {
        std::int64_t size = 0, mtime = 0;
        std::error_code ec;
        for (const auto& c : std::filesystem::directory_iterator(p, ec)) {
            const auto cs = attr(c.path());
            if (!cs || cs->dir) continue;
            size += cs->size;
            mtime = std::max(mtime, cs->mtime_ns);
        }
        if (ec) return std::nullopt;
        return std::format("d{}:{}", size, mtime);
    }
    return std::format("{}:{}", st->size, st->mtime_ns);
#else
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) return std::nullopt;
    auto ns = [](const struct stat& s) {
#if ASTRALA_MACOS
        return static_cast<std::int64_t>(s.st_mtimespec.tv_sec) * 1'000'000'000 + static_cast<std::int64_t>(s.st_mtimespec.tv_nsec);
#else
        return static_cast<std::int64_t>(s.st_mtim.tv_sec) * 1'000'000'000 + static_cast<std::int64_t>(s.st_mtim.tv_nsec);
#endif
    };
    if (S_ISDIR(st.st_mode)) {
        std::int64_t size = 0, mtime = 0;
        std::error_code ec;
        for (const auto& c : std::filesystem::directory_iterator(p, ec)) {
            struct stat cs {};
            if (::stat(c.path().c_str(), &cs) != 0 || !S_ISREG(cs.st_mode)) continue;
            size += static_cast<std::int64_t>(cs.st_size);
            mtime = std::max(mtime, ns(cs));
        }
        if (ec) return std::nullopt;
        return std::format("d{}:{}", size, mtime);
    }
    return std::format("{}:{}", static_cast<std::int64_t>(st.st_size), ns(st));
#endif
}

void InfoCache::load_locked() {
    if (data_) return;
    auto raw = load_json(path_);
    const bool ok = raw && raw->is_object() && (*raw)["version"] == Json(1) && (*raw)["entries"].is_object();
    data_ = ok ? (*raw)["entries"] : Json::object();
}

Status InfoCache::save_locked() {
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    const Json doc = Json::object({{"version", 1}, {"entries", *data_}});
    return write_file_atomic(path_, python_json_dumps(doc), 0600);
}

std::optional<ModelInfo> InfoCache::get(std::string_view model_id, const std::optional<std::string>& fingerprint) {
    std::lock_guard lock(mu_);
    load_locked();
    const Json& e = (*data_)[model_id];
    if (!e.is_object() || !e["info"].is_object()) return std::nullopt;
    const Json want = fingerprint ? Json(*fingerprint) : Json();
    if (!(e["fingerprint"] == want) || e["fingerprint"].kind() != want.kind()) return std::nullopt;
    return ModelInfo::from_dict(e["info"]);
}

Status InfoCache::put(std::string_view model_id, const ModelInfo& info, const std::optional<std::string>& fingerprint) {
    std::lock_guard lock(mu_);
    load_locked();
    data_->set(model_id, Json::object({{"fingerprint", fingerprint ? Json(*fingerprint) : Json()}, {"info", info.to_dict()}}));
    return save_locked();
}

Status InfoCache::invalidate(std::optional<std::string_view> model_id) {
    std::lock_guard lock(mu_);
    load_locked();
    if (!model_id) data_ = Json::object();
    else data_->erase(*model_id);
    return save_locked();
}

}   // namespace astrala::feat_providers
