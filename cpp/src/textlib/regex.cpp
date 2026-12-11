// Linear-time regular expressions (Pike VM) with Python `re` syntax, error texts and match semantics.
//
// Matches: Python 3.14 re/_parser.py (syntax, error messages and positions), re/_compiler.py (IGNORECASE rules),
// _sre (match semantics: leftmost-first, empty-iteration rule of repeats, finditer/sub/split empty-match rules,
// template expansion); astrala/studio.py regex_problem (port at the end of this file).
// No backtracking: every thread list holds each program counter at most once per text position.
#include "astrala/textlib/regex.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <format>
#include <limits>
#include <map>
#include <numeric>
#include <span>
#include <utility>

#include "astrala/base/saturating.hpp"
#include "astrala/base/text.hpp"

namespace astrala::textlib {

namespace {

struct UniRange {
    char32_t lo, hi;
};
struct UniPair {
    char32_t cp, lower;
};
struct UniEq {
    char32_t cp;
    std::uint32_t offset, count;
};
#include "unicode_tables.inc"

constexpr std::size_t kInf = std::numeric_limits<std::size_t>::max();
constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();
constexpr std::size_t kPyMaxRepeat = 4294967295u;   // Python MAXREPEAT
constexpr std::size_t kPyMaxGroups = 1073741823u;   // Python MAXGROUPS (2**30 - 1) on 64-bit builds
constexpr char32_t kNoChar = 0xFFFFFFFFu;

template <std::size_t N>
bool in_table(const UniRange (&t)[N], char32_t c) noexcept {
    const auto it = std::upper_bound(std::begin(t), std::end(t), c, [](char32_t v, const UniRange& r) { return v < r.lo; });
    return it != std::begin(t) && c <= std::prev(it)->hi;
}

bool uni_word(char32_t c) noexcept { return c < 128 ? (c == '_' || (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z')) : in_table(kWordRanges, c); }
bool uni_digit(char32_t c) noexcept { return c < 128 ? (c >= '0' && c <= '9') : in_table(kDigitRanges, c); }
bool uni_space(char32_t c) noexcept { return in_table(kSpaceRanges, c); }
bool uni_cased(char32_t c) noexcept { return in_table(kCasedRanges, c); }
bool ascii_word(char32_t c) noexcept { return c < 128 && uni_word(c); }
bool ascii_digit(char32_t c) noexcept { return c >= '0' && c <= '9'; }
bool ascii_space(char32_t c) noexcept { return c == ' ' || (c >= 9 && c <= 13); }
bool ascii_alpha(char32_t c) noexcept { return (c | 32) >= 'a' && (c | 32) <= 'z'; }

char32_t uni_lower(char32_t c) noexcept {
    const auto it = std::lower_bound(std::begin(kLowerMap), std::end(kLowerMap), c, [](const UniPair& p, char32_t v) { return p.cp < v; });
    return it != std::end(kLowerMap) && it->cp == c ? it->lower : c;
}
char32_t ascii_lower(char32_t c) noexcept { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

// The characters `c` matches under Unicode IGNORECASE (Python: lower(ch) in {lower(c)} + fixes); empty = only c.
std::span<const char32_t> uni_equivalents(char32_t c) noexcept {
    const auto it = std::lower_bound(std::begin(kEqIndex), std::end(kEqIndex), c, [](const UniEq& e, char32_t v) { return e.cp < v; });
    if (it == std::end(kEqIndex) || it->cp != c) return {};
    return std::span<const char32_t>(kEqPool).subspan(it->offset, it->count);
}

// ------------------------------------------------------------------ character classes

enum Cat : unsigned { kCatWord = 1, kCatNotWord = 2, kCatDigit = 4, kCatNotDigit = 8, kCatSpace = 16, kCatNotSpace = 32 };

struct CharClass {
    std::vector<std::pair<char32_t, char32_t>> ranges;   // sorted, merged
    unsigned cats = 0;
    bool negate = false;
    bool icase = false;
    bool ascii = false;                                  // ASCII categories / ASCII case rules
    bool hascased = false;
    std::array<std::uint64_t, 2> low{};                  // precomputed answer for code points < 128

    bool in_ranges(char32_t c) const noexcept {
        const auto it = std::upper_bound(ranges.begin(), ranges.end(), c, [](char32_t v, const auto& r) { return v < r.first; });
        return it != ranges.begin() && c <= std::prev(it)->second;
    }
    bool cats_hold(char32_t c) const noexcept {
        if (cats == 0) return false;
        const bool w = ascii ? ascii_word(c) : uni_word(c);
        const bool d = ascii ? ascii_digit(c) : uni_digit(c);
        const bool s = ascii ? ascii_space(c) : uni_space(c);
        return ((cats & kCatWord) && w) || ((cats & kCatNotWord) && !w) || ((cats & kCatDigit) && d) ||
               ((cats & kCatNotDigit) && !d) || ((cats & kCatSpace) && s) || ((cats & kCatNotSpace) && !s);
    }
    bool slow(char32_t c) const noexcept {
        bool r = false;
        if (icase && hascased) {
            if (ascii) {
                const char32_t lo = ascii_lower(c);
                r = in_ranges(c) || (ascii_alpha(c) && (in_ranges(lo) || in_ranges(lo - 32))) || cats_hold(lo);
            } else {
                const auto eq = uni_equivalents(c);
                r = eq.empty() ? in_ranges(c) : std::ranges::any_of(eq, [&](char32_t e) { return in_ranges(e); });
                r = r || cats_hold(uni_lower(c));
            }
        } else {
            r = in_ranges(c) || cats_hold(c);
        }
        return r != negate;
    }
    bool test(char32_t c) const noexcept {
        if (c < 128) return ((low[c >> 6] >> (c & 63)) & 1u) != 0;
        return slow(c);
    }
    void finish() {
        std::ranges::sort(ranges);
        std::vector<std::pair<char32_t, char32_t>> merged;
        for (const auto& r : ranges) {
            if (!merged.empty() && r.first <= merged.back().second + 1) merged.back().second = std::max(merged.back().second, r.second);
            else merged.push_back(r);
        }
        ranges = std::move(merged);
        hascased = false;
        if (icase) {
            for (const auto& [lo, hi] : ranges) {
                if (ascii) {
                    hascased = hascased || (lo <= 'Z' && hi >= 'A') || (lo <= 'z' && hi >= 'a');
                } else {
                    const auto it = std::upper_bound(std::begin(kCasedRanges), std::end(kCasedRanges), hi,
                                                     [](char32_t v, const UniRange& u) { return v < u.lo; });
                    hascased = hascased || (it != std::begin(kCasedRanges) && std::prev(it)->hi >= lo);
                }
            }
        }
        low = {};
        for (char32_t c = 0; c < 128; ++c)
            if (slow(c)) low[c >> 6] |= std::uint64_t{1} << (c & 63);
    }
};

// ------------------------------------------------------------------ syntax tree

enum class At : std::uint32_t { bos, bol_m, eos, eol, eol_m, wordb, nwordb, wordb_a, nwordb_a, la_pos, la_neg, lb_pos, lb_neg };
enum class NK { lit, cls, any, at, group, alt, seq, rep };

struct Node {
    NK k = NK::seq;
    char32_t cp = 0;
    bool icase = false, ascii = false, dotall = false, lazy = false;
    std::uint32_t cls = 0;
    At at = At::bos;
    std::size_t group = kNone;          // capture index (group node), kNone = non-capturing
    std::size_t min = 0, max = 0;       // repeat bounds, max == kInf unbounded
    std::size_t reg = 0;                // repeat register slot (repeats of a body that can match empty)
    std::vector<Node> kids;
};

std::pair<std::size_t, std::size_t> width(const Node& n) noexcept {
    switch (n.k) {
        case NK::lit:
        case NK::cls:
        case NK::any: return {1, 1};
        case NK::at: return {0, 0};
        case NK::group: return width(n.kids.front());
        case NK::seq: {
            std::size_t lo = 0, hi = 0;
            for (const auto& k : n.kids) {
                const auto [a, b] = width(k);
                lo = astrala::sat::add(lo, a);
                hi = (hi == kInf || b == kInf) ? kInf : astrala::sat::add(hi, b);
            }
            return {lo, hi};
        }
        case NK::alt: {
            std::size_t lo = kInf, hi = 0;
            for (const auto& k : n.kids) {
                const auto [a, b] = width(k);
                lo = std::min(lo, a);
                hi = std::max(hi, b);
            }
            return {lo == kInf ? 0 : lo, hi};
        }
        case NK::rep: {
            const auto [a, b] = width(n.kids.front());
            return {astrala::sat::mul(a, n.min), (n.max == kInf && b > 0) || b == kInf ? kInf : astrala::sat::mul(b, n.max)};
        }
    }
    return {0, 0};
}

// ------------------------------------------------------------------ program

enum class Op : std::uint8_t { ch, cls, any, anyall, split, jmp, save, assert_, repstart, repcheck, match };

struct Inst {
    Op op = Op::match;
    std::uint32_t x = 0, y = 0, z = 0;
};

}   // namespace

struct Regex::Program {
    std::string pattern;
    std::vector<Inst> code;
    std::vector<CharClass> classes;
    std::size_t ngroups = 0;      // capturing groups (without group 0)
    std::size_t nslots = 0;       // 2 * (ngroups + 1) + repeat registers
    bool anchored = false;        // every match starts at the beginning of the text (\A or ^ without MULTILINE)
    std::array<std::uint64_t, 4> first{};   // possible first bytes of a match (all set = no filter)
    bool first_filter = false;
    std::shared_ptr<const std::vector<std::pair<std::string, std::size_t>>> names;
};

namespace {

// ------------------------------------------------------------------ parser (re/_parser.py)

constexpr unsigned kFlagI = kIgnoreCase, kFlagM = kMultiline, kFlagS = kDotAll, kFlagX = kVerbose, kFlagA = kAscii;
constexpr unsigned kFlagU = 32, kFlagL = 4;

struct Tok {
    char32_t a = 0, b = 0;
    std::size_t len = 0;   // 0 = end of pattern
    bool is(char32_t c) const noexcept { return len == 1 && a == c; }
    bool none() const noexcept { return len == 0; }
};

bool is_digit_ascii(char32_t c) noexcept { return c >= '0' && c <= '9'; }
bool is_oct(char32_t c) noexcept { return c >= '0' && c <= '7'; }
bool is_hex(char32_t c) noexcept { return is_digit_ascii(c) || ((c | 32) >= 'a' && (c | 32) <= 'f'); }

class Parser {
public:
    Parser(std::u32string src, std::string utf8, const RegexOptions& opt) : s_(std::move(src)), utf8_(std::move(utf8)), opt_(opt) {}

    std::u32string s_;
    std::string utf8_;
    RegexOptions opt_;
    std::size_t index_ = 0;
    Tok next_;
    std::optional<Error> err_;
    std::optional<Error> unsupported_;
    unsigned flags_ = 0;                   // global flags
    std::size_t groups_ = 1;               // Python state.groups (1 + opened groups)
    std::vector<bool> closed_{true};
    std::vector<std::pair<std::string, std::size_t>> names_;
    std::vector<CharClass> classes_;
    std::size_t depth_ = 0;
    std::map<std::size_t, std::size_t> groupref_pos_;   // conditional group numbers -> position (checked at the end)

    std::string text(std::u32string_view v) const {
        std::string out;
        for (const char32_t c : v) text::append_utf8(out, c);
        return out;
    }
    std::string tok_text(const Tok& t) const {
        std::string out;
        if (t.len >= 1) text::append_utf8(out, t.a);
        if (t.len >= 2) text::append_utf8(out, t.b);
        return out;
    }
    std::size_t tell() const noexcept { return index_ - next_.len; }

    bool error_at(std::string msg, std::size_t pos, const char* code = "regex_syntax") {
        if (err_) return false;
        std::string m = std::format("{} at position {}", msg, pos);
        if (s_.find(U'\n') != std::u32string::npos) {
            const std::size_t upto = std::min(pos, s_.size());
            const std::size_t line = static_cast<std::size_t>(std::count(s_.begin(), s_.begin() + static_cast<std::ptrdiff_t>(upto), U'\n')) + 1;
            const std::size_t nl = s_.rfind(U'\n', upto == 0 ? 0 : upto - 1);
            const std::size_t col = (nl == std::u32string::npos || upto == 0 || nl >= upto) ? pos + 1 : pos - nl;
            m += std::format(" (line {}, column {})", line, col);
        }
        err_ = Error{code, std::move(m), 400};
        return false;
    }
    bool overflow() {   // Python raises OverflowError (no position)
        if (!err_) err_ = Error{"regex_syntax", "the repetition number is too large", 400};
        return false;
    }
    bool error(std::string msg, std::size_t offset = 0) { return error_at(std::move(msg), tell() - offset); }
    void unsupported(std::string what, std::size_t pos) {
        if (!unsupported_) unsupported_ = Error{"regex_unsupported", std::format("{} at position {}", what, pos), 400};
    }

    bool advance() {
        const std::size_t i = index_;
        if (i >= s_.size()) {
            next_ = {};
            return true;
        }
        if (s_[i] == U'\\') {
            if (i + 1 >= s_.size()) {
                next_ = {};
                return error_at("bad escape (end of pattern)", s_.size() - 1);
            }
            next_ = {s_[i], s_[i + 1], 2};
            index_ = i + 2;
            return true;
        }
        next_ = {s_[i], 0, 1};
        index_ = i + 1;
        return true;
    }
    bool get(Tok& out) {
        out = next_;
        return advance();
    }
    bool match(char32_t c, bool& ok) {
        ok = next_.is(c);
        return ok ? advance() : true;
    }
    void seek(std::size_t i) {
        index_ = i;
        (void)advance();
    }
    bool getuntil(char32_t term, std::string_view name, std::u32string& out) {
        out.clear();
        for (;;) {
            const Tok c = next_;
            if (!advance()) return false;
            if (c.none()) {
                if (out.empty()) return error(std::format("missing {}", name));
                return error(std::format("missing {}, unterminated name", text(std::u32string(1, term))), out.size());
            }
            if (c.is(term)) {
                if (out.empty()) return error(std::format("missing {}", name), 1);
                return true;
            }
            out.push_back(c.a);
            if (c.len == 2) out.push_back(c.b);
        }
    }
    bool getwhile(std::size_t n, bool (*pred)(char32_t) noexcept, std::u32string& out) {
        for (std::size_t k = 0; k < n; ++k) {
            if (next_.len != 1 || !pred(next_.a)) break;
            out.push_back(next_.a);
            if (!advance()) return false;
        }
        return true;
    }

    static bool is_identifier(std::u32string_view n) noexcept {
        if (n.empty()) return false;
        if (!(n[0] == '_' || (uni_word(n[0]) && !uni_digit(n[0]) && !(n[0] < 128 && is_digit_ascii(n[0]))))) return false;
        return std::ranges::all_of(n, [](char32_t c) { return uni_word(c); });
    }

    std::uint32_t add_class(CharClass c) {
        c.finish();
        classes_.push_back(std::move(c));
        return static_cast<std::uint32_t>(classes_.size() - 1);
    }

    // Shared part of _escape/_class_escape: \x \u \U \N and the octal forms; returns true with lit set when it
    // produced a literal, `handled` false when the escape is not one of these.
    bool numeric_escape(Tok esc, bool in_class, bool& handled, char32_t& lit) {
        handled = true;
        const char32_t c = esc.b;
        std::u32string e{U'\\', c};
        auto bad = [&]() { return error(std::format("bad escape {}", text(e)), e.size()); };
        if (c == 'x' || c == 'u' || c == 'U') {
            const std::size_t want = c == 'x' ? 2 : c == 'u' ? 4 : 8;
            if (!getwhile(want, is_hex, e)) return false;
            if (e.size() != want + 2) return error(std::format("incomplete escape {}", text(e)), e.size());
            std::uint64_t v = 0;
            for (std::size_t i = 2; i < e.size(); ++i) v = v * 16 + static_cast<std::uint64_t>(is_digit_ascii(e[i]) ? e[i] - '0' : (e[i] | 32) - 'a' + 10);
            if (v > 0x10FFFF) return bad();
            lit = static_cast<char32_t>(v);
            return true;
        }
        if (c == 'N') {
            bool ok = false;
            if (!match('{', ok)) return false;
            if (!ok) return error("missing {");
            std::u32string name;
            if (!getuntil('}', "character name", name)) return false;
            unsupported("\\N{...} named characters are not supported", tell() - name.size() - 4);
            lit = 0;
            return true;
        }
        if (c == '0' && !in_class) {
            if (!getwhile(2, is_oct, e)) return false;
            std::uint32_t v = 0;
            for (std::size_t i = 1; i < e.size(); ++i) v = v * 8 + (e[i] - '0');
            lit = v;
            return true;
        }
        if (in_class && is_oct(c)) {
            if (!getwhile(2, is_oct, e)) return false;
            std::uint32_t v = 0;
            for (std::size_t i = 1; i < e.size(); ++i) v = v * 8 + (e[i] - '0');
            if (v > 0377) return error(std::format("octal escape value {} outside of range 0-0o377", text(e)), e.size());
            lit = v;
            return true;
        }
        if (in_class && is_digit_ascii(c)) return bad();
        handled = false;
        return true;
    }

    static char32_t simple_escape(char32_t c) noexcept {
        switch (c) {
            case 'a': return 7;
            case 'b': return 8;
            case 'f': return 12;
            case 'n': return 10;
            case 'r': return 13;
            case 't': return 9;
            case 'v': return 11;
            case '\\': return '\\';
            default: return kNoChar;
        }
    }
    static unsigned category(char32_t c) noexcept {
        switch (c) {
            case 'd': return kCatDigit;
            case 'D': return kCatNotDigit;
            case 's': return kCatSpace;
            case 'S': return kCatNotSpace;
            case 'w': return kCatWord;
            case 'W': return kCatNotWord;
            default: return 0;
        }
    }

    // A class escape: a literal (cat == 0) or a category.
    bool class_escape(Tok esc, char32_t& lit, unsigned& cat) {
        cat = 0;
        if (const char32_t v = simple_escape(esc.b); v != kNoChar) {
            lit = v;
            return true;
        }
        if ((cat = category(esc.b)) != 0) return true;
        bool handled = false;
        if (!numeric_escape(esc, true, handled, lit)) return false;
        if (handled) return true;
        if (esc.b < 128 && ascii_alpha(esc.b)) return error(std::format("bad escape {}", tok_text(esc)), 2);
        lit = esc.b;
        return true;
    }

    CharClass new_class(unsigned fl) const {
        CharClass c;
        c.icase = (fl & kFlagI) != 0;
        c.ascii = (fl & kFlagA) != 0;
        return c;
    }
    Node lit_node(char32_t cp, unsigned fl) const {
        Node n;
        n.k = NK::lit;
        n.cp = cp;
        n.icase = (fl & kFlagI) != 0;
        n.ascii = (fl & kFlagA) != 0;
        return n;
    }

    // An escape outside a class (_escape).
    bool escape(Tok esc, unsigned fl, Node& out, std::size_t start_pos) {
        const char32_t c = esc.b;
        Node n;
        switch (c) {
            case 'A': n.k = NK::at; n.at = At::bos; out = n; return true;
            case 'Z': n.k = NK::at; n.at = At::eos; out = n; return true;
            case 'b': n.k = NK::at; n.at = (fl & kFlagA) ? At::wordb_a : At::wordb; out = n; return true;
            case 'B': n.k = NK::at; n.at = (fl & kFlagA) ? At::nwordb_a : At::nwordb; out = n; return true;
            default: break;
        }
        if (const unsigned cat = category(c); cat != 0) {
            CharClass cc = new_class(fl);
            cc.cats = cat;
            n.k = NK::cls;
            n.cls = add_class(std::move(cc));
            out = std::move(n);
            return true;
        }
        if (const char32_t v = simple_escape(c); v != kNoChar) {
            out = lit_node(v, fl);
            return true;
        }
        bool handled = false;
        char32_t lit = 0;
        if (!numeric_escape(esc, false, handled, lit)) return false;
        if (handled) {
            out = lit_node(lit, fl);
            return true;
        }
        if (is_digit_ascii(c)) {
            std::u32string e{U'\\', c};
            if (next_.len == 1 && is_digit_ascii(next_.a)) {
                e.push_back(next_.a);
                if (!advance()) return false;
                if (is_oct(e[1]) && is_oct(e[2]) && next_.len == 1 && is_oct(next_.a)) {
                    e.push_back(next_.a);
                    if (!advance()) return false;
                    const std::uint32_t v = (e[1] - '0') * 64 + (e[2] - '0') * 8 + (e[3] - '0');
                    if (v > 0377) return error(std::format("octal escape value {} outside of range 0-0o377", text(e)), e.size());
                    out = lit_node(v, fl);
                    return true;
                }
            }
            std::size_t g = 0;
            for (std::size_t i = 1; i < e.size(); ++i) g = g * 10 + (e[i] - '0');
            if (g < groups_) {
                if (!closed_[g]) return error("cannot refer to an open group", e.size());
                unsupported("back-references are not supported", start_pos);
                n.k = NK::seq;   // placeholder; the pattern is refused
                out = std::move(n);
                return true;
            }
            return error(std::format("invalid group reference {}", g), e.size() - 1);
        }
        if (c < 128 && ascii_alpha(c)) return error(std::format("bad escape {}", tok_text(esc)), 2);
        out = lit_node(c, fl);
        return true;
    }

    // (?flags) / (?flags-flags:...): returns false on error; `global` true for the (?flags) form.
    bool parse_flags(Tok ch, unsigned& add, unsigned& del, bool& global) {
        auto flag_of = [](const Tok& t) -> unsigned {
            if (t.len != 1) return 0;
            switch (t.a) {
                case 'i': return kFlagI;
                case 'L': return kFlagL;
                case 'm': return kFlagM;
                case 's': return kFlagS;
                case 'x': return kFlagX;
                case 'a': return kFlagA;
                case 'u': return kFlagU;
                default: return 0;
            }
        };
        auto isalpha_tok = [](const Tok& t) { return t.len == 1 && uni_word(t.a) && !uni_digit(t.a) && t.a != '_'; };
        constexpr unsigned type_flags = kFlagA | kFlagL | kFlagU;
        add = del = 0;
        global = false;
        if (!ch.is('-')) {
            for (;;) {
                const unsigned f = flag_of(ch);
                if (f == kFlagL) return error("bad inline flags: cannot use 'L' flag with a str pattern");
                add |= f;
                if ((f & type_flags) && (add & type_flags) != f) return error("bad inline flags: flags 'a', 'u' and 'L' are incompatible");
                if (!get(ch)) return false;
                if (ch.none()) return error("missing -, : or )");
                if (ch.is(')') || ch.is('-') || ch.is(':')) break;
                if (flag_of(ch) == 0) return error(isalpha_tok(ch) ? "unknown flag" : "missing -, : or )", ch.len);
            }
        }
        if (ch.is(')')) {
            global = true;
            return true;
        }
        if (ch.is('-')) {
            if (!get(ch)) return false;
            if (ch.none()) return error("missing flag");
            if (flag_of(ch) == 0) return error(isalpha_tok(ch) ? "unknown flag" : "missing flag", ch.len);
            for (;;) {
                const unsigned f = flag_of(ch);
                if (f & type_flags) return error("bad inline flags: cannot turn off flags 'a', 'u' and 'L'");
                del |= f;
                if (!get(ch)) return false;
                if (ch.none()) return error("missing :");
                if (ch.is(':')) break;
                if (flag_of(ch) == 0) return error(isalpha_tok(ch) ? "unknown flag" : "missing :", ch.len);
            }
        }
        if (add & del) return error("bad inline flags: flag turned on and off", 1);
        return true;
    }

    static unsigned combine(unsigned fl, unsigned add, unsigned del) noexcept {
        if (add & (kFlagA | kFlagU | kFlagL)) fl &= ~(kFlagA | kFlagU | kFlagL);
        return (fl | add) & ~del;
    }

    // _parse_sub: alternatives until ')' or the end.
    bool parse_sub(unsigned fl, bool verbose, std::size_t nested, Node& out) {
        if (++depth_ > kRegexMaxNesting) return error_at("too many nested groups (limit of this engine)", tell(), "regex_limit");
        Node alt;
        alt.k = NK::alt;
        for (;;) {
            if (nested == 0 && !alt.kids.empty()) {   // Python re-reads the global flags after each top-level '|'
                fl = combine(fl, flags_ & (kFlagI | kFlagM | kFlagS | kFlagX | kFlagA), 0);
                verbose = (flags_ & kFlagX) != 0;
            }
            Node seq;
            if (!parse_seq(fl, verbose, nested + 1, nested == 0 && alt.kids.empty(), seq)) return false;
            alt.kids.push_back(std::move(seq));
            bool bar = false;
            if (!match('|', bar)) return false;
            if (!bar) break;
        }
        --depth_;
        out = std::move(alt);
        return true;
    }

    bool parse_set(unsigned fl, std::size_t here, Node& out) {
        CharClass cc = new_class(fl);
        bool negate = false;
        if (!match('^', negate)) return false;
        cc.negate = negate;
        bool any_item = false;
        for (;;) {
            Tok t;
            if (!get(t)) return false;
            if (t.none()) return error("unterminated character set", tell() - here);
            if (t.is(']') && any_item) break;
            char32_t lit1 = 0;
            unsigned cat1 = 0;
            if (t.len == 2) {
                if (!class_escape(t, lit1, cat1)) return false;
            } else {
                lit1 = t.a;
            }
            bool dash = false;
            if (!match('-', dash)) return false;
            if (dash) {
                Tok that;
                if (!get(that)) return false;
                if (that.none()) return error("unterminated character set", tell() - here);
                if (that.is(']')) {
                    if (cat1) cc.cats |= cat1;
                    else cc.ranges.emplace_back(lit1, lit1);
                    cc.ranges.emplace_back(U'-', U'-');
                    break;
                }
                char32_t lit2 = 0;
                unsigned cat2 = 0;
                if (that.len == 2) {
                    if (!class_escape(that, lit2, cat2)) return false;
                } else {
                    lit2 = that.a;
                }
                if (cat1 || cat2 || lit2 < lit1)
                    return error(std::format("bad character range {}-{}", tok_text(t), tok_text(that)), t.len + 1 + that.len);
                cc.ranges.emplace_back(lit1, lit2);
            } else if (cat1) {
                cc.cats |= cat1;
            } else {
                cc.ranges.emplace_back(lit1, lit1);
            }
            any_item = true;
        }
        out.k = NK::cls;
        out.cls = add_class(std::move(cc));
        return true;
    }

    // _parse: one alternative (a sequence of items with their repeats).
    bool parse_seq(unsigned fl, bool verbose, std::size_t nested, bool first, Node& out) {
        Node seq;
        seq.k = NK::seq;
        for (;;) {
            if (next_.none() || next_.is('|') || next_.is(')')) break;
            Tok t;
            if (!get(t)) return false;
            if (verbose) {
                if (t.len == 1 && (t.a == ' ' || (t.a >= 9 && t.a <= 13))) continue;
                if (t.is('#')) {
                    for (;;) {
                        Tok c;
                        if (!get(c)) return false;
                        if (c.none() || c.is('\n')) break;
                    }
                    continue;
                }
            }
            const std::size_t tok_start = tell() - t.len;
            if (t.len == 2) {
                Node n;
                if (!escape(t, fl, n, tok_start)) return false;
                seq.kids.push_back(std::move(n));
                continue;
            }
            const char32_t c = t.a;
            if (c == '[') {
                Node n;
                if (!parse_set(fl, tell() - 1, n)) return false;
                seq.kids.push_back(std::move(n));
            } else if (c == '*' || c == '+' || c == '?' || c == '{') {
                const std::size_t here = tell();
                std::size_t mn = 0, mx = kInf;
                if (c == '?') mx = 1;
                else if (c == '+') mn = 1;
                else if (c == '{') {
                    if (next_.is('}')) {
                        seq.kids.push_back(lit_node(c, fl));
                        continue;
                    }
                    std::u32string lo, hi;
                    while (next_.len == 1 && is_digit_ascii(next_.a)) {
                        lo.push_back(next_.a);
                        if (!advance()) return false;
                    }
                    bool comma = false;
                    if (!match(',', comma)) return false;
                    if (comma) {
                        while (next_.len == 1 && is_digit_ascii(next_.a)) {
                            hi.push_back(next_.a);
                            if (!advance()) return false;
                        }
                    } else {
                        hi = lo;
                    }
                    bool close = false;
                    if (!match('}', close)) return false;
                    if (!close) {
                        seq.kids.push_back(lit_node(c, fl));
                        seek(here);
                        if (err_) return false;
                        continue;
                    }
                    auto num = [](const std::u32string& d) {
                        std::size_t v = 0;
                        for (const char32_t x : d) v = astrala::sat::add(astrala::sat::mul(v, std::size_t{10}), static_cast<std::size_t>(x - '0'));
                        return v;
                    };
                    if (!lo.empty()) {
                        mn = num(lo);
                        if (mn >= kPyMaxRepeat) return overflow();
                    }
                    if (!hi.empty()) {
                        mx = num(hi);
                        if (mx >= kPyMaxRepeat) return overflow();
                        if (mx < mn) return error("min repeat greater than max repeat", tell() - here);
                    }
                }
                if (seq.kids.empty() || seq.kids.back().k == NK::at) return error("nothing to repeat", tell() - here + 1);
                if (seq.kids.back().k == NK::rep) return error("multiple repeat", tell() - here + 1);
                Node item = std::move(seq.kids.back());
                seq.kids.pop_back();
                Node rep;
                rep.k = NK::rep;
                rep.min = mn;
                rep.max = mx;
                bool q = false, plus = false;
                if (!match('?', q)) return false;
                if (q) rep.lazy = true;
                else {
                    if (!match('+', plus)) return false;
                    if (plus) unsupported("possessive repeats are not supported", tell() - 1);
                }
                rep.kids.push_back(std::move(item));
                seq.kids.push_back(std::move(rep));
            } else if (c == '.') {
                Node n;
                n.k = NK::any;
                n.dotall = (fl & kFlagS) != 0;
                seq.kids.push_back(std::move(n));
            } else if (c == '(') {
                const std::size_t start = tell() - 1;
                bool capture = true, q = false;
                std::u32string name;
                bool has_name = false;
                unsigned add = 0, del = 0;
                if (!match('?', q)) return false;
                if (q) {
                    Tok ch;
                    if (!get(ch)) return false;
                    if (ch.none()) return error("unexpected end of pattern");
                    if (ch.is('P')) {
                        bool lt = false, eq = false;
                        if (!match('<', lt)) return false;
                        if (lt) {
                            if (!getuntil('>', "group name", name)) return false;
                            if (!is_identifier(name)) return error(std::format("bad character in group name '{}'", text(name)), name.size() + 1);
                            has_name = true;
                        } else {
                            if (!match('=', eq)) return false;
                            if (eq) {
                                if (!getuntil(')', "group name", name)) return false;
                                if (!is_identifier(name)) return error(std::format("bad character in group name '{}'", text(name)), name.size() + 1);
                                const std::string nm = text(name);
                                const auto it = std::ranges::find(names_, nm, &std::pair<std::string, std::size_t>::first);
                                if (it == names_.end()) return error(std::format("unknown group name '{}'", nm), name.size() + 1);
                                if (!closed_[it->second]) return error("cannot refer to an open group", name.size() + 1);
                                unsupported("back-references are not supported", start);
                                seq.kids.push_back(Node{});
                                continue;
                            }
                            Tok x;
                            if (!get(x)) return false;
                            if (x.none()) return error("unexpected end of pattern");
                            return error(std::format("unknown extension ?P{}", tok_text(x)), x.len + 2);
                        }
                    } else if (ch.is(':')) {
                        capture = false;
                    } else if (ch.is('#')) {
                        for (;;) {
                            if (next_.none()) return error("missing ), unterminated comment", tell() - start);
                            Tok x;
                            if (!get(x)) return false;
                            if (x.is(')')) break;
                        }
                        continue;
                    } else if (ch.is('=') || ch.is('!') || ch.is('<')) {
                        bool behind = false;
                        bool negative = ch.is('!');
                        if (ch.is('<')) {
                            Tok x;
                            if (!get(x)) return false;
                            if (x.none()) return error("unexpected end of pattern");
                            if (!x.is('=') && !x.is('!')) return error(std::format("unknown extension ?<{}", tok_text(x)), x.len + 2);
                            behind = true;
                            negative = x.is('!');
                        }
                        Node body;
                        if (!parse_sub(fl, verbose, nested + 1, body)) return false;
                        bool close = false;
                        if (!match(')', close)) return false;
                        if (!close) return error("missing ), unterminated subpattern", tell() - start);
                        if (behind) {
                            const auto [lo, hi] = width(body);
                            if (lo != hi) {
                                // Python raises this from the compiler, without a position.
                                if (!err_) err_ = Error{"regex_syntax", "look-behind requires fixed-width pattern", 400};
                                return false;
                            }
                        }
                        Node n;
                        if (opt_.allow_char_lookaround && single_char(body, fl, n.cls)) {
                            n.k = NK::at;
                            n.at = behind ? (negative ? At::lb_neg : At::lb_pos) : (negative ? At::la_neg : At::la_pos);
                        } else {
                            unsupported("look-ahead and look-behind are not supported", start);
                        }
                        seq.kids.push_back(std::move(n));
                        continue;
                    } else if (ch.is('(')) {
                        std::u32string cond;
                        if (!getuntil(')', "group name", cond)) return false;
                        const bool decimal = std::ranges::all_of(cond, [](char32_t x) { return is_digit_ascii(x); });
                        if (!decimal) {
                            if (!is_identifier(cond)) return error(std::format("bad character in group name '{}'", text(cond)), cond.size() + 1);
                            const std::string nm = text(cond);
                            if (std::ranges::find(names_, nm, &std::pair<std::string, std::size_t>::first) == names_.end())
                                return error(std::format("unknown group name '{}'", nm), cond.size() + 1);
                        } else {
                            std::size_t g = 0;
                            for (const char32_t x : cond) g = astrala::sat::add(astrala::sat::mul(g, std::size_t{10}), static_cast<std::size_t>(x - '0'));
                            if (g == 0) return error("bad group number", cond.size() + 1);
                            if (g >= kPyMaxGroups) return error(std::format("invalid group reference {}", g), cond.size() + 1);
                            if (!groupref_pos_.contains(g)) groupref_pos_.emplace(g, tell() - cond.size() - 1);
                        }
                        unsupported("conditional groups are not supported", start);
                        Node yes, no;
                        if (!parse_seq(fl, verbose, nested + 1, false, yes)) return false;
                        bool bar = false;
                        if (!match('|', bar)) return false;
                        if (bar) {
                            if (!parse_seq(fl, verbose, nested + 1, false, no)) return false;
                            if (next_.is('|')) return error("conditional backref with more than two branches");
                        }
                        bool close = false;
                        if (!match(')', close)) return false;
                        if (!close) return error("missing ), unterminated subpattern", tell() - start);
                        seq.kids.push_back(Node{});
                        continue;
                    } else if (ch.is('>')) {
                        unsupported("atomic groups are not supported", start);
                        capture = false;
                    } else if (ch.len == 1 && (ch.a == '-' || std::u32string_view(U"iLmsxau").find(ch.a) != std::u32string_view::npos)) {
                        bool global = false;
                        if (!parse_flags(ch, add, del, global)) return false;
                        if (global) {
                            if (!first || !seq.kids.empty()) return error("global flags not at the start of the expression", tell() - start);
                            flags_ |= add;
                            fl = combine(fl, add, 0);
                            if (add & kFlagU) fl &= ~kFlagA;
                            verbose = (flags_ & kFlagX) != 0 || verbose;
                            continue;
                        }
                        capture = false;
                    } else {
                        return error(std::format("unknown extension ?{}", tok_text(ch)), ch.len + 1);
                    }
                }
                std::size_t gid = kNone;
                if (capture) {
                    gid = groups_++;
                    closed_.push_back(false);
                    if (gid > kRegexMaxGroups) return error_at("too many groups (limit of this engine)", start, "regex_limit");
                    if (gid > kPyMaxGroups) return error("too many groups");
                    if (has_name) {
                        const std::string nm = text(name);
                        const auto it = std::ranges::find(names_, nm, &std::pair<std::string, std::size_t>::first);
                        if (it != names_.end())
                            return error(std::format("redefinition of group name '{}' as group {}; was group {}", nm, gid, it->second), name.size() + 1);
                        names_.emplace_back(nm, gid);
                    }
                }
                const bool sub_verbose = (verbose || (add & kFlagX)) && !(del & kFlagX);
                Node body;
                if (!parse_sub(combine(fl, add, del), sub_verbose, nested + 1, body)) return false;
                bool close = false;
                if (!match(')', close)) return false;
                if (!close) return error("missing ), unterminated subpattern", tell() - start);
                if (gid != kNone) closed_[gid] = true;
                Node g;
                g.k = NK::group;
                g.group = gid;
                g.kids.push_back(std::move(body));
                seq.kids.push_back(std::move(g));
            } else if (c == '^') {
                Node n;
                n.k = NK::at;
                n.at = (fl & kFlagM) ? At::bol_m : At::bos;
                seq.kids.push_back(std::move(n));
            } else if (c == '$') {
                Node n;
                n.k = NK::at;
                n.at = (fl & kFlagM) ? At::eol_m : At::eol;
                seq.kids.push_back(std::move(n));
            } else {
                seq.kids.push_back(lit_node(c, fl));
            }
        }
        out = std::move(seq);
        return true;
    }

    // True if `body` is exactly one character test; its class index goes to cls.
    bool single_char(const Node& body, unsigned fl, std::uint32_t& cls) {
        const Node* n = &body;
        while (true) {
            if (n->k == NK::alt && n->kids.size() == 1) n = &n->kids.front();
            else if (n->k == NK::seq && n->kids.size() == 1) n = &n->kids.front();
            else if (n->k == NK::group && n->group == kNone) n = &n->kids.front();
            else break;
        }
        if (n->k == NK::cls) {
            cls = n->cls;
            return true;
        }
        if (n->k == NK::lit) {
            CharClass c = new_class(n->icase ? (fl | kFlagI) : (fl & ~kFlagI));
            c.ascii = n->ascii;
            c.ranges.emplace_back(n->cp, n->cp);
            cls = add_class(std::move(c));
            return true;
        }
        if (n->k == NK::any) {
            CharClass c = new_class(0);
            if (n->dotall) c.ranges.emplace_back(0, 0x10FFFF), c.ranges.emplace_back(0xDC80, 0xDCFF);
            else c.ranges.emplace_back(0, 9), c.ranges.emplace_back(11, 0x10FFFF);
            cls = add_class(std::move(c));
            return true;
        }
        return false;
    }
};

// ------------------------------------------------------------------ compiler

struct Compiler {
    std::vector<Inst>& code;
    std::vector<CharClass>& classes;

    static std::size_t size(const Node& n) noexcept {
        switch (n.k) {
            case NK::lit:
            case NK::cls:
            case NK::any:
            case NK::at: return 1;
            case NK::group: return astrala::sat::add(size(n.kids.front()), n.group == kNone ? std::size_t{0} : std::size_t{2});
            case NK::seq: {
                std::size_t s = 0;
                for (const auto& k : n.kids) s = astrala::sat::add(s, size(k));
                return s;
            }
            case NK::alt: {
                std::size_t s = 0;
                for (const auto& k : n.kids) s = astrala::sat::add(s, astrala::sat::add(size(k), std::size_t{2}));
                return s;
            }
            case NK::rep: {
                const std::size_t c = size(n.kids.front());
                const bool nullable = width(n.kids.front()).first == 0;
                const std::size_t body = astrala::sat::add(c, std::size_t{nullable ? 3u : 1u});
                if (n.max == kInf && nullable)
                    return astrala::sat::add(astrala::sat::mul(c, n.min), astrala::sat::mul(astrala::sat::add(body, std::size_t{1}), std::size_t{2}));
                if (n.max == kInf) return astrala::sat::add(astrala::sat::mul(c, n.min), body);
                return astrala::sat::add(astrala::sat::mul(c, n.min), astrala::sat::mul(body, n.max - n.min));
            }
        }
        return 1;
    }

    std::uint32_t pc() const { return static_cast<std::uint32_t>(code.size()); }
    std::uint32_t emit(Op op, std::uint32_t x = 0, std::uint32_t y = 0, std::uint32_t z = 0) {
        code.push_back({op, x, y, z});
        return static_cast<std::uint32_t>(code.size() - 1);
    }

    void lit(const Node& n) {
        const bool cased = n.ascii ? ascii_alpha(n.cp) : uni_cased(n.cp);
        if (!n.icase || !cased) {
            emit(Op::ch, n.cp);
            return;
        }
        CharClass c;
        c.icase = true;
        c.ascii = n.ascii;
        c.ranges.emplace_back(n.cp, n.cp);
        c.finish();
        classes.push_back(std::move(c));
        emit(Op::cls, static_cast<std::uint32_t>(classes.size() - 1));
    }

    void node(const Node& n) {
        switch (n.k) {
            case NK::lit: lit(n); return;
            case NK::cls: emit(Op::cls, n.cls); return;
            case NK::any: emit(n.dotall ? Op::anyall : Op::any); return;
            case NK::at: emit(Op::assert_, static_cast<std::uint32_t>(n.at), n.cls); return;
            case NK::group:
                if (n.group != kNone) emit(Op::save, static_cast<std::uint32_t>(2 * n.group));
                node(n.kids.front());
                if (n.group != kNone) emit(Op::save, static_cast<std::uint32_t>(2 * n.group + 1));
                return;
            case NK::seq:
                for (const auto& k : n.kids) node(k);
                return;
            case NK::alt: {
                std::vector<std::uint32_t> jumps;
                for (std::size_t i = 0; i < n.kids.size(); ++i) {
                    if (i + 1 < n.kids.size()) {
                        const std::uint32_t sp = emit(Op::split);
                        code[sp].x = pc();
                        node(n.kids[i]);
                        jumps.push_back(emit(Op::jmp));
                        code[sp].y = pc();
                    } else {
                        node(n.kids[i]);
                    }
                }
                for (const auto j : jumps) code[j].x = pc();
                return;
            }
            case NK::rep: rep(n); return;
        }
    }

    // An unbounded repeat whose body can match the empty string. Python ends the repeat after an iteration that
    // matched empty (that iteration's captures and its priority count). Consecutive iterations alternate between
    // two copies of the body so that an empty iteration right after a non-empty one is not cut by the per-position
    // deduplication (both would otherwise share program counters at the same position). Cost: nested nullable
    // unbounded repeats double the program per level (bounded by kRegexMaxProgram).
    void loop_nullable(const Node& n, const Node& body, std::uint32_t reg) {
        const std::size_t forced = n.min == 0 ? 0 : n.min - 1;
        for (std::size_t i = 0; i < forced; ++i) node(body);
        const bool optional_first = n.min == 0;
        std::array<std::uint32_t, 2> entry{}, checks{}, splits{};
        for (std::size_t copy = 0; copy < 2; ++copy) {
            if (optional_first || copy == 1) splits[copy] = emit(Op::split);
            entry[copy] = pc();
            emit(Op::repstart, reg);
            node(body);
            checks[copy] = emit(Op::repcheck, reg);
            if (!optional_first && copy == 0) splits[copy] = 0;
        }
        std::uint32_t tail_split = 0;
        if (!optional_first) tail_split = emit(Op::split);   // after copy B: back to copy A
        const std::uint32_t e = pc();
        auto set_split = [&](std::uint32_t sp, std::uint32_t body_pc) {
            code[sp].x = n.lazy ? e : body_pc;
            code[sp].y = n.lazy ? body_pc : e;
        };
        if (optional_first) {
            set_split(splits[0], entry[0]);
            set_split(splits[1], entry[1]);
            code[checks[0]].y = e, code[checks[0]].z = splits[1];
            code[checks[1]].y = e, code[checks[1]].z = splits[0];
        } else {
            set_split(splits[1], entry[1]);
            set_split(tail_split, entry[0]);
            code[checks[0]].y = e, code[checks[0]].z = splits[1];
            code[checks[1]].y = e, code[checks[1]].z = tail_split;
        }
    }

    void rep(const Node& n) {
        const Node& body = n.kids.front();
        const bool nullable = width(body).first == 0;
        const std::uint32_t reg = static_cast<std::uint32_t>(n.reg);
        if (n.max == kInf && nullable) {
            loop_nullable(n, body, reg);
            return;
        }
        if (n.max == kInf) {
            const std::size_t forced = n.min == 0 ? 0 : n.min - 1;
            for (std::size_t i = 0; i < forced; ++i) node(body);
            // L: [split B,E]  B: [repstart] body [repcheck E, L | jmp L]  E:
            std::uint32_t split = 0;
            const std::uint32_t loop = pc();
            if (n.min == 0) split = emit(Op::split);
            const std::uint32_t b = pc();
            if (nullable) emit(Op::repstart, reg);
            node(body);
            if (n.min == 0) {
                if (nullable) emit(Op::repcheck, reg, 0, loop);
                else emit(Op::jmp, loop);
                const std::uint32_t e = pc();
                if (nullable) code[e - 1].y = e;
                code[split].x = n.lazy ? e : b;
                code[split].y = n.lazy ? b : e;
            } else {
                // plus-loop: after the body, prefer another iteration (greedy) or the exit (lazy)
                const std::uint32_t check = nullable ? emit(Op::repcheck, reg, 0, 0) : 0;
                const std::uint32_t sp = emit(Op::split);
                const std::uint32_t e = pc();
                if (nullable) {
                    code[check].y = e;
                    code[check].z = sp;
                }
                code[sp].x = n.lazy ? e : loop;
                code[sp].y = n.lazy ? loop : e;
            }
            return;
        }
        for (std::size_t i = 0; i < n.min; ++i) node(body);
        // optional copies, nested: each one may be skipped (to the end E); an empty iteration also ends the repeat
        std::vector<std::uint32_t> splits, checks;
        for (std::size_t i = n.min; i < n.max; ++i) {
            const std::uint32_t sp = emit(Op::split);
            const std::uint32_t b = pc();
            if (nullable) emit(Op::repstart, reg);
            node(body);
            if (nullable) {
                const std::uint32_t rc = emit(Op::repcheck, reg);
                code[rc].z = pc();
                checks.push_back(rc);
            }
            if (n.lazy) code[sp].y = b;
            else code[sp].x = b;
            splits.push_back(sp);
        }
        const std::uint32_t e = pc();
        for (const auto x : checks) code[x].y = e;
        for (const auto x : splits) {
            if (n.lazy) code[x].x = e;
            else code[x].y = e;
        }
    }
};

// Gives every repeat of a nullable body its own register slot (copies of the same repeat share it: a thread is in
// at most one copy at a time). Returns the next free slot.
std::size_t assign_regs(Node& n, std::size_t next) noexcept {
    for (auto& k : n.kids) next = assign_regs(k, next);
    if (n.k == NK::rep && width(n.kids.front()).first == 0) n.reg = next++;
    return next;
}

// UTF-8 decoding of a subject: invalid bytes become U+DC80..U+DCFF (Python's surrogateescape), one byte each.
struct Decoded {
    char32_t cp;
    std::size_t len;
};
Decoded decode_at(std::string_view s, std::size_t p) noexcept {
    const auto b = static_cast<unsigned char>(s[p]);
    if (b < 0x80) return {b, 1};
    if (const auto cp = text::decode_utf8(s, p)) return {cp->value, cp->length};
    return {static_cast<char32_t>(0xDC00u + b), 1};
}
Decoded decode_before(std::string_view s, std::size_t p) noexcept {
    const auto b = static_cast<unsigned char>(s[p - 1]);
    if (b < 0x80) return {b, 1};
    for (std::size_t back = 2; back <= 4 && back <= p; ++back) {
        const auto lead = static_cast<unsigned char>(s[p - back]);
        if ((lead & 0xC0) == 0x80) continue;
        if (const auto cp = text::decode_utf8(s, p - back); cp && cp->length == back) return {cp->value, back};
        break;
    }
    return {static_cast<char32_t>(0xDC00u + b), 1};
}

// Collects the bytes a match can start with (assertions pass); false if the pattern can match the empty string.
bool first_bytes(const Regex::Program& p, std::array<std::uint64_t, 4>& out) {
    std::vector<std::uint32_t> stack{0};
    std::vector<bool> seen(p.code.size(), false);
    auto set = [&](unsigned b) { out[b >> 6] |= std::uint64_t{1} << (b & 63); };
    while (!stack.empty()) {
        const std::uint32_t pc = stack.back();
        stack.pop_back();
        if (seen[pc]) continue;
        seen[pc] = true;
        const Inst& in = p.code[pc];
        switch (in.op) {
            case Op::jmp: stack.push_back(in.x); break;
            case Op::split: stack.push_back(in.x), stack.push_back(in.y); break;
            case Op::save:
            case Op::repstart:
            case Op::assert_: stack.push_back(pc + 1); break;
            case Op::repcheck: stack.push_back(in.y), stack.push_back(in.z); break;
            case Op::match: return false;
            case Op::ch: {
                std::string e;
                text::append_utf8(e, in.x >= 0xDC80 && in.x <= 0xDCFF ? 0xFFFD : in.x);
                set(static_cast<unsigned char>(e[0]));
                if (in.x >= 0xD800 && in.x <= 0xDFFF)
                    for (unsigned b = 128; b < 256; ++b) set(b);
                break;
            }
            case Op::cls: {
                const CharClass& c = p.classes[in.x];
                out[0] |= c.low[0];
                out[1] |= c.low[1];
                for (unsigned b = 128; b < 256; ++b) set(b);
                break;
            }
            case Op::any:
            case Op::anyall: return false;
        }
    }
    return true;
}

}   // namespace

// ------------------------------------------------------------------ compile

Result<Regex> Regex::compile(std::string_view pattern, const RegexOptions& options) {
    if (pattern.size() > kRegexMaxPatternBytes) return fail("regex_limit", "the pattern is too long", 400);
    auto decoded = text::decode_utf8_all(pattern);
    if (!decoded) return fail("regex_syntax", "the pattern is not valid UTF-8", 400);
    if ((options.flags & kAscii) && (options.flags & kFlagU)) return fail("regex_syntax", "ASCII and UNICODE flags are incompatible", 400);
    if (options.flags & kFlagL) return fail("regex_syntax", "cannot use LOCALE flag with a str pattern", 400);
    Parser ps(std::move(*decoded), std::string(pattern), options);
    unsigned fl = options.flags & (kFlagI | kFlagM | kFlagS | kFlagX | kFlagA);
    ps.flags_ = fl;
    Node root;
    bool ok = ps.advance() && ps.parse_sub(fl, (fl & kFlagX) != 0, 0, root);
    if (ok && !ps.next_.none()) ok = ps.error("unbalanced parenthesis");
    for (const auto& [g, at] : ps.groupref_pos_)
        if (ok && g >= ps.groups_) ok = ps.error_at(std::format("invalid group reference {}", g), at);
    if (!ok) return std::unexpected(ps.err_.value_or(Error{"regex_syntax", "invalid pattern", 400}));
    if (ps.unsupported_) return std::unexpected(*ps.unsupported_);

    auto prog = std::make_shared<Program>();
    prog->pattern = std::string(pattern);
    prog->ngroups = ps.groups_ - 1;
    const std::size_t est = astrala::sat::add(Compiler::size(root), std::size_t{4});
    if (est > kRegexMaxProgram)
        return fail("regex_limit", std::format("the pattern is too large for the linear-time engine ({} instructions after expanding repeats; the limit is {})",
                                               est == kInf ? std::string("too many") : std::to_string(est), kRegexMaxProgram), 400);
    prog->nslots = assign_regs(root, 2 * (prog->ngroups + 1));
    if (astrala::sat::mul(prog->nslots + 1, est) > kRegexMaxVmCells)
        return fail("regex_limit", "the pattern has too many groups and repeats for the linear-time engine", 400);
    prog->classes = std::move(ps.classes_);
    Compiler cc{prog->code, prog->classes};
    cc.emit(Op::save, 0);
    cc.node(root);
    cc.emit(Op::save, 1);
    cc.emit(Op::match);
    // anchored: the first item of a single alternative is \A (or ^ without MULTILINE)
    if (root.kids.size() == 1 && !root.kids.front().kids.empty()) {
        const Node& f = root.kids.front().kids.front();
        prog->anchored = f.k == NK::at && f.at == At::bos;
    }
    prog->first_filter = first_bytes(*prog, prog->first);
    prog->names = std::make_shared<const std::vector<std::pair<std::string, std::size_t>>>(std::move(ps.names_));
    return Regex(std::move(prog));
}

std::size_t Regex::groups() const noexcept { return prog_->ngroups; }
const std::string& Regex::pattern() const noexcept { return prog_->pattern; }
std::size_t Regex::program_size() const noexcept { return prog_->code.size(); }
std::optional<std::size_t> Regex::group_index(std::string_view name) const noexcept {
    for (const auto& [n, i] : *prog_->names)
        if (n == name) return i;
    return std::nullopt;
}

// ------------------------------------------------------------------ Match

bool Match::matched(std::size_t i) const noexcept { return i < spans_.size() && spans_[i].first != npos && spans_[i].second != npos; }
std::optional<std::string_view> Match::group(std::size_t i) const noexcept {
    if (!matched(i)) return std::nullopt;
    return subject_.substr(spans_[i].first, spans_[i].second - spans_[i].first);
}
std::optional<std::size_t> Match::group_index(std::string_view name) const noexcept {
    if (!names_) return std::nullopt;
    for (const auto& [n, i] : *names_)
        if (n == name) return i;
    return std::nullopt;
}
std::optional<std::string_view> Match::group(std::string_view name) const noexcept {
    const auto i = group_index(name);
    return i ? group(*i) : std::nullopt;
}
std::size_t Match::start(std::size_t i) const noexcept { return matched(i) ? spans_[i].first : npos; }
std::size_t Match::end(std::size_t i) const noexcept { return matched(i) ? spans_[i].second : npos; }

// ------------------------------------------------------------------ Pike VM

namespace {

// A thread list: each program counter at most once (sparse set), with the capture slots of the threads that wait
// on a consuming instruction, in priority order.
struct ThreadList {
    std::vector<std::uint32_t> dense;
    std::vector<std::uint32_t> sparse;
    std::vector<std::size_t> slots;
    std::size_t n = 0, nslots = 0;
    void init(std::size_t ninst, std::size_t ns) {
        dense.assign(ninst, 0);
        sparse.assign(ninst, 0);
        slots.assign(ninst * ns, kNone);
        nslots = ns;
        n = 0;
    }
    bool contains(std::uint32_t pc) const noexcept { return sparse[pc] < n && dense[sparse[pc]] == pc; }
    std::size_t insert(std::uint32_t pc) noexcept {
        sparse[pc] = static_cast<std::uint32_t>(n);
        dense[n] = pc;
        return n++;
    }
    std::span<std::size_t> at(std::size_t i) noexcept { return std::span<std::size_t>(slots).subspan(i * nslots, nslots); }
};

struct Frame {
    std::uint32_t pc;
    bool restore;
    std::size_t slot, value;
};

struct Ctx {
    std::size_t p, end;
    char32_t prev, next;   // kNoChar when absent
    bool has_prev, has_next;
};

bool assertion(At kind, const Ctx& c, const std::vector<CharClass>& classes, std::uint32_t cls) noexcept {
    switch (kind) {
        case At::bos: return c.p == 0;
        case At::bol_m: return c.p == 0 || c.prev == '\n';
        case At::eos: return c.p == c.end;
        case At::eol: return c.p == c.end || (c.next == '\n' && c.p + 1 == c.end);
        case At::eol_m: return c.p == c.end || c.next == '\n';
        case At::wordb:
        case At::nwordb:
        case At::wordb_a:
        case At::nwordb_a: {
            if (c.end == 0) return kind == At::nwordb || kind == At::nwordb_a;   // Python 3.14: \B matches "", \b does not
            const bool a = kind == At::wordb_a || kind == At::nwordb_a;
            const bool w1 = c.has_prev && (a ? ascii_word(c.prev) : uni_word(c.prev));
            const bool w2 = c.has_next && (a ? ascii_word(c.next) : uni_word(c.next));
            return (kind == At::wordb || kind == At::wordb_a) ? w1 != w2 : w1 == w2;
        }
        case At::la_pos: return c.has_next && classes[cls].test(c.next);
        case At::la_neg: return !(c.has_next && classes[cls].test(c.next));
        case At::lb_pos: return c.has_prev && classes[cls].test(c.prev);
        case At::lb_neg: return !(c.has_prev && classes[cls].test(c.prev));
    }
    return false;
}

}   // namespace

struct Regex::Workspace {
    ThreadList cur, nxt;   // nxt: pending threads (after a consuming step), closure computed at the next position
    std::vector<Frame> stack;
    std::vector<std::size_t> scratch, best, fresh;
    explicit Workspace(const Program& P) {
        cur.init(P.code.size(), P.nslots);
        nxt.init(P.code.size(), P.nslots);
        stack.reserve(P.code.size() * 2);
        scratch.assign(P.nslots, kNone);
        fresh.assign(P.nslots, kNone);
    }
};

Result<std::optional<Match>> Regex::run(std::string_view text_in, std::size_t pos, std::size_t endpos, Anchor anchor,
                                        bool must_advance, std::uint64_t& budget, Workspace& ws) const {
    const Program& P = *prog_;
    const std::size_t end = std::min(endpos, text_in.size());
    if (pos > end) return std::optional<Match>{};
    const std::string_view text = text_in.substr(0, end);
    ThreadList& cur = ws.cur;
    ThreadList& nxt = ws.nxt;
    cur.n = nxt.n = 0;
    std::vector<Frame>& stack = ws.stack;
    std::vector<std::size_t>& scratch = ws.scratch;
    std::vector<std::size_t>& best = ws.best;
    const std::vector<std::size_t>& fresh = ws.fresh;
    bool matched = false;
    const bool unlimited = budget == 0;
    auto spend = [&](std::uint64_t n) {
        if (unlimited) return true;
        if (budget <= n) {
            budget = 1;
            return false;
        }
        budget -= n;
        return true;
    };
    auto limit_error = [] { return fail("limit", "the regular expression ran out of its step budget", 503); };

    Ctx ctx{pos, end, kNoChar, kNoChar, false, false};
    if (pos > 0) {
        const auto d = decode_before(text_in, pos);
        ctx.prev = d.cp;
        ctx.has_prev = true;
    }
    std::size_t p = pos;

    auto closure = [&](std::uint32_t pc0, std::span<const std::size_t> init) -> bool {
        std::ranges::copy(init, scratch.begin());
        stack.clear();
        stack.push_back({pc0, false, 0, 0});
        std::uint64_t steps = 0;
        while (!stack.empty()) {
            const Frame f = stack.back();
            stack.pop_back();
            if (f.restore) {
                scratch[f.slot] = f.value;
                continue;
            }
            if (cur.contains(f.pc)) continue;
            const std::size_t idx = cur.insert(f.pc);
            ++steps;
            const Inst& in = P.code[f.pc];
            switch (in.op) {
                case Op::jmp: stack.push_back({in.x, false, 0, 0}); break;
                case Op::split:
                    stack.push_back({in.y, false, 0, 0});
                    stack.push_back({in.x, false, 0, 0});
                    break;
                case Op::save:
                case Op::repstart:
                    stack.push_back({0, true, in.x, scratch[in.x]});
                    scratch[in.x] = p;
                    stack.push_back({f.pc + 1, false, 0, 0});
                    break;
                case Op::repcheck: stack.push_back({scratch[in.x] == p ? in.y : in.z, false, 0, 0}); break;
                case Op::assert_:
                    if (assertion(static_cast<At>(in.x), ctx, P.classes, in.y)) stack.push_back({f.pc + 1, false, 0, 0});
                    break;
                default: std::ranges::copy(scratch, cur.at(idx).begin()); break;
            }
        }
        return spend(steps);
    };

    for (;;) {
        ctx.p = p;
        ctx.has_next = p < end;
        Decoded d{kNoChar, 0};
        if (ctx.has_next) d = decode_at(text, p);
        ctx.next = d.cp;
        cur.n = 0;
        for (std::size_t i = 0; i < nxt.n; ++i)
            if (!closure(nxt.dense[i], nxt.at(i))) return limit_error();
        const bool may_start = !matched && (anchor == Anchor::search ? (!P.anchored || p == 0 || p == pos) : p == pos);
        if (may_start) {
            if (nxt.n == 0 && anchor == Anchor::search && P.first_filter && p > pos && ctx.has_next) {
                // nothing alive: skip characters that cannot start a match
                const auto b = static_cast<unsigned char>(text[p]);
                if (((P.first[b >> 6] >> (b & 63)) & 1u) == 0) {
                    nxt.n = 0;
                    if (!spend(1)) return limit_error();
                    ctx.prev = d.cp;
                    ctx.has_prev = true;
                    p += d.len;
                    continue;
                }
            }
            if (!closure(0, fresh)) return limit_error();
        }
        nxt.n = 0;
        if (cur.n == 0) {
            if (matched || !ctx.has_next || (anchor != Anchor::search) || (P.anchored && p > 0)) break;
        }
        std::uint64_t steps = 0;
        for (std::size_t i = 0; i < cur.n; ++i) {
            const Inst& in = P.code[cur.dense[i]];
            bool ok = false;
            switch (in.op) {
                case Op::match: {
                    if (anchor == Anchor::full && p != end) break;
                    if (must_advance && p == pos) break;
                    const auto s = cur.at(i);
                    best.assign(s.begin(), s.end());
                    matched = true;
                    i = cur.n;   // lower-priority threads are cut
                    continue;
                }
                case Op::ch: ok = ctx.has_next && d.cp == in.x; break;
                case Op::cls: ok = ctx.has_next && P.classes[in.x].test(d.cp); break;
                case Op::any: ok = ctx.has_next && d.cp != '\n'; break;
                case Op::anyall: ok = ctx.has_next; break;
                default: continue;
            }
            ++steps;
            if (ok && !nxt.contains(cur.dense[i] + 1)) {
                const std::size_t k = nxt.insert(cur.dense[i] + 1);
                std::ranges::copy(cur.at(i), nxt.at(k).begin());
            }
        }
        if (!spend(steps)) return limit_error();
        if (!ctx.has_next) break;
        ctx.prev = d.cp;
        ctx.has_prev = true;
        p += d.len;
        if (nxt.n == 0 && (matched || anchor != Anchor::search)) break;
    }
    if (!matched) return std::optional<Match>{};
    Match m;
    m.subject_ = text_in;
    m.names_ = P.names;
    m.spans_.resize(P.ngroups + 1);
    for (std::size_t g = 0; g <= P.ngroups; ++g) {
        const std::size_t a = best[2 * g], b = best[2 * g + 1];
        m.spans_[g] = (a == kNone || b == kNone) ? std::pair{Match::npos, Match::npos} : std::pair{a, b};
    }
    return std::optional<Match>{std::move(m)};
}

Result<std::optional<Match>> Regex::search(std::string_view text, std::size_t pos, std::size_t endpos, const MatchLimits& limits) const {
    std::uint64_t budget = limits.step_budget;
    Workspace ws(*prog_);
    return run(text, pos, endpos, Anchor::search, false, budget, ws);
}
Result<std::optional<Match>> Regex::match(std::string_view text, std::size_t pos, std::size_t endpos, const MatchLimits& limits) const {
    std::uint64_t budget = limits.step_budget;
    Workspace ws(*prog_);
    return run(text, pos, endpos, Anchor::match, false, budget, ws);
}
Result<std::optional<Match>> Regex::fullmatch(std::string_view text, std::size_t pos, std::size_t endpos, const MatchLimits& limits) const {
    std::uint64_t budget = limits.step_budget;
    Workspace ws(*prog_);
    return run(text, pos, endpos, Anchor::full, false, budget, ws);
}
Result<bool> Regex::contains(std::string_view text, const MatchLimits& limits) const {
    auto r = search(text, 0, Match::npos, limits);
    if (!r) return std::unexpected(r.error());
    return r->has_value();
}

Status Regex::for_each(std::string_view text, const std::function<bool(const Match&)>& fn, const MatchLimits& limits) const {
    std::uint64_t budget = limits.step_budget;
    Workspace ws(*prog_);
    std::size_t pos = 0;
    bool must_advance = false;
    while (pos <= text.size()) {
        auto r = run(text, pos, Match::npos, Anchor::search, must_advance, budget, ws);
        if (!r) return std::unexpected(r.error());
        if (!r->has_value()) break;
        const Match& m = **r;
        if (!fn(m)) break;
        must_advance = m.end() == m.start();
        pos = m.end();
    }
    return {};
}

Result<std::vector<Match>> Regex::find_all(std::string_view text, std::size_t max_matches, const MatchLimits& limits) const {
    std::vector<Match> out;
    bool over = false;
    auto st = for_each(text, [&](const Match& m) {
        if (out.size() >= max_matches) {
            over = true;
            return false;
        }
        out.push_back(m);
        return true;
    }, limits);
    if (!st) return std::unexpected(st.error());
    if (over) return fail("limit", std::format("more than {} matches", max_matches), 413);
    return out;
}

// ------------------------------------------------------------------ sub / split

namespace {

// A parsed replacement template: literal text and group references (re._parser.parse_template).
struct TemplatePart {
    std::string literal;
    std::size_t group = kNone;
};

Result<std::vector<TemplatePart>> parse_template(std::string_view repl, const Regex& rx) {
    auto decoded = text::decode_utf8_all(repl);
    if (!decoded) return fail("regex_syntax", "the replacement is not valid UTF-8", 400);
    const std::u32string& s = *decoded;
    std::vector<TemplatePart> out;
    std::string lit;
    auto err = [&](std::string msg, std::size_t pos) -> Result<std::vector<TemplatePart>> {
        std::string m = std::format("{} at position {}", msg, pos);
        if (s.find(U'\n') != std::u32string::npos) {
            const std::size_t line = static_cast<std::size_t>(std::count(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(std::min(pos, s.size())), U'\n')) + 1;
            const std::size_t nl = pos == 0 ? std::u32string::npos : s.rfind(U'\n', pos - 1);
            m += std::format(" (line {}, column {})", line, nl == std::u32string::npos ? pos + 1 : pos - nl);
        }
        return fail("regex_syntax", std::move(m), 400);
    };
    auto flush = [&] {
        if (!lit.empty()) out.push_back({std::move(lit), kNone});
        lit.clear();
    };
    auto add_group = [&](std::size_t g) {
        flush();
        out.push_back({"", g});
    };
    std::size_t i = 0;
    const std::size_t n = s.size();
    while (i < n) {
        const char32_t c0 = s[i];
        if (c0 != '\\') {
            text::append_utf8(lit, c0);
            ++i;
            continue;
        }
        if (i + 1 >= n) return err("bad escape (end of pattern)", n - 1);
        const char32_t c = s[i + 1];
        const std::size_t tok = i;
        i += 2;
        if (c == 'g') {
            if (i >= n || s[i] != '<') return err("missing <", i);
            ++i;
            std::u32string name;
            for (;;) {
                if (i >= n) {
                    if (name.empty()) return err("missing group name", i);
                    return err("missing >, unterminated name", i - name.size());
                }
                char32_t ch = s[i];
                if (ch == '\\' && i + 1 < n) {
                    name.push_back(ch);
                    name.push_back(s[i + 1]);
                    i += 2;
                    continue;
                }
                if (ch == '\\') return err("bad escape (end of pattern)", n - 1);
                ++i;
                if (ch == '>') {
                    if (name.empty()) return err("missing group name", i - 1);
                    break;
                }
                name.push_back(ch);
            }
            std::string nm;
            for (const char32_t x : name) text::append_utf8(nm, x);
            const bool decimal = std::ranges::all_of(name, [](char32_t x) { return x >= '0' && x <= '9'; });
            std::size_t g = 0;
            if (!decimal) {
                if (!Parser::is_identifier(name)) return err(std::format("bad character in group name '{}'", nm), i - name.size() - 1);
                const auto gi = rx.group_index(nm);
                if (!gi) return fail("regex_syntax", std::format("unknown group name '{}'", nm), 400);
                g = *gi;
            } else {
                for (const char32_t x : name) g = astrala::sat::add(astrala::sat::mul(g, std::size_t{10}), static_cast<std::size_t>(x - '0'));
                if (g >= kPyMaxGroups) return err(std::format("invalid group reference {}", g), i - name.size() - 1);
            }
            if (g > rx.groups()) return err(std::format("invalid group reference {}", g), i - name.size() - 1);
            add_group(g);
        } else if (c == '0') {
            std::uint32_t v = 0;
            for (int k = 0; k < 2 && i < n && is_oct(s[i]); ++k, ++i) v = v * 8 + (s[i] - '0');
            text::append_utf8(lit, v & 0xFF);
        } else if (is_digit_ascii(c)) {
            std::u32string t{c};
            bool octal = false;
            if (i < n && is_digit_ascii(s[i])) {
                t.push_back(s[i++]);
                if (is_oct(c) && is_oct(t[1]) && i < n && is_oct(s[i])) {
                    t.push_back(s[i++]);
                    octal = true;
                    const std::uint32_t v = (t[0] - '0') * 64 + (t[1] - '0') * 8 + (t[2] - '0');
                    if (v > 0377) {
                        std::string e = "\\";
                        for (const char32_t x : t) text::append_utf8(e, x);
                        return err(std::format("octal escape value {} outside of range 0-0o377", e), tok);
                    }
                    text::append_utf8(lit, v);
                }
            }
            if (!octal) {
                std::size_t g = 0;
                for (const char32_t x : t) g = g * 10 + (x - '0');
                if (g > rx.groups()) return err(std::format("invalid group reference {}", g), tok + 1);
                add_group(g);
            }
        } else {
            const char32_t v = Parser::simple_escape(c);
            if (v != kNoChar) {
                text::append_utf8(lit, v);
            } else {
                if (c < 128 && ascii_alpha(c)) {
                    std::string e = "\\";
                    text::append_utf8(e, c);
                    return err(std::format("bad escape {}", e), tok);
                }
                lit.push_back('\\');
                text::append_utf8(lit, c);
            }
        }
    }
    flush();
    return out;
}

}   // namespace

Result<std::string> Regex::sub(const std::function<std::string(const Match&)>& repl, std::string_view text, std::size_t count,
                               const MatchLimits& limits) const {
    std::string out;
    std::size_t last = 0, n = 0;
    bool too_big = false;
    auto st = for_each(text, [&](const Match& m) {
        out.append(text.substr(last, m.start() - last));
        out += repl(m);
        last = m.end();
        if (out.size() > kRegexMaxOutputBytes) {
            too_big = true;
            return false;
        }
        return count == 0 || ++n < count;
    }, limits);
    if (!st) return std::unexpected(st.error());
    if (too_big) return fail("limit", "the result of the substitution is too large", 413);
    out.append(text.substr(last));
    return out;
}

Result<std::string> Regex::sub(std::string_view repl, std::string_view text, std::size_t count, const MatchLimits& limits) const {
    auto parts = parse_template(repl, *this);
    if (!parts) return std::unexpected(parts.error());
    return sub([&](const Match& m) {
        std::string r;
        for (const auto& part : *parts) {
            if (part.group == kNone) r += part.literal;
            else if (const auto g = m.group(part.group)) r += *g;
        }
        return r;
    }, text, count, limits);
}

Result<std::vector<std::optional<std::string>>> Regex::split(std::string_view text, std::size_t maxsplit, const MatchLimits& limits) const {
    std::vector<std::optional<std::string>> out;
    std::size_t last = 0, n = 0;
    auto st = for_each(text, [&](const Match& m) {
        out.emplace_back(std::string(text.substr(last, m.start() - last)));
        for (std::size_t g = 1; g <= m.groups(); ++g) {
            const auto v = m.group(g);
            out.push_back(v ? std::optional<std::string>(std::string(*v)) : std::nullopt);
        }
        last = m.end();
        return maxsplit == 0 || ++n < maxsplit;
    }, limits);
    if (!st) return std::unexpected(st.error());
    out.emplace_back(std::string(text.substr(last)));
    return out;
}

// ------------------------------------------------------------------ helpers

std::string regex_escape(std::string_view text) {
    static constexpr std::string_view special = "()[]{}?*+-|^$\\.&~# \t\n\r\v\f";
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        if (special.find(c) != std::string_view::npos) out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

std::size_t char_offset(std::string_view text, std::size_t byte_offset) noexcept {
    const std::size_t end = std::min(byte_offset, text.size());
    std::size_t n = 0;
    for (std::size_t p = 0; p < end;) {
        p += decode_at(text, p).len;
        ++n;
    }
    return n;
}

// Port of astrala/studio.py regex_problem (same order of checks, same texts).
std::optional<std::string> regex_problem(std::string_view pattern) {
    if (text::utf8_length(pattern) > 300) return std::string("The pattern is too long.");
    auto compiled = Regex::compile(pattern);
    if (!compiled && compiled.error().code == "regex_syntax") return std::format("Not a valid pattern: {}", compiled.error().message);
    struct Checks {
        Result<Regex> escaped = Regex::compile(R"(\\.)");
        Result<Regex> classes = Regex::compile(R"(\[(?:[^\]]|\\.)*\])");
        Result<Regex> repeated_group = Regex::compile(R"(\)\s*(?:[*+]|\{\d*,?\d*\}))");
        Result<Regex> repeats = Regex::compile(R"([*+]|\{\d*,\d*\})");
        Result<Regex> refs = Regex::compile(R"(\\\d|\(\?P?[=<!]|\(\?\()");
    };
    static const Checks checks;
    if (!checks.escaped || !checks.classes || !checks.repeated_group || !checks.repeats || !checks.refs)
        return std::string("The pattern could not be checked.");
    auto bare = checks.escaped->sub("x", pattern);
    if (bare) bare = checks.classes->sub("x", *bare);
    if (!bare) return std::string("The pattern could not be checked.");
    auto group_rep = checks.repeated_group->contains(*bare);
    if (!group_rep) return std::string("The pattern could not be checked.");
    if (*group_rep) return std::string("A repeated group ((\xE2\x80\xA6)+, (\xE2\x80\xA6)*, (\xE2\x80\xA6){n}) is not allowed in a topic pattern.");
    std::size_t reps = 0;
    auto st = checks.repeats->for_each(*bare, [&](const Match&) { return ++reps <= 3; });
    if (!st) return std::string("The pattern could not be checked.");
    if (reps > 3) return std::string("Too many repeats in one pattern.");
    auto refs = checks.refs->contains(pattern);
    if (!refs) return std::string("The pattern could not be checked.");
    if (*refs) return std::string("Back-references and look-around are not allowed in a topic pattern.");
    if (!compiled) return std::format("This pattern uses a feature that is not supported: {}", compiled.error().message);
    return std::nullopt;
}

}   // namespace astrala::textlib
