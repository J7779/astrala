// Python reference: astrala/knowledge.py (BM25, _top, KB_DEFAULTS, new_kb, normalize_kb),
// astrala/knowledgex.py (normalize_extra, parse_date, clean_tags, doc_type, edit_key, clean_filters, row_mask, fuse,
// merge_overlap, expand_parents, IVF, want_ann, clean_items, _matches, score_run, context_lines, _parse_rewrite),
// astrala/rerank.py (_bigrams, _proximity, lexical_features, fallback_scores, _parse, clean_model_id).
//
// BM25 reproduces numpy's float32 arithmetic step by step (no contraction into fused multiply-adds), so a score is
// the same float32 value Python computes for the same index.
#pragma clang fp contract(off)

#include "astrala/feat_knowledge/retrieval.hpp"

#include "kb_blas.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <ctime>
#include <format>
#include <numeric>
#include <set>
#include <unordered_map>

#include "astrala/base/encoding.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/feat_knowledge/text.hpp"

namespace astrala::feat_knowledge {

namespace {

constexpr std::string_view kMethods[] = {"hybrid", "dense", "bm25"};
constexpr std::string_view kRerank[] = {"off", "fallback", "model"};
constexpr std::string_view kAnnModes[] = {"auto", "exact", "ivf"};
constexpr std::size_t kMaxTags = 40, kTagChars = 40, kFilterValues = 20, kFilterChars = 200;
constexpr std::size_t kMaxTestItems = 200, kTestQueryChars = 500, kExpectChars = 300, kMaxExpect = 10;

bool one_of(std::string_view v, std::span<const std::string_view> set) {
    return std::find(set.begin(), set.end(), v) != set.end();
}

// Python int(x) for the JSON values settings hold; nullopt where Python raises.
std::optional<std::int64_t> py_int(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.is_number()) {
        const double d = v.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) > 9.2e18) return std::nullopt;
        return static_cast<std::int64_t>(std::trunc(d));
    }
    if (v.is_string()) {
        const std::u32string u = to_u32(v.str());
        std::string ascii;
        for (const char32_t c : py_strip(u)) {
            if (c == U'_') {
                ascii.push_back('_');
                continue;
            }
            if (py_isdecimal(c)) {
                char32_t zero = c;
                while (zero > 0 && py_isdecimal(zero - 1) && c - (zero - 1) <= 9) --zero;
                ascii.push_back(static_cast<char>('0' + (c - zero) % 10));
            } else if (c == U'+' || c == U'-') {
                ascii.push_back(static_cast<char>(c));
            } else {
                return std::nullopt;
            }
        }
        std::string digits;
        for (std::size_t i = 0; i < ascii.size(); ++i) {
            if (ascii[i] == '_') {   // underscores only between digits
                if (i == 0 || i + 1 == ascii.size() || !std::isdigit(static_cast<unsigned char>(ascii[i - 1])) ||
                    !std::isdigit(static_cast<unsigned char>(ascii[i + 1])))
                    return std::nullopt;
                continue;
            }
            digits.push_back(ascii[i]);
        }
        std::int64_t out = 0;
        const char* b = digits.data();
        const char* e = b + digits.size();
        if (b != e && *b == '+') ++b;
        const auto r = std::from_chars(b, e, out);
        if (r.ec != std::errc() || r.ptr != e) return std::nullopt;
        return out;
    }
    return std::nullopt;
}

std::int64_t clamp_int(const Json& v, std::int64_t fallback_when_falsy, std::int64_t lo, std::int64_t hi) {
    const std::int64_t x = v.truthy() ? py_int(v).value_or(fallback_when_falsy) : fallback_when_falsy;
    return std::min(std::max(x, lo), hi);
}

std::string lower_str(std::string_view s) { return to_utf8(py_lower(to_u32(s))); }

// re.sub(r"\s+", " ", s)
std::u32string collapse_space(std::u32string_view s) {
    std::u32string out;
    bool in_space = false;
    for (const char32_t c : s) {
        if (py_isspace(c)) {
            if (!in_space) out.push_back(U' ');
            in_space = true;
        } else {
            out.push_back(c);
            in_space = false;
        }
    }
    return out;
}

std::string py_repr_str(std::string_view s) {
    const bool dq = s.find('\'') != std::string_view::npos && s.find('"') == std::string_view::npos;
    const char q = dq ? '"' : '\'';
    std::string out(1, q);
    for (const char c : s) {
        if (c == q || c == '\\') out.push_back('\\');
        if (c == '\n') {
            out += "\\n";
            continue;
        }
        out.push_back(c);
    }
    out.push_back(q);
    return out;
}

std::string py_repr(const Json& v) {
    if (v.is_string()) return py_repr_str(v.str());
    if (v.is_array()) {
        std::string out = "[";
        bool first = true;
        for (const Json& x : v.items()) {
            if (!first) out += ", ";
            first = false;
            out += py_repr(x);
        }
        return out + "]";
    }
    if (v.is_object()) {
        std::string out = "{";
        bool first = true;
        for (const auto& [k, x] : v.members()) {
            if (!first) out += ", ";
            first = false;
            out += py_repr_str(k) + ": " + py_repr(x);
        }
        return out + "}";
    }
    return py_str(v);
}

}   // namespace

// ------------------------------------------------------------------------------------------------ definitions

std::string py_str(const Json& v) {
    switch (v.kind()) {
        case Json::Kind::null: return "None";
        case Json::Kind::boolean: return v.bool_or(false) ? "True" : "False";
        case Json::Kind::integer: return std::to_string(v.int_or(0));
        case Json::Kind::real: return python_float_repr(v.double_or(0), false);
        case Json::Kind::string: return v.str();
        default: return py_repr(v);
    }
}

double py_round(double x, int digits) {
    if (!std::isfinite(x)) return x;
    const std::string s = std::format("{:.{}f}", x, digits);
    double out = 0;
    std::from_chars(s.data(), s.data() + s.size(), out);
    return out;
}

Json kb_defaults() {
    return Json::object({{"retrieval", "hybrid"},
                         {"embedding_model", std::string(kDefaultEmbeddingModel)},
                         {"chunk_size", 1200},
                         {"chunk_overlap", 200},
                         {"top_k", 5}});
}

