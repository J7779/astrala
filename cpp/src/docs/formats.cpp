// Plain text, CSV, RTF, Markdown front matter and document types, ported from astrala/extract.py (_decode, _csv,
// _rtf, _front_matter), astrala/knowledgex.py (doc_type) and CPython 3.14's csv module (Lib/csv.py Sniffer,
// Modules/_csv.c reader state machine).
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <variant>

#include "astrala/docs/extract.hpp"
#include "text_util.hpp"

namespace astrala::docs {

namespace {

std::string_view view(std::span<const std::byte> d) noexcept {
    return {reinterpret_cast<const char*>(d.data()), d.size()};   // std::byte and char share a representation
}

bool ascii_word(unsigned char c) noexcept {
    // Python's \w on str: letters, digits, underscore; non-ASCII bytes are treated as word characters.
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c >= 0x80;
}

bool delim_class(char c) noexcept {   // [^\w\n"']
    return !ascii_word(static_cast<unsigned char>(c)) && c != '\n' && c != '"' && c != '\'';
}

constexpr std::string_view kSniffDelims = ",;\t|";

struct QuoteMatch {
    char quote = 0;
    std::optional<char> delim;   // nullopt: the pattern has no delim group
    bool space = false;
    bool has_space_group = false;
    std::size_t end = 0;
};

// Body of a quoted field: (?:q{2}|(?!q).)*+ from position k; returns the index of the closing quote or s.size().
std::size_t quoted_body(std::string_view s, std::size_t k, char q) noexcept {
    while (k < s.size()) {
        if (s[k] == q) {
            if (k + 1 < s.size() && s[k + 1] == q) {
                k += 2;
                continue;
            }
            return k;
        }
        ++k;
    }
    return k;
}

bool is_quote(char c) noexcept { return c == '"' || c == '\''; }
bool line_start(std::string_view s, std::size_t i) noexcept { return i == 0 || s[i - 1] == '\n'; }
bool line_end(std::string_view s, std::size_t i) noexcept { return i == s.size() || s[i] == '\n'; }

// One attempt of pattern `which` (0..3 as in Sniffer._guess_quote_and_delimiter) at position i.
std::optional<QuoteMatch> try_pattern(std::string_view s, std::size_t i, int which) {
    const std::size_t n = s.size();
    if (which == 0 || which == 2) {   // (delim)(space ?)(quote)BODY(quote)(delim) | (?:$|\n)
        if (i >= n || !delim_class(s[i])) return std::nullopt;
        const char d = s[i];
        std::size_t j = i + 1;
        bool sp = false;
        if (j < n && s[j] == ' ') {
            sp = true;
            ++j;
        }
        if (j >= n || !is_quote(s[j])) return std::nullopt;
        const char q = s[j];
        const std::size_t k = quoted_body(s, j + 1, q);
        if (k >= n || s[k] != q) return std::nullopt;
        if (which == 0) {
            if (k + 1 >= n || s[k + 1] != d) return std::nullopt;
            return QuoteMatch{q, d, sp, true, k + 2};
        }
        if (!line_end(s, k + 1)) return std::nullopt;
        return QuoteMatch{q, d, sp, true, k + 1};
    }
    // (?:^|\n)(quote)BODY(quote) then (delim)(space ?) | (?:$|\n)
    for (int alt = 0; alt < 2; ++alt) {
        std::size_t j = i;
        if (alt == 0) {
            if (!line_start(s, i)) continue;
        } else {
            if (i >= n || s[i] != '\n') continue;
            j = i + 1;
        }
        if (j >= n || !is_quote(s[j])) continue;
        const char q = s[j];
        const std::size_t k = quoted_body(s, j + 1, q);
        if (k >= n || s[k] != q) continue;
        if (which == 1) {
            if (k + 1 >= n || !delim_class(s[k + 1])) continue;
            const bool sp = k + 2 < n && s[k + 2] == ' ';
            return QuoteMatch{q, s[k + 1], sp, true, k + 2 + (sp ? 1 : 0)};
        }
        if (!line_end(s, k + 1)) continue;
        return QuoteMatch{q, std::nullopt, false, false, k + 1};
    }
    return std::nullopt;
}

// Insertion-ordered counter (Python dict semantics for max(): the first maximum wins).
struct Counter {
    std::vector<std::pair<char, std::size_t>> items;
    void add(char k) {
        for (auto& [key, n] : items)
            if (key == k) {
                ++n;
                return;
            }
        items.emplace_back(k, 1);
    }
    [[nodiscard]] std::optional<char> max_key() const {
        std::optional<char> best;
        std::size_t bn = 0;
        for (const auto& [k, n] : items)
            if (!best || n > bn) {
                best = k;
                bn = n;
            }
        return best;
    }
};

std::optional<char> guess_quote_and_delimiter(std::string_view s) {
    std::vector<QuoteMatch> matches;
    for (int which = 0; which < 4 && matches.empty(); ++which) {
        std::size_t i = 0;
        while (i <= s.size()) {
            if (auto m = try_pattern(s, i, which)) {
                matches.push_back(*m);
                i = m->end > i ? m->end : i + 1;
            } else {
                ++i;
            }
        }
    }
    if (matches.empty()) return std::nullopt;
    Counter delims;
    for (const auto& m : matches)
        if (m.delim && kSniffDelims.find(*m.delim) != std::string_view::npos) delims.add(*m.delim);
    return delims.max_key();
}

std::optional<char> guess_delimiter(std::string_view sample) {
    std::vector<std::string_view> data;
    std::size_t p = 0;
    while (p <= sample.size()) {
        const std::size_t nl = sample.find('\n', p);
        const std::string_view line = sample.substr(p, nl == std::string_view::npos ? std::string_view::npos : nl - p);
        if (!line.empty()) data.push_back(line);
        if (nl == std::string_view::npos) break;
        p = nl + 1;
    }
    const std::size_t chunk = std::min<std::size_t>(10, data.size());
    // charFrequency for the candidate characters only, in ASCII order (\t , ; |): freq -> count, insertion ordered.
    constexpr std::array<char, 4> kOrder = {'\t', ',', ';', '|'};
    std::array<std::vector<std::pair<std::size_t, std::size_t>>, 4> freq;
    std::vector<std::pair<char, std::pair<std::size_t, std::ptrdiff_t>>> delims;
    std::size_t iteration = 0;
    std::size_t start = 0;
    std::size_t end = chunk;
    while (start < data.size()) {
        ++iteration;
        for (std::size_t li = start; li < std::min(end, data.size()); ++li) {
            for (std::size_t c = 0; c < kOrder.size(); ++c) {
                const auto f = static_cast<std::size_t>(std::ranges::count(data[li], kOrder[c]));
                auto it = std::ranges::find_if(freq[c], [&](const auto& e) { return e.first == f; });
                if (it == freq[c].end()) freq[c].emplace_back(f, 1);
                else ++it->second;
            }
        }
        std::vector<std::pair<char, std::pair<std::size_t, std::ptrdiff_t>>> modes;
        for (std::size_t c = 0; c < kOrder.size(); ++c) {
            const auto& items = freq[c];
            if (items.empty() || (items.size() == 1 && items[0].first == 0)) continue;
            std::size_t best = 0;
            for (std::size_t k = 1; k < items.size(); ++k)
                if (items[k].second > items[best].second) best = k;
            std::ptrdiff_t adjusted = static_cast<std::ptrdiff_t>(items[best].second);
            for (std::size_t k = 0; k < items.size(); ++k)
                if (k != best) adjusted -= static_cast<std::ptrdiff_t>(items[k].second);
            modes.emplace_back(kOrder[c], std::pair{items[best].first, adjusted});
        }
        const double total = static_cast<double>(std::min(chunk * iteration, data.size()));
        double consistency = 1.0;
        const double threshold = 0.9;
        while (delims.empty() && consistency >= threshold) {
            for (const auto& [k, v] : modes)
                if (v.first > 0 && v.second > 0 && static_cast<double>(v.second) / total >= consistency)
                    delims.emplace_back(k, v);
            consistency -= 0.01;
        }
        if (delims.size() == 1) return delims[0].first;
        start = end;
        end += chunk;
    }
    if (delims.empty()) return std::nullopt;
    for (const char pref : {',', '\t', ';', ' ', ':'})
        for (const auto& [k, v] : delims)
            if (k == pref) return k;
    auto best = delims.front();
    for (const auto& d : delims)
        if (d.second > best.second || (d.second == best.second && d.first > best.first)) best = d;
    return best.first;
}

std::string py_strip_chars(std::string_view s, std::string_view chars) {
    while (!s.empty() && chars.find(s.front()) != std::string_view::npos) s.remove_prefix(1);
    while (!s.empty() && chars.find(s.back()) != std::string_view::npos) s.remove_suffix(1);
    return std::string(s);
}

std::string collapse_newlines3(std::string_view s) {   // re.sub(r"\n{3,}", "\n\n", s)
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        if (s[i] == '\n') {
            std::size_t j = i;
            while (j < s.size() && s[j] == '\n') ++j;
            out.append(std::min<std::size_t>(j - i, 2), '\n');
            i = j;
        } else {
            out.push_back(s[i++]);
        }
    }
    return out;
}

}   // namespace

