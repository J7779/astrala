// Python reference: astrala/knowledge.py (tokenize, STOPWORDS, chunk_text, _locate, format_context, public_sources).
// Code-point semantics throughout (std::u32string), so lengths, slices and positions equal Python's.
#include "astrala/feat_knowledge/text.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <limits>

#include "astrala/base/text.hpp"
#include "unicode.hpp"

namespace astrala::feat_knowledge {

namespace {

constexpr auto kStopwords = std::to_array<std::string_view>({
    "a", "an", "and", "are", "as", "at", "be", "been", "but", "by", "can", "could", "did", "do", "does", "for", "from",
    "had", "has", "have", "how", "i", "if", "in", "into", "is", "it", "its", "may", "me", "my", "no", "not", "of", "on",
    "or", "our", "should", "so", "than", "that", "the", "their", "them", "then", "there", "these", "they", "this", "to",
    "too", "was", "we", "were", "what", "when", "where", "which", "who", "why", "will", "with", "would", "you", "your",
    "about", "after", "all", "also", "any", "because", "before", "between", "both", "each", "few", "more", "most",
    "other", "over", "same", "some", "such", "under", "until", "up", "very", "while", "again", "further", "once", "here",
    "just", "only", "own", "out", "off", "down", "during", "above", "below", "am", "being", "he", "her", "hers", "him",
    "his", "she", "us"});

// Python str.find(sub, start): index or npos.
std::size_t py_find(std::u32string_view hay, std::u32string_view needle, std::size_t start) noexcept {
    if (start > hay.size()) return std::u32string_view::npos;
    return hay.find(needle, start);
}

// Python str.rfind(sub, 0, end): the substring must end at or before `end`.
std::size_t py_rfind(std::u32string_view hay, std::u32string_view needle, std::size_t end) noexcept {
    end = std::min(end, hay.size());
    if (needle.size() > end) return std::u32string_view::npos;
    return hay.substr(0, end).rfind(needle);
}

// Python's re.split(r"\n\s*\n", text).
std::vector<std::u32string_view> split_paragraphs(std::u32string_view text) {
    std::vector<std::u32string_view> out;
    std::size_t piece = 0, i = 0;
    while (i < text.size()) {
        if (text[i] != U'\n') {
            ++i;
            continue;
        }
        std::size_t j = i + 1, last_nl = std::u32string_view::npos;
        while (j < text.size() && py_isspace(text[j])) {
            if (text[j] == U'\n') last_nl = j;
            ++j;
        }
        if (last_nl == std::u32string_view::npos) {
            ++i;
            continue;
        }
        out.push_back(text.substr(piece, i - piece));
        piece = last_nl + 1;
        i = piece;
    }
    out.push_back(text.substr(piece));
    return out;
}

// re.match(r"^(#{1,6})\s+(.+)$", line) -> group 2, or nullopt.
std::optional<std::u32string_view> markdown_heading(std::u32string_view line) {
    std::size_t h = 0;
    while (h < line.size() && line[h] == U'#') ++h;
    if (h < 1 || h > 6 || h >= line.size() || !py_isspace(line[h])) return std::nullopt;
    for (const char32_t c : line)
        if (c == U'\n') return std::nullopt;
    std::size_t w = 0;
    while (h + w < line.size() && py_isspace(line[h + w])) ++w;
    const std::size_t rest = line.size() - h;
    if (rest < 2) return std::nullopt;
    return line.substr(h + std::min(w, rest - 1));
}

// re.match(r"^\[page (\d+)\]", s) at `pos` -> the digit string, or nullopt.
std::optional<std::u32string_view> page_marker(std::u32string_view s, std::size_t pos = 0) {
    constexpr std::u32string_view kOpen = U"[page ";
    if (s.substr(pos, kOpen.size()) != kOpen) return std::nullopt;
    std::size_t j = pos + kOpen.size();
    const std::size_t d0 = j;
    while (j < s.size() && py_isdecimal(s[j])) ++j;
    if (j == d0 || j >= s.size() || s[j] != U']') return std::nullopt;
    return s.substr(d0, j - d0);
}

// int() of a string of Unicode decimal digits; nullopt when it does not fit 63 bits (Python would fail to store it).
std::optional<std::int64_t> decimal_value(std::u32string_view digits) {
    std::int64_t v = 0;
    for (const char32_t c : digits) {
        // Unicode decimal digits come in runs of ten starting at zero.
        char32_t zero = c;
        while (zero > 0 && py_isdecimal(zero - 1) && c - (zero - 1) <= 9) --zero;
        const auto digit = static_cast<std::int64_t>((c - zero) % 10);
        if (__builtin_mul_overflow(v, 10, &v) || __builtin_add_overflow(v, digit, &v)) return std::nullopt;
    }
    return v;
}

struct U32Chunk {
    std::u32string text, locator;
};

}   // namespace

// ------------------------------------------------------------------------------------------------ code points

std::u32string to_u32(std::string_view utf8) {
    // One U+FFFD per maximal ill-formed subsequence, as Python's errors="replace" (base repair_utf8).
    std::string repaired;
    if (!text::is_valid_utf8(utf8)) {
        repaired = text::repair_utf8(utf8);
        utf8 = repaired;
    }
    std::u32string out;
    out.reserve(utf8.size());
    std::size_t i = 0;
    while (i < utf8.size()) {
        const auto cp = text::decode_utf8(utf8, i);
        if (!cp) break;   // cannot happen after the repair
        out.push_back(cp->value);
        i += cp->length;
    }
    return out;
}

std::string to_utf8(std::u32string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char32_t c : text) text::append_utf8(out, c);
    return out;
}

