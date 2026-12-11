// INI documents. Python reference: astrala/presets.py (Presets._parse / text / get / raw / set_raw / update /
// remove / ensure, encode_value / decode_value, _trim, _SECTION_RE, _KV_RE).
#include "astrala/base/ini.hpp"

#include <algorithm>

#include "astrala/base/text.hpp"

namespace astrala::ini {

namespace {

// Python str.isspace() for ASCII and \s in re: space, \t, \n, \v, \f, \r, plus \x1c-\x1f (str.isspace / \s agree).
bool py_space(char c) noexcept { return text::is_ascii_space(c) || (c >= '\x1c' && c <= '\x1f'); }

std::string_view py_strip(std::string_view s) noexcept {
    std::size_t a = 0;
    std::size_t b = s.size();
    while (a < b && py_space(s[a])) ++a;
    while (b > a && py_space(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::string_view py_lstrip(std::string_view s) noexcept {
    std::size_t a = 0;
    while (a < s.size() && py_space(s[a])) ++a;
    return s.substr(a);
}

bool is_comment(std::string_view line) noexcept {
    const auto t = py_lstrip(line);
    return t.starts_with(';') || t.starts_with('#');
}

// ^\s*\[(.+)\]\s*$ -> the bracketed name (greedy: up to the last ']'), stripped; nullopt if not a header.
std::optional<std::string> section_header(std::string_view line) {
    const auto t = py_strip(line);
    if (t.size() < 3 || t.front() != '[' || t.back() != ']') return std::nullopt;
    // `.` does not match '\n'; lines never contain one here.
    return std::string(py_strip(t.substr(1, t.size() - 2)));
}

bool key_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

// ^\s*([A-Za-z0-9_.-]+)\s*=\s*(.*?)\s*$
std::optional<std::pair<std::string, std::string>> key_value(std::string_view line) {
    std::size_t i = 0;
    while (i < line.size() && py_space(line[i])) ++i;
    const std::size_t ks = i;
    while (i < line.size() && key_char(line[i])) ++i;
    if (i == ks) return std::nullopt;
    const std::size_t ke = i;
    while (i < line.size() && py_space(line[i])) ++i;
    if (i >= line.size() || line[i] != '=') return std::nullopt;
    ++i;
    return std::pair{std::string(line.substr(ks, ke - ks)), std::string(py_strip(line.substr(i)))};
}

std::vector<std::string> trim_lines(std::vector<std::string> lines) {
    while (!lines.empty() && py_strip(lines.back()).empty()) lines.pop_back();
    std::size_t first = 0;
    while (first < lines.size() && py_strip(lines[first]).empty()) ++first;
    lines.erase(lines.begin(), lines.begin() + static_cast<std::ptrdiff_t>(first));
    return lines;
}

std::vector<std::string> split_lf(std::string_view text) {
    const std::string norm = text::replace_all(text, "\r\n", "\n");
    std::vector<std::string> out;
    for (const auto part : text::split(norm, '\n')) out.emplace_back(part);
    return out;
}

}   // namespace

std::string encode_value(std::string_view value) {
    if (value.find('\n') == std::string_view::npos) return std::string(value);
    std::string s = text::replace_all(value, "\\", "\\\\");
    s = text::replace_all(s, "\r", "");
    return text::replace_all(s, "\n", "\\n");
}

std::string decode_value(std::string_view value) {
    if (value.find("\\n") == std::string_view::npos) return std::string(value);
    // re.sub(r"\\(.)", ...): '.' does not match a newline, so "\\\n" stays as is.
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 1 < value.size() && value[i + 1] != '\n') {
            out.push_back(value[i + 1] == 'n' ? '\n' : value[i + 1]);
            ++i;
        } else {
            out.push_back(value[i]);
        }
    }
    return out;
}

Document Document::parse(std::string_view text) {
    Document d;
    std::vector<std::string> header;
    Section* current = nullptr;
    for (auto& line : split_lf(text)) {
        if (auto name = section_header(line)) {
            current = d.find(*name);
            if (current == nullptr) {
                d.sections_.push_back(Section{*name, {}, {}});
                current = &d.sections_.back();
            }
        } else if (current == nullptr) {
            header.push_back(std::move(line));
        } else {
            current->body.push_back(std::move(line));
        }
    }
    // Comment blocks directly above a section header belong to that section.
    std::vector<std::string>* prev = &header;
    for (auto& s : d.sections_) {
        std::vector<std::string> tail;
        while (!prev->empty() && is_comment(prev->back())) {
            tail.insert(tail.begin(), std::move(prev->back()));
            prev->pop_back();
        }
        s.lead = std::move(tail);
        prev = &s.body;
    }
    d.header_ = trim_lines(std::move(header));
    for (auto& s : d.sections_) s.body = trim_lines(std::move(s.body));
    return d;
}

std::string Document::text() const {
    std::string joined;
    bool first = true;
    const auto add = [&](std::string_view line) {
        if (!first) joined.push_back('\n');
        first = false;
        joined.append(line);
    };
    for (const auto& h : header_) add(h);
    for (const auto& s : sections_) {
        add("");
        for (const auto& l : s.lead) add(l);
        add(std::format("[{}]", s.name));
        for (const auto& l : s.body) add(l);
    }
    return std::string(text::trim_chars(joined, "\n")) + "\n";
}

Document::Section* Document::find(std::string_view name) noexcept {
    for (auto& s : sections_) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

const Document::Section* Document::find(std::string_view name) const noexcept {
    for (const auto& s : sections_) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

bool Document::has(std::string_view section) const noexcept { return find(section) != nullptr; }

std::vector<std::string> Document::section_names() const {
    std::vector<std::string> out;
    out.reserve(sections_.size());
    for (const auto& s : sections_) out.push_back(s.name);
    return out;
}

Pairs Document::get(std::string_view section) const {
    Pairs out;
    const Section* s = find(section);
    if (s == nullptr) return out;
    for (const auto& line : s->body) {
        if (is_comment(line)) continue;
        auto kv = key_value(line);
        if (!kv) continue;
        auto it = std::find_if(out.begin(), out.end(), [&](const auto& p) { return p.first == kv->first; });
        if (it != out.end()) {
            it->second = decode_value(kv->second);
        } else {
            out.emplace_back(std::move(kv->first), decode_value(kv->second));
        }
    }
    return out;
}

std::string Document::raw(std::string_view section) const {
    const Section* s = find(section);
    return s == nullptr ? std::string() : text::join(s->body, "\n");
}

void Document::set_raw(std::string_view section, std::string_view body) {
    std::vector<std::string> lines;
    for (auto& l : split_lf(body)) {
        if (!section_header(l)) lines.push_back(std::move(l));
    }
    Section* s = find(section);
    if (s == nullptr) {
        sections_.push_back(Section{std::string(section), {}, {}});
        s = &sections_.back();
    }
    s->body = trim_lines(std::move(lines));
}

void Document::update(std::string_view section, const Patch& patch) {
    Section* s = find(section);
    if (s == nullptr) {
        sections_.push_back(Section{std::string(section), {}, {}});
        s = &sections_.back();
    }
    std::vector<bool> used(patch.size(), false);
    std::vector<std::string> out;
    for (const auto& line : s->body) {
        auto kv = is_comment(line) ? std::nullopt : key_value(line);
        std::size_t hit = patch.size();
        if (kv) {
            for (std::size_t k = 0; k < patch.size(); ++k) {
                if (!used[k] && patch[k].first == kv->first) {
                    hit = k;
                    break;
                }
            }
        }
        if (hit < patch.size()) {
            used[hit] = true;
            const auto& v = patch[hit].second;
            if (!v || v->empty()) continue;
            out.push_back(std::format("{} = {}", kv->first, encode_value(*v)));
        } else {
            out.push_back(line);
        }
    }
    for (std::size_t k = 0; k < patch.size(); ++k) {
        if (used[k]) continue;
        const auto& v = patch[k].second;
        if (!v || v->empty()) continue;
        out.push_back(std::format("{} = {}", patch[k].first, encode_value(*v)));
    }
    s->body = std::move(out);
}

bool Document::remove(std::string_view section) {
    const auto it = std::find_if(sections_.begin(), sections_.end(), [&](const Section& s) { return s.name == section; });
    if (it == sections_.end()) return false;
    sections_.erase(it);
    return true;
}

bool Document::ensure(std::string_view section, const Pairs& values, std::optional<std::string_view> comment) {
    if (has(section)) return false;
    Section s{std::string(section), {}, {}};
    for (const auto& [k, v] : values) {
        if (!v.empty()) s.body.push_back(std::format("{} = {}", k, encode_value(v)));
    }
    if (comment && !comment->empty()) {
        for (const auto part : text::split(*comment, '\n')) s.lead.push_back(std::format("; {}", part));
    }
    sections_.push_back(std::move(s));
    return true;
}

}   // namespace astrala::ini