Json new_kb(std::string_view name) {
    Json kb = Json::object({{"id", ids::token_hex(6)}, {"name", std::string(name)}});
    for (const auto& [k, v] : kb_defaults().members()) kb.set(k, v);
    kb.set("embedded_with", Json());
    return kb;
}

std::string clean_model_id(const Json& raw) {
    const std::u32string u = to_u32(raw.truthy() ? py_str(raw) : std::string());
    const std::u32string_view v = py_strip(u).substr(0, 200);
    const std::size_t p = v.find(U"::");
    if (p == std::u32string_view::npos || p == 0) return {};
    for (std::size_t i = 0; i < p; ++i) {
        const char32_t c = v[i];
        const bool ok = (c >= U'A' && c <= U'Z') || (c >= U'a' && c <= U'z') || (c >= U'0' && c <= U'9') || c == U'_' ||
                        c == U'.' || c == U'-';
        if (!ok) return {};
    }
    const std::u32string_view rest = v.substr(p + 2);
    if (rest.empty() || rest.size() > 180) return {};
    for (const char32_t c : rest)
        if (py_isspace(c)) return {};
    return to_utf8(v);
}

Json normalize_kb(const Json& kb) {
    Json out = kb_defaults();
    for (const auto& [k, v] : kb.members())
        if (!v.is_null()) out.set(k, v);
    out.set("id", kb["id"].truthy() ? py_str(kb["id"]) : ids::token_hex(6));
    out.set("name", prefix_chars(kb["name"].truthy() ? py_str(kb["name"]) : std::string("Knowledge base"), 80));
    if (!out["retrieval"].is_string() || !one_of(out["retrieval"].str(), kMethods)) out.set("retrieval", "hybrid");
    const std::int64_t size = clamp_int(out["chunk_size"], 1200, 200, 8000);
    out.set("chunk_size", size);
    out.set("chunk_overlap", clamp_int(out["chunk_overlap"], 0, 0, size / 2));
    out.set("top_k", clamp_int(out["top_k"], 5, 1, 20));
    if (!out.contains("embedded_with")) out.set("embedded_with", Json());
    // knowledgex.normalize_extra
    if (!out["rerank"].is_string() || !one_of(out["rerank"].str(), kRerank)) out.set("rerank", "off");
    out.set("rerank_model", clean_model_id(out["rerank_model"]));
    out.set("rewrite", out["rewrite"].truthy());
    out.set("multi_query", clamp_int(out["multi_query"], 0, 0, 3));
    out.set("rewrite_model", clean_model_id(out["rewrite_model"]));
    out.set("parent_tokens", clamp_int(out["parent_tokens"], 0, 0, 4000));
    if (!out["ann"].is_string() || !one_of(out["ann"].str(), kAnnModes)) out.set("ann", "auto");
    return out;
}

// ------------------------------------------------------------------------------------------------ metadata

namespace {

bool digits_at(std::string_view s, std::size_t pos, std::size_t n, int& out) {
    if (pos + n > s.size()) return false;
    out = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const char c = s[pos + i];
        if (c < '0' || c > '9') return false;
        out = out * 10 + (c - '0');
    }
    return true;
}

std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

bool valid_date(int y, int m, int d) {
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (y < 1 || m < 1 || m > 12 || d < 1) return false;
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return d <= kDays[m - 1] + (m == 2 && leap ? 1 : 0);
}

// datetime.fromisoformat (the forms Python 3.11+ accepts that matter here): YYYY-MM-DD / YYYYMMDD, optional single
// separator and HH[:MM[:SS[.ffffff]]] (or compact), Z or +HH[:MM[:SS]] offsets. Naive values count as UTC.
std::optional<double> from_iso(std::string_view s) {
    int y = 0, mo = 0, d = 0;
    std::size_t i = 0;
    if (digits_at(s, 0, 4, y) && s.size() >= 10 && s[4] == '-' && digits_at(s, 5, 2, mo) && s[7] == '-' &&
        digits_at(s, 8, 2, d)) {
        i = 10;
    } else if (digits_at(s, 0, 4, y) && digits_at(s, 4, 2, mo) && digits_at(s, 6, 2, d)) {
        i = 8;
    } else {
        return std::nullopt;
    }
    if (!valid_date(y, mo, d)) return std::nullopt;
    int hh = 0, mm = 0, ss = 0;
    double frac = 0, offset = 0;
    if (i < s.size()) {
        ++i;   // any one separator character
        const bool extended = s.size() > i + 2 && s[i + 2] == ':';
        if (!digits_at(s, i, 2, hh)) return std::nullopt;
        i += 2;
        auto two = [&](int& v) {
            if (extended) {
                if (i >= s.size() || s[i] != ':') return false;
                ++i;
            }
            if (!digits_at(s, i, 2, v)) return false;
            i += 2;
            return true;
        };
        if (i < s.size() && (s[i] == ':' || (s[i] >= '0' && s[i] <= '9'))) {
            if (!two(mm)) return std::nullopt;
            if (i < s.size() && (s[i] == ':' || (s[i] >= '0' && s[i] <= '9'))) {
                if (!two(ss)) return std::nullopt;
                if (i < s.size() && (s[i] == '.' || s[i] == ',')) {
                    ++i;
                    std::size_t n = 0;
                    double scale = 0.1;
                    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
                        if (n < 6) frac += (s[i] - '0') * scale;
                        scale /= 10;
                        ++i;
                        ++n;
                    }
                    if (n == 0) return std::nullopt;
                }
            }
        }
        if (hh > 23 || mm > 59 || ss > 59) return std::nullopt;
        if (i < s.size()) {
            if (s[i] == 'Z') {
                if (i + 1 != s.size()) return std::nullopt;
                i = s.size();
            } else if (s[i] == '+' || s[i] == '-') {
                const int sign = s[i] == '-' ? -1 : 1;
                ++i;
                int oh = 0, om = 0, os = 0;
                if (!digits_at(s, i, 2, oh)) return std::nullopt;
                i += 2;
                if (i < s.size() && s[i] == ':') ++i;
                if (i < s.size()) {
                    if (!digits_at(s, i, 2, om)) return std::nullopt;
                    i += 2;
                    if (i < s.size() && s[i] == ':') ++i;
                    if (i < s.size()) {
                        if (!digits_at(s, i, 2, os)) return std::nullopt;
                        i += 2;
                    }
                }
                if (i != s.size() || oh > 23 || om > 59 || os > 59) return std::nullopt;
                offset = sign * (oh * 3600.0 + om * 60.0 + os);
            } else {
                return std::nullopt;
            }
        }
    }
    const double days = static_cast<double>(days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)));
    return days * 86400.0 + hh * 3600.0 + mm * 60.0 + ss + frac - offset;
}

