// Helpers shared by the workspace engine (Python str / re / db.py kv semantics).
// Python reference: astrala/workspace.py (_text, est_tokens, new_id, slugify), astrala/db.py (kv_get / kv_set).
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <system_error>

#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "internal.hpp"

namespace astrala::feat_workspace {
namespace detail {

const textlib::Regex& rx(std::string_view pattern, unsigned flags) {
    static std::mutex mutex;   // guards cache; entries are never removed, so references stay valid
    static std::map<std::pair<std::string, unsigned>, textlib::Regex> cache;
    std::lock_guard lock(mutex);
    auto key = std::make_pair(std::string(pattern), flags);
    if (auto it = cache.find(key); it != cache.end()) return it->second;
    auto compiled = textlib::Regex::compile(pattern, textlib::RegexOptions{flags, false});
    if (!compiled) {
        // A constant pattern of this file failed to compile: a programming error, caught by the tests.
        std::fputs("feat_workspace: constant pattern refused by textlib\n", stderr);
        std::abort();
    }
    return cache.emplace(std::move(key), std::move(*compiled)).first->second;
}

bool re_match(std::string_view pattern, std::string_view text, unsigned flags) {
    auto m = rx(pattern, flags).match(text);
    return m && m->has_value();
}

bool re_search(std::string_view pattern, std::string_view text, unsigned flags) {
    auto m = rx(pattern, flags).search(text);
    return m && m->has_value();
}

// Python repr() of a str (quote choice as CPython; control characters escaped).
std::string py_repr(std::string_view s) {
    const bool dq = s.find('\'') != std::string_view::npos && s.find('"') == std::string_view::npos;
    const char q = dq ? '"' : '\'';
    std::string out(1, q);
    for (char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '\\') out += "\\\\";
        else if (c == q) out += std::format("\\{}", c);
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (u < 0x20 || u == 0x7f) out += std::format("\\x{:02x}", u);
        else out += c;
    }
    out += q;
    return out;
}

namespace {
std::string py_repr_value(const Json& v) {
    if (v.is_string()) return py_repr(v.str());
    if (v.is_array()) {
        std::string out = "[";
        bool first = true;
        for (const auto& x : v.items()) {
            if (!first) out += ", ";
            first = false;
            out += py_repr_value(x);
        }
        return out + "]";
    }
    return py_str(v);
}

bool is_space_at(std::string_view s, std::size_t i, std::size_t& width) noexcept {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c == ' ' || (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x1f)) {
        width = 1;
        return true;
    }
    // U+0085, U+00A0 (C2 85 / C2 A0), U+2000..U+200A, U+2028, U+2029, U+202F, U+205F (E2 80/81 ..), U+3000 (E3 80 80),
    // U+1680 (E1 9A 80).
    auto at = [&](std::size_t k) -> unsigned { return k < s.size() ? static_cast<unsigned char>(s[k]) : 0u; };
    if (c == 0xc2 && (at(i + 1) == 0x85 || at(i + 1) == 0xa0)) {
        width = 2;
        return true;
    }
    if (c == 0xe2 && at(i + 1) == 0x80 && ((at(i + 2) >= 0x80 && at(i + 2) <= 0x8a) || at(i + 2) == 0xa8 || at(i + 2) == 0xa9 || at(i + 2) == 0xaf)) {
        width = 3;
        return true;
    }
    if (c == 0xe2 && at(i + 1) == 0x81 && at(i + 2) == 0x9f) {
        width = 3;
        return true;
    }
    if ((c == 0xe3 && at(i + 1) == 0x80 && at(i + 2) == 0x80) || (c == 0xe1 && at(i + 1) == 0x9a && at(i + 2) == 0x80)) {
        width = 3;
        return true;
    }
    return false;
}

// Start of the code point that ends just before byte `end`.
std::size_t prev_cp(std::string_view s, std::size_t end) noexcept {
    std::size_t i = end - 1;
    std::size_t steps = 0;
    while (i > 0 && steps < 3 && (static_cast<unsigned char>(s[i]) & 0xc0) == 0x80) {
        --i;
        ++steps;
    }
    return i;
}
}   // namespace

std::string py_str(const Json& v) {
    switch (v.kind()) {
        case Json::Kind::null: return "None";
        case Json::Kind::boolean: return v.bool_or(false) ? "True" : "False";
        case Json::Kind::integer: return std::to_string(v.int_or(0));
        case Json::Kind::real: return python_float_repr(v.double_or(0.0), false);
        case Json::Kind::string: return v.str();
        case Json::Kind::array: return py_repr_value(v);
        case Json::Kind::object: {
            std::string out = "{";
            bool first = true;
            for (const auto& [k, x] : v.members()) {
                if (!first) out += ", ";
                first = false;
                out += py_repr(k) + ": " + py_repr_value(x);
            }
            return out + "}";
        }
    }
    return {};
}