bool py_isspace(char32_t c) noexcept { return uni::in_ranges(uni::kPySpace, c); }
bool py_isdigit(char32_t c) noexcept { return uni::in_ranges(uni::kPyDigit, c); }
bool py_isdecimal(char32_t c) noexcept { return uni::in_ranges(uni::kPyDecimal, c); }
bool py_isword(char32_t c) noexcept { return c == U'_' || uni::in_ranges(uni::kPyAlnum, c); }

std::u32string py_lower(std::u32string_view text) {
    std::u32string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char32_t c = text[i];
        if (c == U'Σ') {   // CPython handle_capital_sigma
            std::size_t j = i;
            char32_t prev = 0;
            bool found = false;
            while (j > 0) {
                prev = text[--j];
                if (!uni::in_ranges(uni::kPyCaseIgnorable, prev)) {
                    found = true;
                    break;
                }
            }
            bool final_sigma = found && uni::in_ranges(uni::kPyCased, prev);
            if (final_sigma && i + 1 < text.size()) {
                std::size_t k = i + 1;
                for (; k < text.size(); ++k)
                    if (!uni::in_ranges(uni::kPyCaseIgnorable, text[k])) break;
                final_sigma = k == text.size() || !uni::in_ranges(uni::kPyCased, text[k]);
            }
            out.push_back(final_sigma ? U'ς' : U'σ');
            continue;
        }
        uni::append_mapped(out, uni::kPyLower, uni::kPyLower_pool, c);
    }
    return out;
}