// email.utils.parsedate_to_datetime(s).timestamp() for RFC 2822 dates ("Tue, 15 Nov 1994 08:12:31 GMT").
std::optional<double> from_rfc2822(std::string_view s) {
    static constexpr std::string_view kMonths[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                                   "jul", "aug", "sep", "oct", "nov", "dec"};
    std::vector<std::string> parts;
    std::string cur;
    for (const char c : s) {
        if (c == ' ' || c == '\t' || c == ',') {
            if (!cur.empty()) parts.push_back(std::move(cur));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) parts.push_back(std::move(cur));
    if (!parts.empty() && parts[0].size() >= 3 && std::isalpha(static_cast<unsigned char>(parts[0][0])) &&
        std::isalpha(static_cast<unsigned char>(parts[0][1])))
        parts.erase(parts.begin());   // day name
    if (parts.size() < 4) return std::nullopt;
    int day = 0, year = 0, month = 0;
    auto month_of = [&](std::string_view m) {
        const std::string low = text::to_lower_ascii(m.substr(0, 3));
        for (int k = 0; k < 12; ++k)
            if (kMonths[k] == low) return k + 1;
        return 0;
    };
    auto num = [](std::string_view t, int& out) {
        const auto r = std::from_chars(t.data(), t.data() + t.size(), out);
        return r.ec == std::errc() && r.ptr == t.data() + t.size();
    };
    if (!num(parts[0], day)) {
        if ((month = month_of(parts[0])) == 0 || !num(parts[1], day)) return std::nullopt;
    } else if ((month = month_of(parts[1])) == 0) {
        return std::nullopt;
    }
    if (!num(parts[2], year)) return std::nullopt;
    if (year < 100) year += year > 68 ? 1900 : 2000;
    int hh = 0, mm = 0, ss = 0;
    const std::string& t = parts[3];
    const auto c1 = t.find(':');
    if (c1 == std::string::npos || !num(std::string_view(t).substr(0, c1), hh)) return std::nullopt;
    const auto c2 = t.find(':', c1 + 1);
    if (!num(std::string_view(t).substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1), mm))
        return std::nullopt;
    if (c2 != std::string::npos && !num(std::string_view(t).substr(c2 + 1), ss)) return std::nullopt;
    if (!valid_date(year, month, day) || hh > 23 || mm > 59 || ss > 61) return std::nullopt;
    double offset = 0;
    bool naive = false;
    if (parts.size() > 4) {
        const std::string& z = parts[4];
        if ((z[0] == '+' || z[0] == '-') && z.size() == 5) {
            int v = 0;
            if (!num(std::string_view(z).substr(1), v)) return std::nullopt;
            offset = (z[0] == '-' ? -1 : 1) * ((v / 100) * 3600.0 + (v % 100) * 60.0);
            naive = z == "-0000";
        } else {
            static constexpr std::pair<std::string_view, int> kZones[] = {
                {"UT", 0}, {"UTC", 0}, {"GMT", 0}, {"Z", 0}, {"AST", -4}, {"ADT", -3}, {"EST", -5}, {"EDT", -4},
                {"CST", -6}, {"CDT", -5}, {"MST", -7}, {"MDT", -6}, {"PST", -8}, {"PDT", -7}};
            const std::string up = text::to_upper_ascii(z);
            bool known = false;
            for (const auto& [n, h] : kZones)
                if (n == up) {
                    offset = h * 3600.0;
                    known = true;
                }
            naive = !known;
        }
    } else {
        naive = true;
    }
    const double days = static_cast<double>(days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)));
    double ts = days * 86400.0 + hh * 3600.0 + mm * 60.0 + std::min(ss, 59) - offset;
    if (naive) {   // a naive datetime's timestamp() uses the local time zone
        std::tm tm{};
        tm.tm_year = year - 1900;
        tm.tm_mon = month - 1;
        tm.tm_mday = day;
        tm.tm_hour = hh;
        tm.tm_min = mm;
        tm.tm_sec = std::min(ss, 59);
        tm.tm_isdst = -1;
        ts = static_cast<double>(std::mktime(&tm));
    }
    return ts;
}

}   // namespace

std::optional<double> parse_date_text(std::string_view raw) {
    const std::u32string u = to_u32(raw);
    const std::string s = to_utf8(py_strip(u).substr(0, 64));
    std::string z = s;
    if (auto p = z.find('Z'); p != std::string::npos) z = z.substr(0, p) + "+00:00" + z.substr(p + 1);
    if (auto v = from_iso(z)) return v;
    return from_rfc2822(s);
}

std::optional<double> parse_date(const Json& v) {
    if (v.is_null()) return std::nullopt;
    if (v.is_string() && v.str().empty()) return std::nullopt;
    if (v.is_bool()) return v.bool_or(false) ? 1.0 : 0.0;
    if (v.is_number()) {
        const double d = v.double_or(0);
        return std::isfinite(d) ? std::optional<double>(d) : std::nullopt;
    }
    return parse_date_text(py_str(v));
}

