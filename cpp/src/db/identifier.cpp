// Identifier and column-declaration validators. Python reference: astrala/db.py (DB.insert, DB.clear),
// astrala/auth/schema.py (ADDED_COLUMNS), astrala/insights.py (`re.fullmatch(r"\w+", table)`).
#include "astrala/db/identifier.hpp"

#include <array>
#include <format>

namespace astrala::db {

namespace {
constexpr bool is_alpha(char c) noexcept { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
constexpr bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
constexpr char lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}
}   // namespace

bool identifier_valid(std::string_view name) noexcept {
    if (name.empty() || name.size() > kMaxIdentifierBytes) return false;
    if (!is_alpha(name.front())) return false;
    for (char c : name) {
        if (!is_alpha(c) && !is_digit(c)) return false;
    }
    if (name.size() >= 7 && iequals(name.substr(0, 7), "sqlite_")) return false;
    return true;
}

Result<std::string> quote_identifier(std::string_view name) {
    if (!identifier_valid(name)) return fail("invalid", "invalid SQL identifier", 400);
    return std::format("\"{}\"", name);
}

namespace {
// Splits on single spaces; false on empty tokens (double spaces, leading/trailing space).
bool next_token(std::string_view& rest, std::string_view& token) noexcept {
    if (rest.empty()) return false;
    const auto sp = rest.find(' ');
    token = rest.substr(0, sp);
    rest = sp == std::string_view::npos ? std::string_view() : rest.substr(sp + 1);
    return !token.empty();
}

bool literal_valid(std::string_view t) noexcept {
    if (iequals(t, "NULL")) return true;
    if (t.size() >= 2 && t.front() == '\'' && t.back() == '\'') {
        for (char c : t.substr(1, t.size() - 2)) {
            const bool ok = is_alpha(c) || is_digit(c) || c == ' ' || c == '.' || c == ':' || c == '/' || c == '-' || c == '[' ||
                            c == ']' || c == '{' || c == '}' || c == ',';
            if (!ok) return false;
        }
        return true;
    }
    std::size_t i = 0;
    if (i < t.size() && t[i] == '-') ++i;
    const std::size_t start = i;
    while (i < t.size() && is_digit(t[i])) ++i;
    if (i == start) return false;
    if (i < t.size() && t[i] == '.') {
        ++i;
        const std::size_t frac = i;
        while (i < t.size() && is_digit(t[i])) ++i;
        if (i == frac) return false;
    }
    return i == t.size();
}
}   // namespace

bool column_decl_valid(std::string_view decl) noexcept {
    if (decl.empty() || decl.size() > kMaxColumnDeclBytes) return false;
    // A quoted default may contain spaces: split it off first.
    std::string_view head = decl;
    std::string_view quoted;
    if (const auto q = decl.find('\''); q != std::string_view::npos) {
        head = decl.substr(0, q);
        quoted = decl.substr(q);
        if (head.empty() || head.back() != ' ') return false;
        head.remove_suffix(1);
    }
    if (head.empty() || head.front() == ' ' || head.back() == ' ' || head.find("  ") != std::string_view::npos) return false;
    std::string_view rest = head;
    std::string_view tok;
    if (!next_token(rest, tok)) return false;
    static constexpr std::array<std::string_view, 6> kTypes{"INTEGER", "BIGINT", "TEXT", "REAL", "BLOB", "NUMERIC"};
    bool type_ok = false;
    for (auto t : kTypes) type_ok = type_ok || iequals(tok, t);
    if (!type_ok && iequals(tok, "DOUBLE")) {
        if (!next_token(rest, tok) || !iequals(tok, "PRECISION")) return false;
        type_ok = true;
    }
    if (!type_ok) return false;
    bool seen_not_null = false;
    bool seen_default = false;
    while (!rest.empty()) {
        if (!next_token(rest, tok)) return false;
        if (iequals(tok, "NOT") && !seen_not_null && !seen_default) {
            if (!next_token(rest, tok) || !iequals(tok, "NULL")) return false;
            seen_not_null = true;
        } else if (iequals(tok, "DEFAULT") && !seen_default) {
            seen_default = true;
            if (rest.empty()) {
                if (quoted.empty()) return false;
                if (!literal_valid(quoted)) return false;
                quoted = {};
            } else {
                if (!next_token(rest, tok) || !literal_valid(tok)) return false;
                if (!rest.empty()) return false;
            }
        } else {
            return false;
        }
    }
    return quoted.empty();
}

}   // namespace astrala::db