std::string_view py_lstrip(std::string_view s) noexcept {
    std::size_t i = 0, w = 0;
    while (i < s.size() && is_space_at(s, i, w)) i += w;
    return s.substr(i);
}

std::string_view py_rstrip(std::string_view s) noexcept {
    std::size_t end = s.size(), w = 0;
    while (end > 0) {
        const std::size_t start = prev_cp(s, end);
        if (!is_space_at(s, start, w) || start + w != end) break;
        end = start;
    }
    return s.substr(0, end);
}

std::string_view py_strip(std::string_view s) noexcept { return py_rstrip(py_lstrip(s)); }

std::string decode_replace(std::string_view bytes) { return repair_utf8(bytes); }

Error invalid(std::string message) { return Error{"invalid", std::move(message), 400}; }

Result<Json> rows_json(db::Database& db, std::string_view sql, std::vector<db::Value> params) {
    auto rows = db.query(sql, std::span<const db::Value>(params));
    if (!rows) return std::unexpected(rows.error());
    return db::to_json(std::span<const db::Row>(*rows), db::BlobPolicy::error);
}

Result<Json> row_json(db::Database& db, std::string_view sql, std::vector<db::Value> params) {
    auto row = db.one(sql, std::span<const db::Value>(params));
    if (!row) return std::unexpected(row.error());
    if (!row->has_value()) return Json();
    return db::to_json(**row, db::BlobPolicy::error);
}

Result<std::int64_t> count(db::Database& db, std::string_view sql, std::vector<db::Value> params) {
    auto row = db.one(sql, std::span<const db::Value>(params));
    if (!row) return std::unexpected(row.error());
    if (!row->has_value()) return std::int64_t{0};
    return (*row)->int_or("n", 0);
}

Json kv_get(db::Database& db, std::string_view key) {
    auto v = db::kv_get(db, key, Json());
    return v ? *v : Json();
}

Status kv_set(db::Database& db, std::string_view key, const Json& value) {
    return db.kv_set_text(key, python_json_dumps(value, PythonDumpOptions{.ensure_ascii = false}));
}

double now() noexcept { return db::unix_now(); }

std::optional<std::string> read_small(const std::filesystem::path& p, std::size_t max_bytes) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(p, ec);
    if (ec || size > max_bytes) return std::nullopt;
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    std::string data(static_cast<std::size_t>(size), '\0');
    in.read(data.data(), static_cast<std::streamsize>(size));
    data.resize(static_cast<std::size_t>(in.gcount()));
    return decode_replace(data);
}

}   // namespace detail

std::size_t length(std::string_view s) noexcept {
    std::size_t n = 0;
    for (char c : s)
        if ((static_cast<unsigned char>(c) & 0xc0) != 0x80) ++n;
    return n;
}

std::string cut(std::string_view s, std::size_t n) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xc0) != 0x80) {
            if (count == n) return std::string(s.substr(0, i));
            ++count;
        }
    }
    return std::string(s);
}

std::int64_t est_tokens(std::string_view text) noexcept {
    const auto n = length(text);
    return static_cast<std::int64_t>((n + 3) / 4);
}

std::string new_id() { return ids::uuid4_hex().substr(0, 12); }

bool valid_id(std::string_view id) { return detail::re_match(R"(^[A-Za-z0-9_-]{1,64}$)", id); }

std::string slugify(std::string_view name) {
    const std::string lower = to_lower_ascii(name);
    auto replaced = detail::rx(R"([^a-z0-9_-]+)").sub("-", lower);
    std::string s = replaced ? *replaced : std::string();
    s = std::string(trim_chars(s, "-_"));
    return cut(s, 48);
}

Result<std::string> clean_text(const Json& v, std::string_view field, std::size_t limit, bool required) {
    if (!v.is_null() && !v.is_string()) return std::unexpected(detail::invalid(std::format("{} must be text.", field)));
    std::string s;
    for (char c : v.str())
        if (c != '\0') s += c;
    s = std::string(detail::py_strip(s));
    if (required && s.empty()) return std::unexpected(detail::invalid(std::format("{} is required.", field)));
    if (length(s) > limit)
        return std::unexpected(detail::invalid(std::format("{} is too long (at most {} characters).", field, limit)));
    return s;
}

}   // namespace astrala::feat_workspace