std::optional<std::string> decode_text(std::span<const std::byte> data) {
    const std::string_view s = view(data);
    if (s.starts_with("\xff\xfe") || s.starts_with("\xfe\xff")) return text::utf16_bom_to_utf8(s);
    const std::string_view head = s.substr(0, kDecodeProbeBytes);
    if (head.find('\0') != std::string_view::npos) return std::nullopt;
    if (text::valid_utf8(s)) return std::string(s.starts_with("\xef\xbb\xbf") ? s.substr(3) : s);
    std::size_t ctrl = 0;
    for (const char c : head) {
        const auto b = static_cast<unsigned char>(c);
        if (b < 32 && b != 9 && b != 10 && b != 12 && b != 13) ++ctrl;
    }
    if (!head.empty() && static_cast<double>(ctrl) / static_cast<double>(head.size()) > 0.02) return std::nullopt;
    return text::cp1252_to_utf8(s);
}

std::optional<char> sniff_csv_delimiter(std::string_view sample_utf8) {
    const std::string sample = text::replace_all(text::replace_all(sample_utf8, "\r\n", "\n"), "\r", "\n");
    if (auto d = guess_quote_and_delimiter(sample)) return d;
    return guess_delimiter(sample);
}

Result<std::vector<std::vector<std::string>>> read_csv(std::string_view text_utf8, char delimiter, std::size_t max_rows) {
    enum class St { start_record, start_field, in_field, in_quoted, quote_in_quoted, eat_crnl };
    constexpr char kQuote = '"';
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> fields;
    std::string field;
    std::size_t field_len = 0;   // code points
    St st = St::start_record;
    const auto save = [&] {
        fields.push_back(std::move(field));
        field.clear();
        field_len = 0;
    };
    const auto add = [&](char c) -> Status {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) {
            if (field_len >= kCsvFieldLimit) return fail("damaged", "The file could not be read (Error).", 422);
            ++field_len;
        }
        field.push_back(c);
        return {};
    };
    const auto bad_newline = [] {
        return fail("damaged", "The file could not be read (Error).", 422);
    };
    // One character, or EOL (end of a line as io.StringIO yields lines) when eol is true.
    const auto process = [&](char c, bool eol) -> Status {
        const bool nl = !eol && (c == '\n' || c == '\r');
        switch (st) {
        case St::start_record:
            if (eol) return {};
            if (nl) {
                st = St::eat_crnl;
                return {};
            }
            st = St::start_field;
            [[fallthrough]];
        case St::start_field:
            if (nl || eol) {
                save();
                st = eol ? St::start_record : St::eat_crnl;
            } else if (c == kQuote) {
                st = St::in_quoted;
            } else if (c == delimiter) {
                save();
            } else {
                if (auto s = add(c); !s) return s;
                st = St::in_field;
            }
            return {};
        case St::in_field:
            if (nl || eol) {
                save();
                st = eol ? St::start_record : St::eat_crnl;
            } else if (c == delimiter) {
                save();
                st = St::start_field;
            } else {
                return add(c);
            }
            return {};
        case St::in_quoted:
            if (eol) return {};
            if (c == kQuote) st = St::quote_in_quoted;
            else return add(c);
            return {};
        case St::quote_in_quoted:
            if (!eol && c == kQuote) {
                st = St::in_quoted;
                return add(c);
            }
            if (!eol && c == delimiter) {
                save();
                st = St::start_field;
            } else if (nl || eol) {
                save();
                st = eol ? St::start_record : St::eat_crnl;
            } else {
                st = St::in_field;
                return add(c);
            }
            return {};
        case St::eat_crnl:
            if (nl) return {};
            if (eol) {
                st = St::start_record;
                return {};
            }
            return bad_newline();
        }
        return {};
    };
    std::size_t p = 0;
    while (p < text_utf8.size() && rows.size() < max_rows) {
        const std::size_t nl = text_utf8.find('\n', p);
        const std::size_t stop = nl == std::string_view::npos ? text_utf8.size() : nl + 1;
        for (std::size_t i = p; i < stop; ++i)
            if (auto s = process(text_utf8[i], false); !s) return std::unexpected(s.error());
        if (auto s = process('\0', true); !s) return std::unexpected(s.error());
        p = stop;
        if (st == St::start_record) {
            rows.push_back(std::move(fields));
            fields.clear();
        }
    }
    if (rows.size() < max_rows && (field_len != 0 || !field.empty() || st == St::in_quoted)) {
        save();
        rows.push_back(std::move(fields));
    }
    return rows;
}

