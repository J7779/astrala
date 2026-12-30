// Port of astrala/presets.py: Presets (models.ini round trip), parse_llama_help, encode/decode_value, section_for,
// model_id_for, llama_args, sampling, effective, form_for.
#include "astrala/feat_localmodels/presets.hpp"

#include <algorithm>
#include <cerrno>
#include <format>
#include <fstream>

#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_providers/modelinfo.hpp"
#include "util.hpp"

namespace astrala::feat_localmodels {
namespace {

#include "forms.json.inc"

constexpr std::string_view kBlocked[] = {
    "host", "port", "reuse-port", "api-key", "api-key-file", "cors-origins", "cors-methods", "cors-headers",
    "cors-credentials", "no-cors-credentials", "connect", "connect-code", "agent", "no-agent", "ui-agent", "tools",
    "tools-runtime", "allow-unauthenticated-tools", "mcp-servers-config", "mcp-servers-json", "ui-mcp-proxy",
    "webui-mcp-proxy", "no-ui-mcp-proxy", "no-webui-mcp-proxy", "ui-mcp-proxy-allow-private-urls", "ui", "webui",
    "no-ui", "no-webui", "ui-config", "webui-config", "ui-config-file", "webui-config-file", "models-dir",
    "models-preset", "models-max", "models-memory-margin", "models-autoload", "no-models-autoload", "path",
    "api-prefix", "log-file", "ssl-key-file", "ssl-cert-file", "alias", "offline", "help", "usage", "version",
    "props", "media-path", "media-allow-private-urls", "sleep-idle-seconds", "log-prompts-dir", "slot-save-path",
    "cache-disk", "kv-offload-dir", "service-sock",
};
constexpr std::string_view kTrue[] = {"1", "true", "on", "yes", ""};
constexpr std::string_view kFalse[] = {"0", "false", "off", "no"};
constexpr std::pair<std::string_view, std::string_view> kSamplingKeys[] = {
    {"temp", "temperature"}, {"top-p", "top_p"}, {"top-k", "top_k"}, {"min-p", "min_p"},
    {"repeat-penalty", "repeat_penalty"}, {"presence-penalty", "presence_penalty"},
    {"frequency-penalty", "frequency_penalty"}, {"seed", "seed"},
};

// Python str.isspace for the characters an ini line can realistically hold (ASCII + the separators re's \s knows).
bool py_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v' || (c >= 0x1c && c <= 0x1f); }

std::string_view py_strip(std::string_view s) noexcept {
    while (!s.empty() && py_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && py_space(s.back())) s.remove_suffix(1);
    return s;
}
std::string_view py_lstrip(std::string_view s) noexcept {
    while (!s.empty() && py_space(s.front())) s.remove_prefix(1);
    return s;
}

bool is_comment(std::string_view line) noexcept {
    const auto l = py_lstrip(line);
    return l.starts_with(';') || l.starts_with('#');
}

bool key_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

// _SECTION_RE: ^\s*\[(.+)\]\s*$ -> the stripped name.
std::optional<std::string> section_name(std::string_view line) {
    auto s = py_lstrip(line);
    while (!s.empty() && py_space(s.back())) s.remove_suffix(1);
    if (s.size() < 3 || s.front() != '[' || s.back() != ']') return std::nullopt;
    return std::string(py_strip(s.substr(1, s.size() - 2)));
}

// _KV_RE: ^\s*([A-Za-z0-9_.\-]+)\s*=\s*(.*?)\s*$
std::optional<std::pair<std::string, std::string>> key_value(std::string_view line) {
    auto s = py_lstrip(line);
    std::size_t i = 0;
    while (i < s.size() && key_char(s[i])) ++i;
    if (i == 0) return std::nullopt;
    std::string key(s.substr(0, i));
    auto rest = py_lstrip(s.substr(i));
    if (!rest.starts_with('=')) return std::nullopt;
    return std::pair{std::move(key), std::string(py_strip(rest.substr(1)))};
}

// _LEGACY_KEY_RE: leading "orrery-<key> =" becomes "astrala-<key> =" (per line).
std::string legacy_line(std::string_view line) {
    std::size_t ws = 0;
    while (ws < line.size() && py_space(line[ws])) ++ws;
    auto rest = line.substr(ws);
    if (!rest.starts_with("orrery-")) return std::string(line);
    std::size_t k = 7;
    while (k < rest.size() && key_char(rest[k])) ++k;
    if (k == 7) return std::string(line);
    std::size_t j = k;
    while (j < rest.size() && py_space(rest[j])) ++j;
    if (j >= rest.size() || rest[j] != '=') return std::string(line);
    return std::string(line.substr(0, ws)) + "astrala-" + std::string(rest.substr(7));
}

void trim_lines(std::vector<std::string>& lines) {
    while (!lines.empty() && py_strip(lines.back()).empty()) lines.pop_back();
    std::size_t first = 0;
    while (first < lines.size() && py_strip(lines[first]).empty()) ++first;
    lines.erase(lines.begin(), lines.begin() + static_cast<std::ptrdiff_t>(first));
}

std::vector<std::string> split_lines_nl(std::string_view text) {
    const std::string t = text::replace_all(text, "\r\n", "\n");
    std::vector<std::string> out;
    std::size_t start = 0;
    for (;;) {
        const auto nl = t.find('\n', start);
        if (nl == std::string::npos) {
            out.emplace_back(t.substr(start));
            break;
        }
        out.emplace_back(t.substr(start, nl - start));
        start = nl + 1;
    }
    return out;
}

// Python int(str) / float(str) on preset values (surrounding whitespace allowed, '_' digit separators ignored).
std::optional<long long> py_int(std::string_view s) {
    s = py_strip(s);
    std::string d;
    for (char c : s) if (c != '_') d += c;
    if (d.empty()) return std::nullopt;
    std::size_t i = (d[0] == '+' || d[0] == '-') ? 1 : 0;
    if (i >= d.size() || !std::all_of(d.begin() + static_cast<std::ptrdiff_t>(i), d.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return std::nullopt;
    auto v = text::parse_int<long long>(d);
    if (!v) return std::nullopt;
    return *v;
}
std::optional<double> py_float(std::string_view s) {
    s = py_strip(s);
    if (s.empty()) return std::nullopt;
    std::string d(s);
    char* end = nullptr;
    errno = 0;
    const double v = std::strtod(d.c_str(), &end);
    if (end != d.c_str() + d.size()) return std::nullopt;
    return v;
}

}   // namespace

const LlamaOption* find_option(const LlamaOptions& options, std::string_view name) noexcept {
    for (const auto& [n, o] : options) if (n == name) return &o;
    return nullptr;
}

LlamaOptions parse_llama_help(std::string_view help_text) {
    LlamaOptions out;
    auto put = [&](const std::string& name, LlamaOption opt) {
        for (auto& [n, o] : out) {
            if (n == name) {
                o = std::move(opt);
                return;
            }
        }
        out.emplace_back(name, std::move(opt));
    };
    std::size_t start = 0;
    while (start <= help_text.size()) {
        auto nl = help_text.find('\n', start);
        if (nl == std::string_view::npos) nl = help_text.size();
        const std::string_view line = help_text.substr(start, nl - start);
        start = nl + 1;
        if (!line.starts_with('-') || line.starts_with("-----")) continue;
        // _NAME_RE = (?:^|,\s+)(--?[A-Za-z0-9][A-Za-z0-9._-]*), applied with finditer.
        std::vector<std::string> names;
        std::size_t last_end = 0;
        std::size_t pos = 0;
        auto try_name = [&](std::size_t p) -> std::size_t {   // end of a name starting at p, or 0
            if (p >= line.size() || line[p] != '-') return 0;
            std::size_t q = p + 1;
            if (q < line.size() && line[q] == '-') ++q;
            const auto alnum = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
            if (q >= line.size() || !alnum(line[q])) return 0;
            ++q;
            while (q < line.size() && (alnum(line[q]) || line[q] == '.' || line[q] == '_' || line[q] == '-')) ++q;
            return q;
        };
        while (pos <= line.size()) {
            std::size_t name_at = std::string_view::npos;
            if (pos == 0) {
                if (try_name(0) != 0) name_at = 0;
            }
            if (name_at == std::string_view::npos && pos < line.size() && line[pos] == ',') {
                std::size_t q = pos + 1;
                while (q < line.size() && py_space(line[q])) ++q;
                if (q > pos + 1 && try_name(q) != 0) name_at = q;
            }
            if (name_at != std::string_view::npos) {
                const std::size_t end = try_name(name_at);
                names.emplace_back(line.substr(name_at, end - name_at));
                last_end = end;
                pos = end;
                continue;
            }
            ++pos;
        }
        if (names.empty()) continue;
        const std::string_view rest = line.substr(last_end);
        const bool takes_value = rest.size() >= 2 && rest[0] == ' ' && !py_space(rest[1]);
        std::vector<std::string> positive, negative;
        for (const auto& n : names) {
            if (!n.starts_with("--")) continue;
            std::string l = n.substr(2);
            (l.starts_with("no-") ? negative : positive).push_back(l);
        }
        for (const auto& n : positive) {
            std::optional<std::string> neg;
            for (const auto& x : negative) {
                if (x == "no-" + n) {
                    neg = x;
                    break;
                }
            }
            if (!neg && !negative.empty()) neg = negative.front();
            put(n, LlamaOption{takes_value, takes_value ? std::nullopt : neg});
        }
        for (const auto& n : negative) put(n, LlamaOption{false, std::nullopt});
    }
    return out;
}

Json llama_options_to_json(const LlamaOptions& options) {
    Json out = Json::object();
    for (const auto& [n, o] : options)
        out.set(n, Json::object({{"value", Json(o.value)}, {"negative", o.negative ? Json(*o.negative) : Json()}}));
    return out;
}

std::optional<LlamaOptions> llama_options_from_json(const Json& json) {
    if (!json.is_object()) return std::nullopt;
    LlamaOptions out;
    for (const auto& [n, o] : json.members()) {
        if (!o.is_object()) return std::nullopt;
        LlamaOption opt;
        opt.value = o["value"].truthy();
        if (o["negative"].is_string()) opt.negative = o["negative"].str();
        out.emplace_back(n, std::move(opt));
    }
    return out;
}

const std::string* kv_find(const KeyValues& kv, std::string_view key) noexcept {
    for (const auto& [k, v] : kv) if (k == key) return &v;
    return nullptr;
}

KeyValues kv_merge(KeyValues base, const KeyValues& over) {
    for (const auto& [k, v] : over) {
        bool found = false;
        for (auto& [bk, bv] : base) {
            if (bk == k) {
                bv = v;
                found = true;
                break;
            }
        }
        if (!found) base.emplace_back(k, v);
    }
    return base;
}

Json kv_to_json(const KeyValues& kv) {
    Json out = Json::object();
    for (const auto& [k, v] : kv) out.set(k, Json(v));
    return out;
}

bool is_blocked_llama_key(std::string_view key) noexcept { return std::ranges::find(kBlocked, key) != std::end(kBlocked); }

std::string encode_value(const Json& value) {
    if (value.is_bool()) return value.bool_or(false) ? "1" : "0";
    std::string s;
    if (value.is_string()) s = value.str();
    else if (value.is_int()) s = std::to_string(value.int_or(0));
    else if (value.is_number()) s = python_float_repr(value.double_or(0));
    else if (value.is_null()) s = "None";
    else s = python_json_dumps(value);   // str(list/dict) in Python; JSON form here (documented difference)
    if (s.find('\n') == std::string::npos) return s;
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\r') continue;
        else if (c == '\n') out += "\\n";
        else out += c;
    }
    return out;
}

std::string decode_value(std::string_view value) {
    if (value.find("\\n") == std::string_view::npos) return std::string(value);
    std::string out;
    for (std::size_t i = 0; i < value.size(); ++i) {
        // re.sub(r"\\(.)", ...): '.' does not match a newline, so "\\\n" stays as it is.
        if (value[i] == '\\' && i + 1 < value.size() && value[i + 1] != '\n') {
            out += value[i + 1] == 'n' ? '\n' : value[i + 1];
            ++i;
        } else {
            out += value[i];
        }
    }
    return out;
}

std::string section_for(std::string_view model_id) {
    const auto p = model_id.find("::");
    const std::string_view provider = p == std::string_view::npos ? model_id : model_id.substr(0, p);
    const std::string_view name = p == std::string_view::npos ? std::string_view{} : model_id.substr(p + 2);
    if (provider == "llamacpp") return std::string(name);
    return std::format("{}:{}", provider, name);
}

namespace {
// "mlx:" sections are still read and written back unchanged so an old models.ini keeps its text; MLX models no
// longer run and get only the common forms.
// Length of the PROVIDER_PREFIX match (^(mlx|ollama|lmstudio|custom-[a-z0-9-]+):), 0 if none.
std::size_t provider_prefix_len(std::string_view s) noexcept {
    for (std::string_view p : {"mlx:", "ollama:", "lmstudio:"})
        if (s.starts_with(p)) return p.size();
    if (!s.starts_with("custom-")) return 0;
    // [a-z0-9-]+ is greedy and may not contain ':', so the first ':' must end it.
    std::size_t i = 7;
    while (i < s.size() && ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-')) ++i;
    if (i == 7 || i >= s.size() || s[i] != ':') return 0;
    return i + 1;
}
}   // namespace

bool has_provider_prefix(std::string_view section) noexcept { return provider_prefix_len(section) != 0; }

std::optional<std::string> model_id_for(std::string_view section) {
    if (section == "*") return std::nullopt;
    if (const auto n = provider_prefix_len(section); n != 0)
        return std::format("{}::{}", section.substr(0, n - 1), section.substr(n));
    return std::format("llamacpp::{}", section);
}

Json form_for(std::optional<std::string_view> model_id) {
    static const Json forms = Json::parse(kFormsJson).value_or(Json::object());
    const Json& llama = forms["llama"];
    Json out = Json::array();
    if (!model_id) {
        for (std::size_t i : {0u, 2u, 3u}) out.push_back(llama[i]);
        out.push_back(forms["sampling"]);
        return out;
    }
    const auto p = model_id->find("::");
    const std::string_view provider = p == std::string_view::npos ? *model_id : model_id->substr(0, p);
    if (provider == "llamacpp") {
        for (const auto& f : llama.items()) out.push_back(f);
        out.push_back(forms["sampling"]);
        out.push_back(forms["astrala"]);
    } else {
        out.push_back(forms["sampling"]);
        out.push_back(forms["astrala"]);
    }
    return out;
}

// ------------------------------------------------------------------ Presets

Presets::Presets(std::filesystem::path path) : path_(std::move(path)) { load(); }

void Presets::load() {
    std::lock_guard lock(mu_);
    header_.clear();
    sections_.clear();
    lead_.clear();
    std::error_code ec;
    if (!std::filesystem::exists(path_, ec)) {
        auto lines = split_lines_nl(kPresetsHeader);
        lines.pop_back();   // HEADER.rstrip("\n").split("\n")
        header_ = std::move(lines);
        return;
    }
    auto text = fs::read_file(path_, kMaxPresetsBytes);
    parse(text ? text::repair_utf8(*text) : std::string{});
}

Status Presets::reload() {
    std::error_code ec;
    if (!std::filesystem::exists(path_, ec)) {
        load();
        return {};
    }
    auto text = fs::read_file(path_, kMaxPresetsBytes + 1);
    if (!text) return fail("io", std::format("{}: {}", path_.string(), text.error().message));
    if (text->size() > kMaxPresetsBytes) return fail("too_large", std::format("{} is larger than {} bytes", path_.string(), kMaxPresetsBytes));
    if (text->find('\0') != std::string::npos || text::repair_utf8(*text) != *text)
        return fail("invalid", std::format("{} is not UTF-8 text", path_.string()));
    std::lock_guard lock(mu_);
    header_.clear();
    sections_.clear();
    lead_.clear();
    parse(*text);
    return {};
}

void Presets::parse(std::string_view text) {
    std::vector<std::string> header;
    std::vector<std::pair<std::string, std::vector<std::string>>> sections;
    std::vector<std::string>* current = nullptr;
    for (auto& raw : split_lines_nl(text)) {
        std::string line = legacy_line(raw);
        if (auto name = section_name(line)) {
            auto it = std::ranges::find_if(sections, [&](const auto& s) { return s.first == *name; });
            if (it == sections.end()) {
                sections.emplace_back(*name, std::vector<std::string>{});
                current = &sections.back().second;
            } else {
                current = &it->second;
            }
        } else if (current == nullptr) {
            header.push_back(std::move(line));
        } else {
            current->push_back(std::move(line));
        }
    }
    std::map<std::string, std::vector<std::string>, std::less<>> lead;
    std::vector<std::string>* prev = &header;
    for (auto& [name, lines] : sections) {
        std::vector<std::string> tail;
        while (!prev->empty() && is_comment(prev->back())) {
            tail.insert(tail.begin(), std::move(prev->back()));
            prev->pop_back();
        }
        lead[name] = std::move(tail);
        prev = &lines;
    }
    trim_lines(header);
    for (auto& [name, lines] : sections) trim_lines(lines);
    header_ = std::move(header);
    sections_ = std::move(sections);
    lead_ = std::move(lead);
}

std::string Presets::text() const {
    std::lock_guard lock(mu_);
    std::string joined;
    std::vector<std::string> all(header_.begin(), header_.end());
    for (const auto& [name, lines] : sections_) {
        all.emplace_back();
        if (auto it = lead_.find(name); it != lead_.end()) all.insert(all.end(), it->second.begin(), it->second.end());
        all.push_back("[" + name + "]");
        all.insert(all.end(), lines.begin(), lines.end());
    }
    for (std::size_t i = 0; i < all.size(); ++i) {
        if (i) joined += '\n';
        joined += all[i];
    }
    std::string_view v = joined;
    while (v.starts_with('\n')) v.remove_prefix(1);
    while (v.ends_with('\n')) v.remove_suffix(1);
    return std::string(v) + "\n";
}

Status Presets::save_locked() const {
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    return fs::write_file_atomic(path_, text(), 0644);
}

Status Presets::save() const {
    std::lock_guard lock(mu_);
    return save_locked();
}

Status Presets::set_text(std::string_view t) {
    std::lock_guard lock(mu_);
    parse(t);
    return save_locked();
}

std::vector<std::string>* Presets::body(std::string_view section) {
    for (auto& [n, l] : sections_) if (n == section) return &l;
    return nullptr;
}
const std::vector<std::string>* Presets::body(std::string_view section) const {
    for (const auto& [n, l] : sections_) if (n == section) return &l;
    return nullptr;
}

bool Presets::has(std::string_view section) const {
    std::lock_guard lock(mu_);
    return body(section) != nullptr;
}

KeyValues Presets::get(std::string_view section) const {
    std::lock_guard lock(mu_);
    KeyValues out;
    const auto* b = body(section);
    if (b == nullptr) return out;
    for (const auto& line : *b) {
        if (is_comment(line)) continue;
        if (auto kv = key_value(line)) out = kv_merge(std::move(out), {{kv->first, decode_value(kv->second)}});
    }
    return out;
}

std::string Presets::raw(std::string_view section) const {
    std::lock_guard lock(mu_);
    std::string out;
    if (const auto* b = body(section)) {
        for (std::size_t i = 0; i < b->size(); ++i) {
            if (i) out += '\n';
            out += (*b)[i];
        }
    }
    return out;
}

Status Presets::set_raw(std::string_view section, std::string_view text_body) {
    std::lock_guard lock(mu_);
    std::vector<std::string> lines;
    for (auto& l : split_lines_nl(text_body)) if (!section_name(l)) lines.push_back(std::move(l));
    trim_lines(lines);
    if (auto* b = body(section)) *b = std::move(lines);
    else sections_.emplace_back(std::string(section), std::move(lines));
    return save_locked();
}

Status Presets::update(std::string_view section, const Json& patch) {
    std::lock_guard lock(mu_);
    std::vector<std::pair<std::string, Json>> remaining(patch.members().begin(), patch.members().end());
    const auto removes = [](const Json& v) { return v.is_null() || (v.is_string() && v.str().empty()); };
    std::vector<std::string> out;
    std::vector<std::string> current;
    if (const auto* b = body(section)) current = *b;
    for (const auto& line : current) {
        std::optional<std::pair<std::string, std::string>> kv;
        if (!is_comment(line)) kv = key_value(line);
        auto it = kv ? std::ranges::find_if(remaining, [&](const auto& r) { return r.first == kv->first; }) : remaining.end();
        if (kv && it != remaining.end()) {
            const Json value = std::move(it->second);
            remaining.erase(it);
            if (removes(value)) continue;
            out.push_back(std::format("{} = {}", kv->first, encode_value(value)));
        } else {
            out.push_back(line);
        }
    }
    for (const auto& [k, v] : remaining) {
        if (removes(v)) continue;
        out.push_back(std::format("{} = {}", k, encode_value(v)));
    }
    if (auto* b = body(section)) *b = std::move(out);
    else sections_.emplace_back(std::string(section), std::move(out));
    return save_locked();
}

Result<bool> Presets::remove(std::string_view section) {
    std::lock_guard lock(mu_);
    auto it = std::ranges::find_if(sections_, [&](const auto& s) { return s.first == section; });
    if (it == sections_.end()) return false;
    sections_.erase(it);
    if (auto l = lead_.find(section); l != lead_.end()) lead_.erase(l);
    if (auto ok = save_locked(); !ok) return std::unexpected(ok.error());
    return true;
}

Result<bool> Presets::ensure(std::string_view section, const KeyValues& values, std::string_view comment) {
    std::lock_guard lock(mu_);
    if (body(section) != nullptr) return false;
    std::vector<std::string> lines;
    for (const auto& [k, v] : values) if (!v.empty()) lines.push_back(std::format("{} = {}", k, encode_value(Json(v))));
    sections_.emplace_back(std::string(section), std::move(lines));
    if (!comment.empty()) {
        std::vector<std::string> c;
        for (auto& l : split_lines_nl(comment)) c.push_back("; " + l);
        lead_[std::string(section)] = std::move(c);
    }
    if (auto ok = save_locked(); !ok) return std::unexpected(ok.error());
    return true;
}

std::vector<std::string> Presets::sections() const {
    std::lock_guard lock(mu_);
    std::vector<std::string> out;
    for (const auto& [n, l] : sections_) out.push_back(n);
    return out;
}

std::vector<std::string> Presets::llama_sections() const {
    std::vector<std::string> out;
    for (auto& s : sections()) if (s != "*" && !has_provider_prefix(s)) out.push_back(std::move(s));
    return out;
}

KeyValues Presets::effective(std::string_view model_id) const {
    KeyValues values = get(section_for(model_id));
    if (model_id.starts_with("llamacpp::")) values = kv_merge(get("*"), values);
    return values;
}

Json Presets::sampling(std::string_view model_id) const {
    const KeyValues values = effective(model_id);
    Json out = Json::object();
    for (const auto& [key, param] : kSamplingKeys) {
        const std::string* v = kv_find(values, key);
        if (v == nullptr) continue;
        if (param == "top_k" || param == "seed") {
            if (auto i = py_int(*v)) out.set(param, Json(*i));
        } else if (auto d = py_float(*v)) {
            out.set(param, Json(*d));
        }
    }
    if (const std::string* v = kv_find(values, "astrala-max-tokens"); v != nullptr && !v->empty()) {
        if (auto i = py_int(*v)) out.set("max_tokens", Json(*i));
    }
    if (const std::string* v = kv_find(values, "astrala-reasoning");
        v != nullptr && feat_providers::is_reasoning_setting(*v))
        out.set("reasoning", Json(*v));
    return out;
}

std::pair<std::vector<std::string>, std::vector<std::string>> Presets::llama_args(std::string_view section,
                                                                                 const LlamaOptions& options) const {
    const KeyValues values = kv_merge(get("*"), get(section));
    std::vector<std::string> args, warnings;
    for (const auto& [key, value] : values) {
        if (key.starts_with("astrala-")) continue;
        if (is_blocked_llama_key(key)) {
            warnings.push_back(std::format("'{}' is managed by Astrala and was ignored.", key));
            continue;
        }
        const LlamaOption* opt = find_option(options, key);
        LlamaOption unknown{true, std::nullopt};
        if (opt == nullptr) {
            if (!options.empty()) {
                warnings.push_back(std::format("'{}' is not an option of this llama.cpp build and was ignored.", key));
                continue;
            }
            opt = &unknown;
        }
        if (opt->value) {
            args.push_back("--" + key);
            args.push_back(value);
        } else {
            const std::string low = ascii_lower(py_strip(value));
            if (std::ranges::find(kTrue, std::string_view(low)) != std::end(kTrue)) {
                args.push_back("--" + key);
            } else if (std::ranges::find(kFalse, std::string_view(low)) != std::end(kFalse)) {
                if (opt->negative) args.push_back("--" + *opt->negative);
            } else {
                warnings.push_back(std::format("'{} = {}' should be 1 or 0; ignored.", key, value));
            }
        }
    }
    return {std::move(args), std::move(warnings)};
}

}   // namespace astrala::feat_localmodels