std::u32string_view py_strip(std::u32string_view s) noexcept {
    std::size_t a = 0, b = s.size();
    while (a < b && py_isspace(s[a])) ++a;
    while (b > a && py_isspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::string prefix_chars(std::string_view utf8, std::size_t n) {
    const std::u32string u = to_u32(utf8);
    return to_utf8(std::u32string_view(u).substr(0, n));
}

std::size_t char_len(std::string_view utf8) { return to_u32(utf8).size(); }

// ------------------------------------------------------------------------------------------------ tokenize

bool is_stopword(std::string_view word) noexcept {
    return std::find(kStopwords.begin(), kStopwords.end(), word) != kStopwords.end();
}

std::vector<std::string> tokenize(std::string_view text) {
    const std::u32string low = py_lower(to_u32(text));
    std::vector<std::string> tokens, kept;
    std::size_t i = 0;
    while (i < low.size()) {
        if (!py_isword(low[i])) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < low.size() && py_isword(low[j])) ++j;
        const std::u32string_view t(low.data() + i, j - i);
        if (t.size() > 1 || py_isdigit(t[0])) tokens.push_back(to_utf8(t));
        i = j;
    }
    for (const auto& t : tokens)
        if (!is_stopword(t)) kept.push_back(t);
    return kept.empty() ? tokens : kept;
}

// ------------------------------------------------------------------------------------------------ chunking

std::vector<Chunk> chunk_text(std::string_view text_utf8, std::size_t size, std::size_t overlap) {
    std::u32string text = to_u32(text_utf8);
    {   // text.replace("\r\n", "\n")
        std::u32string t;
        t.reserve(text.size());
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == U'\r' && i + 1 < text.size() && text[i + 1] == U'\n') continue;
            t.push_back(text[i]);
        }
        text = std::move(t);
    }
    const std::u32string_view tv(text);
    std::vector<std::pair<std::u32string, std::u32string>> blocks;
    std::u32string heading;
    for (const auto raw : split_paragraphs(tv)) {
        std::u32string_view para = py_strip(raw);
        if (para.empty()) continue;
        const std::u32string_view first_line = para.substr(0, std::min(para.find(U'\n'), para.size()));
        if (auto h = markdown_heading(first_line)) heading = std::u32string(py_strip(*h));
        if (auto pg = page_marker(para)) heading = U"page " + std::u32string(*pg);
        std::u32string cur(para);
        while (cur.size() > size) {   // an oversized paragraph: cut at a sentence or line end
            const std::size_t a = py_rfind(cur, U". ", size), b = py_rfind(cur, U"\n", size);
            const long long ia = a == std::u32string::npos ? -1 : static_cast<long long>(a);
            const long long ib = b == std::u32string::npos ? -1 : static_cast<long long>(b);
            long long cut = std::max(ia, ib);
            cut = static_cast<double>(cut) > static_cast<double>(size) * 0.4 ? cut + 1 : static_cast<long long>(size);
            const auto ucut = static_cast<std::size_t>(cut);
            blocks.emplace_back(std::u32string(py_strip(std::u32string_view(cur).substr(0, ucut))), heading);
            if (overlap) {
                const std::size_t from = ucut > overlap ? std::max<std::size_t>(ucut - overlap, 1) : 1;
                cur = std::u32string(py_strip(std::u32string_view(cur).substr(std::min(from, cur.size()))));
            } else {
                cur = std::u32string(py_strip(std::u32string_view(cur).substr(std::min(ucut, cur.size()))));
            }
        }
        if (!cur.empty()) blocks.emplace_back(std::move(cur), heading);
    }
    std::vector<U32Chunk> chunks;
    std::u32string cur, cur_head;
    for (auto& [para, head] : blocks) {
        if (!cur.empty() && cur.size() + para.size() + 2 > size) {
            chunks.push_back({cur, cur_head});
            std::u32string tail;
            if (overlap) tail = cur.size() > overlap ? cur.substr(cur.size() - overlap) : cur;
            if (!tail.empty()) {
                const std::size_t sp = tail.find(U' ');
                if (sp != std::u32string::npos && sp < tail.size() - 1) tail = tail.substr(sp + 1);
            }
            cur = tail.empty() ? para : tail + U"\n\n" + para;
            cur_head = head;
        } else {
            if (cur.empty()) cur_head = head;
            cur = cur.empty() ? para : cur + U"\n\n" + para;
        }
    }
    if (!py_strip(cur).empty()) chunks.push_back({cur, cur_head});

    // _locate
    std::vector<std::pair<std::size_t, std::optional<std::int64_t>>> pages;
    for (std::size_t i = 0; i < tv.size(); ++i) {
        if (i != 0 && tv[i - 1] != U'\n') continue;
        if (auto d = page_marker(tv, i)) pages.emplace_back(i, decimal_value(*d));
    }
    std::vector<Chunk> out;
    out.reserve(chunks.size());
    std::size_t cursor = 0;
    for (const auto& ch : chunks) {
        Chunk c{to_utf8(ch.text), to_utf8(ch.locator), std::nullopt, std::nullopt, std::nullopt};
        const std::u32string_view body(ch.text);
        std::u32string_view first = body.substr(0, std::min(body.find(U"\n\n"), body.size()));
        first = first.substr(0, 60);
        const std::size_t lastsep = body.rfind(U"\n\n");
        std::u32string_view last = lastsep == std::u32string_view::npos ? body : body.substr(lastsep + 2);
        if (last.size() > 60) last = last.substr(last.size() - 60);
        std::size_t p = py_find(tv, first, cursor > body.size() ? cursor - body.size() : 0);
        if (p == std::u32string_view::npos) p = py_find(tv, first, 0);
        if (p != std::u32string_view::npos) {
            const std::size_t q = py_find(tv, last, p);
            c.start = static_cast<std::int64_t>(p);
            c.end = static_cast<std::int64_t>(q != std::u32string_view::npos ? q + last.size() : p + body.size());
            cursor = p + 1;
            if (!pages.empty()) {
                auto it = std::upper_bound(pages.begin(), pages.end(), p,
                                           [](std::size_t v, const auto& e) { return v < e.first; });
                if (it != pages.begin()) c.page = std::prev(it)->second;
            }
        }
        out.push_back(std::move(c));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ context

std::string format_context(const Json& results) {
    std::string out;
    std::size_t n = 0;
    for (const Json& r : results.items()) {
        ++n;
        std::string where = r["title"].truthy() ? r["title"].str() : std::string("source");
        if (r["locator"].truthy()) where += " - " + r["locator"].str();
        const std::u32string t = to_u32(r["text"].str());
        if (n > 1) out += "\n\n";
        out += std::format("[{}] {}\n{}", n, where, to_utf8(py_strip(t)));
    }
    return out;
}

Json public_sources(const Json& results) {
    Json out = Json::array();
    std::size_t n = 0;
    for (const Json& r : results.items()) {
        ++n;
        const Json* match = r.find("match");
        const std::string& snippet = match != nullptr ? match->str() : r["text"].str();
        out.push_back(Json::object({{"n", static_cast<long long>(n)},
                                    {"title", r["title"]},
                                    {"locator", r["locator"]},
                                    {"ref", r["ref"]},
                                    {"kind", r["kind"]},
                                    {"score", r["score"]},
                                    {"snippet", prefix_chars(snippet, 500)},
                                    {"chunk_id", r["chunk_id"]},
                                    {"source_id", r["source_id"]},
                                    {"doc", r["doc"]},
                                    {"url", r["url"]},
                                    {"page", r["page"]},
                                    {"start", r["start"]},
                                    {"end", r["end"]}}));
    }
    return out;
}

}   // namespace astrala::feat_knowledge