std::string rtf_to_text(std::span<const std::byte> data) {
    static constexpr std::array<std::string_view, 17> kSkip = {
        "fonttbl", "colortbl", "stylesheet", "info", "pict", "header", "footer", "listtable", "listoverridetable",
        "themedata", "colorschememapping", "latentstyles", "datastore", "object", "generator", "rsidtbl", "xmlnstbl"};
    const std::string_view s = view(data);
    std::string out;
    std::size_t pieces = 0;
    std::vector<bool> stack;
    bool skip = false;
    int uc_skip = 0;
    const auto put = [&](std::string_view t) {
        out += t;
        ++pieces;
    };
    const auto put_cp = [&](char32_t cp) {
        text::append_utf8(out, cp);
        ++pieces;
    };
    const auto is_alpha = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    const auto hexval = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::size_t i = 0;
    const std::size_t n = s.size();
    while (i < n) {
        const char c = s[i];
        if (c == '{') {
            stack.push_back(skip);
            ++i;
        } else if (c == '}') {
            if (!stack.empty()) {
                skip = stack.back();
                stack.pop_back();
            } else {
                skip = false;
            }
            ++i;
        } else if (c == '\\') {
            if (i + 1 >= n) {
                ++i;
                continue;
            }
            const char nx = s[i + 1];
            if (is_alpha(nx)) {
                std::size_t j = i + 1;
                while (j < n && is_alpha(s[j])) ++j;
                const std::string_view word = s.substr(i + 1, j - i - 1);
                bool has_arg = false;
                bool neg = false;
                std::uint32_t mod = 0;   // the argument modulo 65536 (Python: chr(int(arg) % 65536))
                std::size_t k = j;
                if (k < n && s[k] == '-' && k + 1 < n && s[k + 1] >= '0' && s[k + 1] <= '9') {
                    neg = true;
                    ++k;
                }
                if (k < n && s[k] >= '0' && s[k] <= '9') {
                    has_arg = true;
                    while (k < n && s[k] >= '0' && s[k] <= '9') {
                        mod = (mod * 10 + static_cast<std::uint32_t>(s[k] - '0')) % 65536;
                        ++k;
                    }
                    j = k;
                } else {
                    neg = false;
                }
                if (j < n && s[j] == ' ') ++j;
                i = j;
                if (std::ranges::find(kSkip, word) != kSkip.end()) {
                    skip = true;
                } else if (word == "par" || word == "line" || word == "row" || word == "sect" || word == "page") {
                    if (!skip) put("\n");
                } else if (word == "tab" || word == "cell") {
                    if (!skip) put("\t");
                } else if (word == "u" && has_arg) {
                    const std::uint32_t v = neg ? (65536 - mod) % 65536 : mod;
                    if (!skip) put_cp(static_cast<char32_t>(v));
                    uc_skip = 1;
                }
            } else if (nx == '\'' && i + 3 < n && hexval(s[i + 2]) >= 0 && hexval(s[i + 3]) >= 0) {
                const auto byte = static_cast<char>(hexval(s[i + 2]) * 16 + hexval(s[i + 3]));
                i += 4;
                if (uc_skip > 0) --uc_skip;
                else if (!skip) put(text::cp1252_to_utf8(std::string_view(&byte, 1)));
            } else {
                i += 2;
                if (nx == '*') skip = true;
                else if ((nx == '\\' || nx == '{' || nx == '}') && !skip) put(std::string_view(&nx, 1));
                else if (nx == '~' && !skip) put(" ");
            }
        } else {
            if (c != '\r' && c != '\n' && !skip) {
                if (uc_skip > 0) --uc_skip;
                else put_cp(static_cast<unsigned char>(c));   // latin-1
            }
            ++i;
        }
        if (pieces > kAttachMaxChars * 25) break;
    }
    return std::string(text::py_strip(collapse_newlines3(out)));
}