Json clean_tags(const Json& v) {
    std::vector<Json> items;
    if (v.is_string()) {
        std::string cur;
        for (const char c : v.str()) {
            if (c == ',' || c == ';') {
                items.emplace_back(cur);
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
        items.emplace_back(cur);
    } else if (v.is_array()) {
        items = v.items();
    } else {
        return Json::array();
    }
    Json out = Json::array();
    std::vector<std::string> seen;
    for (std::size_t i = 0; i < items.size() && i < kMaxTags; ++i) {
        const std::u32string u = collapse_space(to_u32(py_str(items[i])));
        const std::string t = to_utf8(py_lower(py_strip(u)).substr(0, kTagChars));
        if (!t.empty() && std::find(seen.begin(), seen.end(), t) == seen.end()) {
            seen.push_back(t);
            out.push_back(t);
        }
    }
    return out;
}

std::string doc_type(std::string_view name, std::string_view kind) {
    const std::u32string u = to_u32(name);
    const std::u32string_view tail = std::u32string_view(u).substr(u.size() > 8 ? u.size() - 8 : 0);
    std::string ext;
    if (tail.find(U'.') != std::u32string_view::npos) ext = to_utf8(py_lower(std::u32string_view(u).substr(u.rfind(U'.') + 1)));
    if ((kind == "url" || kind == "crawl") && ext.empty()) return "html";
    static const std::unordered_map<std::string_view, std::string_view> kMap = {
        {"md", "markdown"}, {"markdown", "markdown"}, {"htm", "html"},  {"jsonl", "json"}, {"ndjson", "json"},
        {"txt", "text"},    {"jpg", "image"},         {"jpeg", "image"}, {"png", "image"},  {"heic", "image"},
        {"tif", "image"},   {"tiff", "image"},        {"mp3", "audio"},  {"wav", "audio"},  {"m4a", "audio"},
        {"flac", "audio"},  {"ogg", "audio"}};
    if (auto it = kMap.find(ext); it != kMap.end()) return std::string(it->second);
    return ext.empty() ? std::string("text") : ext;
}

std::string edit_key(std::string_view text_in) {
    const auto d = crypto::sha1(text_in);
    return encoding::hex_encode(crypto::to_string(crypto::ByteView(d))).substr(0, 16);
}

Json clean_filters(const Json& f) {
    Json out = Json::object();
    if (!f.is_object()) return out;
    for (const std::string_view key : {"source", "type", "tag"}) {
        Json v = f[key];
        if (v.is_string()) v = Json(Json::Array{v});
        if (!v.is_array()) continue;
        Json vals = Json::array();
        std::size_t n = 0;
        for (const Json& x : v.items()) {
            if (n++ >= kFilterValues) break;
            const std::u32string u = to_u32(py_str(x));
            const auto s = py_strip(u);
            if (!s.empty()) vals.push_back(to_utf8(s.substr(0, kFilterChars)));
        }
        if (vals.size() > 0) out.set(key, vals);
    }
    for (const std::string_view key : {"date_from", "date_to"}) {
        if (auto d = parse_date(f[key])) out.set(key, *d);
    }
    return out;
}

std::vector<bool> row_mask(std::span<const IndexRow> rows, bool disabled_any, const Json& filters) {
    const bool has_filters = filters.is_object() && filters.size() > 0;
    if (!has_filters && !disabled_any) return {};
    std::vector<bool> mask(rows.size(), true);
    std::vector<std::string> src, types, tags;
    for (const Json& s : filters["source"].items()) src.push_back(lower_str(s.str()));
    for (const Json& s : filters["type"].items()) types.push_back(lower_str(s.str()));
    for (const Json& s : filters["tag"].items()) tags.push_back(lower_str(s.str()));
    const Json* lo = filters.find("date_from");
    const Json* hi = filters.find("date_to");
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const IndexRow& r = rows[i];
        if (r.disabled) {
            mask[i] = false;
            continue;
        }
        if (!src.empty()) {
            const std::string docl = lower_str(!r.doc.empty() ? r.doc : r.title);
            const bool refkind = r.kind == "url" || r.kind == "crawl" || r.kind == "file" || r.kind == "folder";
            const std::string where = lower_str(!r.url.empty() ? r.url : (refkind ? r.ref : std::string()));
            const std::string sid = lower_str(r.source_id);
            bool any = false;
            for (const auto& s : src)
                if (s == sid || docl.find(s) != std::string::npos || where.find(s) != std::string::npos) any = true;
            if (!any) {
                mask[i] = false;
                continue;
            }
        }
        bool tag_hit = tags.empty();
        for (const auto& t : tags)
            if (std::find(r.tags.begin(), r.tags.end(), t) != r.tags.end()) tag_hit = true;
        if (!types.empty() && std::find(types.begin(), types.end(), lower_str(r.type)) == types.end()) {
            mask[i] = false;
        } else if (!tag_hit) {
            mask[i] = false;
        } else if (lo != nullptr && (!r.date || *r.date < lo->double_or(0))) {
            mask[i] = false;
        } else if (hi != nullptr && (!r.date || *r.date > hi->double_or(0) + 86399)) {
            mask[i] = false;
        }
    }
    return mask;
}

Json clean_items(const Json& items) {
    Json out = Json::array();
    std::size_t n = 0;
    for (const Json& it : items.items()) {
        if (n++ >= kMaxTestItems) break;
        if (!it.is_object()) continue;
        const std::u32string qu = to_u32(it["q"].truthy() ? py_str(it["q"]) : std::string());
        const std::string q = to_utf8(py_strip(qu).substr(0, kTestQueryChars));
        std::vector<Json> exp;
        const Json& e = it["expect"];
        if (e.is_string()) {
            std::string cur;
            for (const char c : e.str()) {
                if (c == '\n' || c == ',') {
                    exp.emplace_back(cur);
                    cur.clear();
                } else {
                    cur.push_back(c);
                }
            }
            exp.emplace_back(cur);
        } else if (e.is_array()) {
            exp = e.items();
        } else if (e.truthy()) {
            continue;   // Python iterates it; a number would raise
        }
        Json clean = Json::array();
        for (const Json& x : exp) {
            const std::u32string u = to_u32(py_str(x));
            const auto s = py_strip(u);
            if (s.empty()) continue;
            if (clean.size() < kMaxExpect) clean.push_back(to_utf8(s.substr(0, kExpectChars)));
        }
        if (!q.empty() && clean.size() > 0) out.push_back(Json::object({{"q", q}, {"expect", clean}}));
    }
    return out;
}

namespace {
bool matches(std::string_view expect, const Json& r) {
    const std::string e = lower_str(expect);
    if (e == lower_str(r["source_id"].truthy() ? py_str(r["source_id"]) : std::string())) return true;
    for (const std::string_view field : {"doc", "title", "url", "ref"}) {
        const std::string v = lower_str(r[field].truthy() ? py_str(r[field]) : std::string());
        if (!v.empty() && (e == v || (char_len(e) >= 4 && v.find(e) != std::string::npos))) return true;
    }
    return false;
}
}   // namespace

Json score_run(const Json& items, const std::vector<Json>& answers, std::int64_t k) {
    Json per = Json::array();
    std::int64_t hits = 0;
    double rr = 0;
    const std::size_t n = std::min(items.size(), answers.size());
    for (std::size_t i = 0; i < n; ++i) {
        const Json& it = items[i];
        const auto& res = answers[i].items();
        std::optional<std::int64_t> rank;
        for (std::size_t j = 0; j < res.size() && std::cmp_less(j, k); ++j) {
            bool any = false;
            for (const Json& e : it["expect"].items())
                if (matches(e.str(), res[j])) any = true;
            if (any) {
                rank = static_cast<std::int64_t>(j + 1);
                break;
            }
        }
        if (rank) {
            ++hits;
            rr += 1.0 / static_cast<double>(*rank);
        }
        Json top = Json::array();
        for (std::size_t j = 0; j < res.size() && j < 3; ++j) {
            const Json& r = res[j];
            top.push_back(r["doc"].truthy() ? r["doc"] : r["title"].truthy() ? r["title"] : Json(""));
        }
        per.push_back(Json::object({{"q", it["q"]}, {"rank", rank ? Json(*rank) : Json()}, {"top", top}}));
    }
    const double cnt = static_cast<double>(std::max<std::size_t>(items.size(), 1));
    return Json::object({{"recall", py_round(static_cast<double>(hits) / cnt, 4)},
                         {"mrr", py_round(rr / cnt, 4)},
                         {"k", k},
                         {"n", static_cast<long long>(items.size())},
                         {"questions", per}});
}

std::string context_lines(const Json& context) {
    std::vector<std::string> out;
    const auto& all = context.items();
    const std::size_t from = all.size() > 6 ? all.size() - 6 : 0;
    for (std::size_t i = from; i < all.size(); ++i) {
        const Json& m = all[i];
        if (!m.is_object()) continue;
        const std::string& role = m["role"].str();
        if (role != "user" && role != "assistant") continue;
        std::string c;
        if (m["content"].is_array()) {
            bool first = true;
            for (const Json& p : m["content"].items()) {
                if (!p.is_object()) continue;
                if (!first) c += " ";
                first = false;
                c += p["text"].is_null() ? std::string() : py_str(p["text"]);
            }
        } else {
            c = m["content"].truthy() ? py_str(m["content"]) : std::string();
        }
        const std::u32string u = collapse_space(to_u32(c));
        const auto s = py_strip(u);
        if (!s.empty()) out.push_back(role + ": " + to_utf8(s.substr(0, 600)));
    }
    std::string joined;
    for (std::size_t i = 0; i < out.size(); ++i) joined += (i ? "\n" : "") + out[i];
    return joined;
}

std::pair<std::string, std::vector<std::string>> parse_rewrite(std::string_view raw) {
    std::string t(raw);
    for (;;) {   // re.sub(r"<think>.*?</think>", "", text, flags=re.S)
        const auto a = t.find("<think>");
        if (a == std::string::npos) break;
        const auto b = t.find("</think>", a + 7);
        if (b == std::string::npos) break;
        t.erase(a, b + 8 - a);
    }
    const std::u32string u = to_u32(t);
    const std::string s = to_utf8(py_strip(u));
    const auto a = s.find('{');
    const auto b = s.rfind('}');
    if (a == std::string::npos || b == std::string::npos || b < a) return {};
    auto j = Json::parse(std::string_view(s).substr(a, b - a + 1));
    if (!j) return {};
    if (!j->is_object()) return {};   // Python: j.get on a non-dict raises; caught as a failure by the caller
    const std::u32string qu = to_u32((*j)["query"].truthy() ? py_str((*j)["query"]) : std::string());
    std::string q = to_utf8(py_strip(qu).substr(0, 500));
    std::vector<std::string> alts;
    for (const Json& x : (*j)["alternates"].items()) {
        if (!(x.is_string() || x.is_number()) || x.is_bool()) continue;
        const std::u32string au = to_u32(py_str(x));
        const auto st = py_strip(au);
        if (!st.empty()) alts.push_back(to_utf8(st.substr(0, 500)));
    }
    return {std::move(q), std::move(alts)};
}

// ------------------------------------------------------------------------------------------------ BM25

namespace {
// numpy's pairwise summation of float32 (loops_utils.h.src), used by mean() on a contiguous array.
float pairwise_sum(std::span<const float> a) {
    constexpr std::size_t kBlock = 128;
    const std::size_t n = a.size();
    if (n < 8) {
        float res = 0.0F;   // numpy starts from -0.0 for an empty block; the result is the same for these sums
        for (const float x : a) res += x;
        return res;
    }
    if (n <= kBlock) {
        std::array<float, 8> r{};
        for (std::size_t j = 0; j < 8; ++j) r[j] = a[j];
        std::size_t i = 8;
        for (; i < n - (n % 8); i += 8)
            for (std::size_t j = 0; j < 8; ++j) r[j] += a[i + j];
        float res = ((r[0] + r[1]) + (r[2] + r[3])) + ((r[4] + r[5]) + (r[6] + r[7]));
        for (; i < n; ++i) res += a[i];
        return res;
    }
    std::size_t n2 = n / 2;
    n2 -= n2 % 8;
    return pairwise_sum(a.subspan(0, n2)) + pairwise_sum(a.subspan(n2));
}
}   // namespace

BM25::BM25(const std::vector<std::vector<std::string>>& docs, float k1, float b) : k1_(k1), b_(b), n_(docs.size()) {
    std::vector<float> lengths(n_);
    for (std::size_t i = 0; i < n_; ++i) lengths[i] = static_cast<float>(docs[i].size());
    float avg = 0.0F;
    if (n_ > 0) {
        const float sum = lengths[0] + pairwise_sum(std::span<const float>(lengths).subspan(1));
        avg = sum / static_cast<float>(n_);
    }
    for (std::size_t i = 0; i < n_; ++i) {
        std::map<std::string_view, std::uint32_t> counts;
        std::vector<std::string_view> order;
        for (const auto& t : docs[i]) {
            auto [it, fresh] = counts.try_emplace(t, 0);
            if (fresh) order.push_back(t);
            ++it->second;
        }
        for (const auto t : order) {
            auto pit = postings_.find(t);
            if (pit == postings_.end()) pit = postings_.emplace(std::string(t), std::vector<std::pair<std::uint32_t, float>>{}).first;
            pit->second.emplace_back(static_cast<std::uint32_t>(i), static_cast<float>(counts[t]));
        }
    }
    // (1 - b + b * lengths / (avg or 1)) in float32: 0.25 + ((0.75 * len) / avg)
    const float div = avg != 0.0F ? avg : 1.0F;
    const auto one_minus_b = static_cast<float>(1.0 - static_cast<double>(b_));
    norm_.resize(n_);
    for (std::size_t i = 0; i < n_; ++i) {
        const float bl = b_ * lengths[i];
        const float q = bl / div;
        norm_[i] = one_minus_b + q;
    }
}

std::vector<float> BM25::scores(const std::vector<std::string>& query) const {
    std::vector<float> out(n_, 0.0F);
    std::vector<std::string_view> seen;
    const auto k1p1 = static_cast<float>(static_cast<double>(k1_) + 1.0);
    for (const auto& t : query) {
        if (std::find(seen.begin(), seen.end(), t) != seen.end()) continue;
        seen.push_back(t);
        auto it = postings_.find(t);
        if (it == postings_.end()) continue;
        const double df = static_cast<double>(it->second.size());
        const double idf = std::log(1.0 + (static_cast<double>(n_) - df + 0.5) / (df + 0.5));
        const auto fidf = static_cast<float>(idf);
        for (const auto& [i, c] : it->second) {
            const float a = fidf * c;
            const float num = a * k1p1;
            const float kn = k1_ * norm_[i];
            const float den = c + kn;
            const float v = num / den;
            out[i] = out[i] + v;
        }
    }
    return out;
}

std::vector<std::size_t> top_k_indices(std::span<const float> scores, std::size_t k) {
    std::vector<std::size_t> idx(scores.size());
    std::iota(idx.begin(), idx.end(), std::size_t{0});
    auto better = [&](std::size_t a, std::size_t b) {
        // np.argsort(-scores, kind="stable"); NaN sorts last
        const float x = scores[a], y = scores[b];
        if (std::isnan(x) || std::isnan(y)) return !std::isnan(x) && std::isnan(y);
        if (x != y) return x > y;
        return a < b;
    };
    if (idx.size() > k) {
        std::partial_sort(idx.begin(), idx.begin() + static_cast<std::ptrdiff_t>(k), idx.end(), better);
        idx.resize(k);
    } else {
        std::stable_sort(idx.begin(), idx.end(), better);
    }
    return idx;
}

std::vector<std::pair<std::size_t, double>> fuse(const std::vector<std::vector<std::pair<std::size_t, double>>>& rankings) {
    std::vector<std::pair<std::size_t, double>> fused;
    std::unordered_map<std::size_t, std::size_t> where;
    for (const auto& ranking : rankings) {
        for (std::size_t pos = 0; pos < ranking.size(); ++pos) {
            const std::size_t i = ranking[pos].first;
            const double add = 1.0 / static_cast<double>(60 + pos + 1);
            auto [it, fresh] = where.try_emplace(i, fused.size());
            if (fresh) fused.emplace_back(i, 0.0 + add);
            else fused[it->second].second += add;
        }
    }
    double best = 1.0;
    if (!fused.empty()) {
        best = fused[0].second;
        for (const auto& f : fused) best = std::max(best, f.second);
    }
    for (auto& f : fused) f.second /= best;
    std::stable_sort(fused.begin(), fused.end(), [](const auto& a, const auto& b) { return -a.second < -b.second; });
    return fused;
}

// ------------------------------------------------------------------------------------------------ rerank

namespace {
double proximity(const std::set<std::string>& q, const std::vector<std::string>& tokens) {
    std::vector<std::size_t> found;
    std::set<std::string> kinds;
    for (std::size_t i = 0; i < tokens.size(); ++i)
        if (q.contains(tokens[i])) {
            found.push_back(i);
            kinds.insert(tokens[i]);
        }
    if (kinds.size() < 2) return 0.0;
    std::size_t best = tokens.size();
    std::map<std::string, std::size_t> last;
    for (const std::size_t i : found) {
        last[tokens[i]] = i;
        if (last.size() == kinds.size()) {
            std::size_t lo = i;
            for (const auto& [_, p] : last) lo = std::min(lo, p);
            best = std::min(best, i - lo + 1);
        }
    }
    return std::min(1.0, static_cast<double>(kinds.size()) / static_cast<double>(std::max<std::size_t>(best, 1)));
}

std::set<std::pair<std::string, std::string>> bigrams(const std::vector<std::string>& t) {
    std::set<std::pair<std::string, std::string>> out;
    for (std::size_t i = 0; i + 1 < t.size(); ++i) out.emplace(t[i], t[i + 1]);
    return out;
}
}   // namespace

LexicalFeatures lexical_features(std::string_view query, std::string_view body) {
    const auto qt = tokenize(query);
    const auto dt = tokenize(body);
    const std::set<std::string> q(qt.begin(), qt.end()), ds(dt.begin(), dt.end());
    LexicalFeatures f;
    if (!q.empty()) {
        std::size_t inter = 0;
        for (const auto& t : q) inter += ds.contains(t) ? 1 : 0;
        f.coverage = static_cast<double>(inter) / static_cast<double>(q.size());
    }
    const auto qb = bigrams(qt);
    if (!qb.empty()) {
        const auto db = bigrams(dt);
        std::size_t inter = 0;
        for (const auto& b : qb) inter += db.contains(b) ? 1 : 0;
        f.phrase = static_cast<double>(inter) / static_cast<double>(qb.size());
    }
    const std::u32string qu = to_u32(query);
    const auto qs = py_strip(qu);
    if (qs.size() >= 4) {
        const std::u32string ql = py_lower(qs), tl = py_lower(to_u32(body));
        f.exact = tl.find(ql) != std::u32string::npos ? 1.0 : 0.0;
    }
    f.proximity = proximity(q, dt);
    return f;
}

std::vector<double> fallback_scores(std::string_view query, const std::vector<std::string>& texts) {
    std::vector<double> out;
    out.reserve(texts.size());
    for (std::size_t pos = 0; pos < texts.size(); ++pos) {
        const LexicalFeatures f = lexical_features(query, texts[pos]);
        const double prior = 1.0 / (1.0 + static_cast<double>(pos) / 3.0);
        const double lex = 0.45 * f.coverage + 0.25 * f.phrase + 0.15 * f.proximity + 0.15 * f.exact;
        out.push_back(py_round(0.4 * prior + 0.6 * lex, 6));
    }
    return out;
}

Result<std::vector<double>> parse_rerank_answer(const Json& payload, std::size_t n) {
    const Json* items = payload.is_object() ? payload.find("results") : &payload;
    if (payload.is_object() && (items == nullptr || items->is_null())) items = payload.find("data");
    if (items == nullptr || !items->is_array()) return fail("invalid", "the rerank answer has no results");
    std::vector<std::optional<double>> scores(n);
    for (const Json& it : items->items()) {
        if (!it.is_object()) continue;
        const Json& i = it["index"];
        const Json* s = it.find("relevance_score");
        if (s == nullptr) s = it.find("score");
        if (!i.is_int() || i.is_bool() || s == nullptr || !s->is_number() || s->is_bool()) continue;
        const std::int64_t k = i.int_or(-1);
        const double v = s->double_or(std::numeric_limits<double>::quiet_NaN());
        if (k >= 0 && std::cmp_less(k, n) && std::isfinite(v)) scores[static_cast<std::size_t>(k)] = v;
    }
    std::vector<double> out;
    for (const auto& s : scores) {
        if (!s) return fail("invalid", "the rerank answer does not score every document");
        out.push_back(*s);
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ small-to-big

std::string merge_overlap(std::string_view a8, std::string_view b8) {
    if (a8.empty()) return std::string(b8);
    const std::u32string a = to_u32(a8), b = to_u32(b8);
    const std::u32string_view probe = std::u32string_view(b).substr(0, 40);
    if (probe.size() >= 12) {
        const std::size_t from = a.size() > 4000 ? a.size() - 4000 : 0;
        const std::size_t p = a.rfind(probe);
        if (p != std::u32string::npos && p >= from) {
            const std::u32string_view tail = std::u32string_view(a).substr(p);
            if (std::u32string_view(b).starts_with(tail)) return to_utf8(a + b.substr(a.size() - p));
        }
    }
    return std::string(a8) + "\n\n" + std::string(b8);
}

ParentIndex build_parent_index(std::span<const IndexRow> rows) {
    ParentIndex out;
    out.rows = rows;
    std::map<std::pair<std::string, std::string>, std::size_t> keys;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        auto [it, fresh] = keys.try_emplace({rows[i].source_id, rows[i].doc}, out.groups.size());
        if (fresh) out.groups.emplace_back();
        out.where.emplace_back(it->second, out.groups[it->second].size());
        out.groups[it->second].push_back(i);
    }
    return out;
}

Json expand_parents(const ParentIndex& index, const Json& results, std::int64_t budget_chars) {
    const auto& rows = index.rows;
    std::set<std::size_t> used;
    Json out = Json::array();
    for (const Json& res : results.items()) {
        const Json* rp = res.find("_row");
        if (rp == nullptr || !rp->is_int()) continue;
        const auto i = static_cast<std::size_t>(rp->int_or(0));
        if (i >= rows.size() || used.contains(i)) continue;
        const auto [key, pos] = index.where[i];
        const auto& g = index.groups[key];
        const std::string& head = rows[i].locator;
        std::size_t lo = pos, hi = pos;
        std::int64_t size = static_cast<std::int64_t>(char_len(rows[i].text));
        for (;;) {
            bool grew = false;
            for (const long long nxt : {static_cast<long long>(lo) - 1, static_cast<long long>(hi) + 1}) {
                if (nxt < 0 || std::cmp_greater_equal(nxt, g.size())) continue;
                const IndexRow& r = rows[g[static_cast<std::size_t>(nxt)]];
                if (r.locator != head || r.disabled) continue;
                const auto add = static_cast<std::int64_t>(char_len(r.text));
                if (size + add <= budget_chars) {
                    size += add;
                    lo = std::min(lo, static_cast<std::size_t>(nxt));
                    hi = std::max(hi, static_cast<std::size_t>(nxt));
                    grew = true;
                }
            }
            if (!grew) break;
        }
        std::string body;
        for (std::size_t j = lo; j <= hi; ++j) {
            body = merge_overlap(body, rows[g[j]].text);
            used.insert(g[j]);
        }
        const IndexRow& first = rows[g[lo]];
        const IndexRow& last = rows[g[hi]];
        Json item = res;
        item.set("match", res["text"]);
        item.set("text", body);
        item.set("parent_chunks", static_cast<long long>(hi - lo + 1));
        item.set("start", first.start ? Json(*first.start) : res["start"]);
        item.set("end", last.end ? Json(*last.end) : res["end"]);
        out.push_back(std::move(item));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ vectors

std::vector<float> mat_vec(std::span<const float> matrix, std::size_t n, std::size_t dim, std::span<const float> x) {
    std::vector<float> y(n, 0.0F);
    if (n == 0 || dim == 0 || matrix.size() < n * dim || x.size() < dim) return y;
    cblas_sgemv(CblasRowMajor, CblasNoTrans, static_cast<int>(n), static_cast<int>(dim), 1.0F, matrix.data(),
                static_cast<int>(dim), x.data(), 1, 0.0F, y.data(), 1);
    return y;
}

bool want_ann(std::string_view mode, std::size_t n) noexcept {
    return (mode == "ivf" && n >= 1000) || (mode == "auto" && std::cmp_greater_equal(n, kAnnMin));
}

namespace {
struct SplitMix {
    std::uint64_t s;
    std::uint64_t next() noexcept {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31U);
    }
    std::size_t below(std::size_t n) noexcept { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }
};

// k distinct indices of [0, n) (partial Fisher-Yates).
std::vector<std::size_t> choose(SplitMix& rng, std::size_t n, std::size_t k) {
    std::vector<std::size_t> all(n);
    std::iota(all.begin(), all.end(), std::size_t{0});
    k = std::min(k, n);
    for (std::size_t i = 0; i < k; ++i) std::swap(all[i], all[i + rng.below(n - i)]);
    all.resize(k);
    return all;
}

void normalize_rows(std::vector<float>& m, std::size_t rows, std::size_t dim) {
    for (std::size_t r = 0; r < rows; ++r) {
        float* row = m.data() + r * dim;
        const float norm = cblas_snrm2(static_cast<int>(dim), row, 1);
        const float d = std::max(norm, 1e-12F);
        for (std::size_t j = 0; j < dim; ++j) row[j] /= d;
    }
}

std::vector<std::size_t> argmax_rows(std::span<const float> data, std::size_t n, std::size_t dim, std::span<const float> cent,
                                     std::size_t nlist) {
    constexpr std::size_t kBlock = 4096;
    std::vector<std::size_t> out(n, 0);
    std::vector<float> sims;
    for (std::size_t s = 0; s < n; s += kBlock) {
        const std::size_t m = std::min(kBlock, n - s);
        sims.assign(m * nlist, 0.0F);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, static_cast<int>(m), static_cast<int>(nlist),
                    static_cast<int>(dim), 1.0F, data.data() + s * dim, static_cast<int>(dim), cent.data(),
                    static_cast<int>(dim), 0.0F, sims.data(), static_cast<int>(nlist));
        for (std::size_t r = 0; r < m; ++r) {
            const float* row = sims.data() + r * nlist;
            out[s + r] = static_cast<std::size_t>(std::max_element(row, row + nlist) - row);
        }
    }
    return out;
}
}   // namespace

Ivf::Ivf(std::span<const float> matrix, std::size_t n, std::size_t dim, std::size_t nlist, int iters, std::uint64_t seed,
         std::size_t sample)
    : n_(n), dim_(dim) {
    nlist_ = nlist != 0 ? nlist
                        : static_cast<std::size_t>(std::min(4096.0, std::max(16.0, std::round(4.0 * std::sqrt(static_cast<double>(n))))));
    nlist_ = std::max<std::size_t>(1, std::min(nlist_, n));
    SplitMix rng{seed};
    const auto train_idx = choose(rng, n, std::min(n, std::max(sample, nlist_ * 8)));
    std::vector<float> train(train_idx.size() * dim);
    for (std::size_t r = 0; r < train_idx.size(); ++r)
        std::copy_n(matrix.begin() + static_cast<std::ptrdiff_t>(train_idx[r] * dim), dim, train.begin() + static_cast<std::ptrdiff_t>(r * dim));
    centroids_.assign(nlist_ * dim, 0.0F);
    const auto first = choose(rng, train_idx.size(), nlist_);
    for (std::size_t c = 0; c < nlist_; ++c)
        std::copy_n(train.begin() + static_cast<std::ptrdiff_t>(first[c] * dim), dim, centroids_.begin() + static_cast<std::ptrdiff_t>(c * dim));
    for (int it = 0; it < iters; ++it) {
        const auto assign = argmax_rows(train, train_idx.size(), dim, centroids_, nlist_);
        std::vector<float> sums(nlist_ * dim, 0.0F);
        std::vector<std::size_t> counts(nlist_, 0);
        for (std::size_t r = 0; r < assign.size(); ++r) {
            ++counts[assign[r]];
            for (std::size_t j = 0; j < dim; ++j) sums[assign[r] * dim + j] += train[r * dim + j];
        }
        for (std::size_t c = 0; c < nlist_; ++c)
            if (counts[c] == 0) {
                const std::size_t pick = rng.below(train_idx.size());
                std::copy_n(train.begin() + static_cast<std::ptrdiff_t>(pick * dim), dim, sums.begin() + static_cast<std::ptrdiff_t>(c * dim));
            }
        normalize_rows(sums, nlist_, dim);
        centroids_ = std::move(sums);
    }
    const auto assign = argmax_rows(matrix, n, dim, centroids_, nlist_);
    perm_.resize(n);
    std::iota(perm_.begin(), perm_.end(), std::size_t{0});
    std::stable_sort(perm_.begin(), perm_.end(), [&](std::size_t a, std::size_t b) { return assign[a] < assign[b]; });
    sorted_.resize(n * dim);
    for (std::size_t r = 0; r < n; ++r)
        std::copy_n(matrix.begin() + static_cast<std::ptrdiff_t>(perm_[r] * dim), dim, sorted_.begin() + static_cast<std::ptrdiff_t>(r * dim));
    offsets_.assign(nlist_ + 1, 0);
    for (const std::size_t a : assign) ++offsets_[a + 1];
    for (std::size_t c = 0; c < nlist_; ++c) offsets_[c + 1] += offsets_[c];
    nprobe_ = std::max<std::size_t>(8, nlist_ / 12);
}

std::pair<std::vector<std::size_t>, std::vector<float>> Ivf::search(std::span<const float> q, std::size_t k, std::size_t nprobe) const {
    const auto cs = mat_vec(centroids_, nlist_, dim_, q);
    const auto order = top_k_indices(cs, nprobe != 0 ? nprobe : nprobe_);
    std::vector<std::size_t> idx;
    for (const std::size_t c : order)
        for (std::size_t j = offsets_[c]; j < offsets_[c + 1]; ++j) idx.push_back(j);
    if (idx.empty()) return {};
    std::vector<float> sims(idx.size());
    for (std::size_t r = 0; r < idx.size(); ++r)
        sims[r] = cblas_sdot(static_cast<int>(dim_), sorted_.data() + idx[r] * dim_, 1, q.data(), 1);
    const auto top = top_k_indices(sims, k);
    std::pair<std::vector<std::size_t>, std::vector<float>> out;
    for (const std::size_t t : top) {
        out.first.push_back(perm_[idx[t]]);
        out.second.push_back(sims[t]);
    }
    return out;
}

std::vector<float> Ivf::all_sims(std::span<const float> q) const {
    const auto s = mat_vec(sorted_, n_, dim_, q);
    std::vector<float> out(n_);
    for (std::size_t r = 0; r < n_; ++r) out[perm_[r]] = s[r];
    return out;
}

}   // namespace astrala::feat_knowledge