FrontMatter strip_front_matter(std::string_view t) {
    FrontMatter fm;
    fm.body = std::string(t);
    // \A---[ \t]*\n(.*?)\n(?:---|\.\.\.)[ \t]*(\n|\Z)
    if (!t.starts_with("---")) return fm;
    std::size_t b = 3;
    while (b < t.size() && (t[b] == ' ' || t[b] == '\t')) ++b;
    if (b >= t.size() || t[b] != '\n') return fm;
    ++b;
    std::optional<std::pair<std::size_t, std::size_t>> found;   // (end of group, end of match)
    for (std::size_t k = b; k < t.size() && !found; ++k) {
        if (t[k] != '\n') continue;
        const std::string_view close = t.substr(k + 1, 3);
        if (close != "---" && close != "...") continue;
        std::size_t e = k + 4;
        while (e < t.size() && (t[e] == ' ' || t[e] == '\t')) ++e;
        if (e == t.size()) found = std::pair{k, e};
        else if (t[e] == '\n') found = std::pair{k, e + 1};
    }
    if (!found) return fm;
    const std::string_view group = t.substr(b, found->first - b);
    if (text::code_points(group) > kFrontMatterMaxChars) return fm;
    // Values: a string, or a list (Python's isinstance(fm[key], list)).
    std::vector<std::pair<std::string, std::variant<std::string, std::vector<std::string>>>> kv;
    const auto find = [&](std::string_view key) -> std::variant<std::string, std::vector<std::string>>* {
        for (auto& [k, v] : kv)
            if (k == key) return &v;
        return nullptr;
    };
    std::optional<std::string> key;
    std::size_t p = 0;
    while (p <= group.size()) {
        std::size_t e = group.find_first_of("\r\n", p);
        const std::string_view line = group.substr(p, e == std::string_view::npos ? std::string_view::npos : e - p);
        if (e != std::string_view::npos && group[e] == '\r' && e + 1 < group.size() && group[e + 1] == '\n') ++e;
        // ^([A-Za-z_][\w-]*):\s*(.*)$
        std::size_t q = 0;
        bool is_key = false;
        if (!line.empty() && ((line[0] >= 'A' && line[0] <= 'Z') || (line[0] >= 'a' && line[0] <= 'z') || line[0] == '_')) {
            q = 1;
            while (q < line.size() && (ascii_word(static_cast<unsigned char>(line[q])) || line[q] == '-')) ++q;
            is_key = q < line.size() && line[q] == ':';
        }
        if (is_key) {
            key = text::ascii_lower(line.substr(0, q));
            const std::string val(text::py_strip(line.substr(q + 1)));
            std::variant<std::string, std::vector<std::string>> v;
            if (val.size() >= 2 && val.front() == '[' && val.back() == ']') {
                std::vector<std::string> items;
                const std::string_view inner = std::string_view(val).substr(1, val.size() - 2);
                std::size_t a = 0;
                while (a <= inner.size()) {
                    const std::size_t comma = inner.find(',', a);
                    const std::string_view part = inner.substr(a, comma == std::string_view::npos ? std::string_view::npos : comma - a);
                    if (!text::py_strip(part).empty()) items.push_back(py_strip_chars(text::py_strip(part), "'\""));
                    if (comma == std::string_view::npos) break;
                    a = comma + 1;
                }
                v = std::move(items);
            } else if (!val.empty()) {
                v = py_strip_chars(val, "'\"");
            } else {
                v = std::vector<std::string>{};
            }
            if (auto* old = find(*key)) *old = std::move(v);
            else kv.emplace_back(*key, std::move(v));
        } else if (key) {
            // ^\s+-\s+
            std::size_t a = 0;
            while (a < line.size() && (line[a] == ' ' || line[a] == '\t')) ++a;
            if (a > 0 && a < line.size() && line[a] == '-') {
                std::size_t c = a + 1;
                while (c < line.size() && (line[c] == ' ' || line[c] == '\t')) ++c;
                auto* v = find(*key);
                if (c > a + 1 && v != nullptr && std::holds_alternative<std::vector<std::string>>(*v))
                    std::get<std::vector<std::string>>(*v).push_back(py_strip_chars(text::py_strip(line.substr(c)), "'\""));
            }
        }
        if (e == std::string_view::npos) break;
        p = e + 1;
    }
    const auto as_text = [](const std::variant<std::string, std::vector<std::string>>& v) -> std::string {
        if (const auto* s = std::get_if<std::string>(&v)) return *s;
        std::string r = "[";   // str(list)
        const auto& l = std::get<std::vector<std::string>>(v);
        for (std::size_t i = 0; i < l.size(); ++i) r += (i ? ", '" : "'") + l[i] + "'";
        return r + "]";
    };
    const auto truthy = [](const auto* v) {
        if (v == nullptr) return false;
        if (const auto* s = std::get_if<std::string>(v)) return !s->empty();
        return !std::get<std::vector<std::string>>(*v).empty();
    };
    if (auto* v = find("title"); truthy(v)) {
        const std::string s = as_text(*v);
        fm.title = s.substr(0, text::prefix_bytes(s, 300));
    }
    if (auto* v = find("date"); truthy(v)) {
        const std::string s = as_text(*v);
        fm.date = s.substr(0, text::prefix_bytes(s, 64));
    }
    for (const char* k : {"tags", "keywords", "categories"}) {
        auto* v = find(k);
        if (!truthy(v)) continue;
        if (const auto* l = std::get_if<std::vector<std::string>>(v)) {
            fm.tags = *l;
        } else {
            const std::string& s = std::get<std::string>(*v);
            std::size_t a = 0;
            while (a <= s.size()) {
                const std::size_t comma = s.find(',', a);
                fm.tags.emplace_back(text::py_strip(std::string_view(s).substr(a, comma == std::string::npos ? std::string::npos : comma - a)));
                if (comma == std::string::npos) break;
                a = comma + 1;
            }
        }
        break;
    }
    fm.body = std::string(t.substr(found->second));
    return fm;
}

std::string doc_type(std::string_view name) {
    // ext = name.rsplit(".", 1)[-1].lower() if "." in name[-8:] else ""
    const std::size_t total = text::code_points(name);
    const std::string_view tail = name.substr(text::prefix_bytes(name, total > 8 ? total - 8 : 0));
    std::string ext;
    if (tail.find('.') != std::string_view::npos) ext = text::ascii_lower(name.substr(name.rfind('.') + 1));
    static const std::map<std::string, std::string, std::less<>> kMap = {
        {"md", "markdown"}, {"markdown", "markdown"}, {"htm", "html"}, {"jsonl", "json"}, {"ndjson", "json"},
        {"txt", "text"}, {"jpg", "image"}, {"jpeg", "image"}, {"png", "image"}, {"heic", "image"}, {"tif", "image"},
        {"tiff", "image"}, {"mp3", "audio"}, {"wav", "audio"}, {"m4a", "audio"}, {"flac", "audio"}, {"ogg", "audio"}};
    if (const auto it = kMap.find(ext); it != kMap.end()) return it->second;
    return ext.empty() ? "text" : ext;
}

}   // namespace astrala::docs
