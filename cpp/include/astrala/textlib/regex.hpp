// Linear-time regular expressions with Python `re` syntax and semantics (the subset that can run in O(n·m)).
//
// The engine is a Pike VM (Thompson NFA simulation with capture registers): matching time is O(text × program)
// for every pattern, memory is O(program × capture slots), there is no backtracking. Results (match positions,
// groups, finditer/sub/split, empty-match rules) are those of Python's `re` for str patterns. Positions are BYTE
// offsets into the UTF-8 subject; char_offset() converts one to Python's code-point index.
//
// Supported: literals and escapes (\a \f \n \r \t \v \0 \ooo \xhh \uhhhh \Uhhhhhhhh, escaped punctuation),
// . \d \D \w \W \s \S (Unicode as Python's str patterns; ASCII with the a flag), classes [..] [^..] with ranges and
// class escapes, anchors ^ $ \A \Z \b \B, groups ( ) (?: ) (?P<name> ) (?#comment), alternation |, repeats
// * + ? {m} {m,} {,n} {m,n} greedy and lazy (?), inline flags (?aimsux) at the start and scoped (?imsx-imsx: ),
// options IGNORECASE MULTILINE DOTALL VERBOSE ASCII.
// Refused with an error (code "regex_unsupported"): back-references (\1, (?P=name)), look-ahead and look-behind
// ((?=..) (?!..) (?<=..) (?<!..); single-character look-around is available with allow_char_lookaround),
// conditionals (?(1)..), atomic groups (?>..), possessive repeats (*+ ++ ?+ {m,n}+), \N{name}.
// Syntax errors carry Python's message text (code "regex_syntax"), e.g. "missing ), unterminated subpattern at
// position 0". Patterns whose repeat counts expand past kRegexMaxProgram instructions are refused ("regex_limit").
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::textlib {

// ---- limits
inline constexpr std::size_t kRegexMaxPatternBytes = 64 * 1024;        // longer patterns are refused
inline constexpr std::size_t kRegexMaxProgram = 100'000;                // compiled instructions (repeats expanded)
inline constexpr std::size_t kRegexMaxGroups = 500;                     // capturing groups
inline constexpr std::size_t kRegexMaxNesting = 250;                    // nested groups / repeats
inline constexpr std::size_t kRegexMaxVmCells = std::size_t{1} << 21;   // program × slots per thread list (16 MiB)
inline constexpr std::uint64_t kRegexDefaultStepBudget = 2'000'000'000; // VM steps per call (0 = unlimited)
inline constexpr std::size_t kRegexMaxOutputBytes = 256 * 1024 * 1024;  // sub() result

// Python's re flag values (re.IGNORECASE == 2 etc.), combinable with |.
enum RegexFlag : unsigned {
    kIgnoreCase = 2,
    kMultiline = 8,
    kDotAll = 16,
    kVerbose = 64,
    kAscii = 256,
};

struct RegexOptions {
    unsigned flags = 0;                       // RegexFlag bits
    bool allow_char_lookaround = false;       // accept (?=X) (?!X) (?<=X) (?<!X) where X is ONE character or class
};

struct MatchLimits {
    std::uint64_t step_budget = kRegexDefaultStepBudget;   // exceeded -> Error{"limit"}; plays the role of a deadline
};

class Regex;

// One match: the spans of group 0..groups(). Holds a view of the subject: the subject must outlive the Match.
class Match {
public:
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);
    // Number of capturing groups (Python m.re.groups); group indices go 0..groups().
    [[nodiscard]] std::size_t groups() const noexcept { return spans_.size() - 1; }
    // True if group i took part in the match (i <= groups()).
    [[nodiscard]] bool matched(std::size_t i = 0) const noexcept;
    // The text of group i; nullopt if it did not take part or i is out of range.
    [[nodiscard]] std::optional<std::string_view> group(std::size_t i = 0) const noexcept;
    // The text of a named group; nullopt if unknown or unmatched.
    [[nodiscard]] std::optional<std::string_view> group(std::string_view name) const noexcept;
    // Byte offsets of group i; npos if it did not take part.
    [[nodiscard]] std::size_t start(std::size_t i = 0) const noexcept;
    [[nodiscard]] std::size_t end(std::size_t i = 0) const noexcept;
    // Index of a named group, nullopt if the pattern has no such name.
    [[nodiscard]] std::optional<std::size_t> group_index(std::string_view name) const noexcept;
    // The subject the match was made on.
    [[nodiscard]] std::string_view subject() const noexcept { return subject_; }

private:
    friend class Regex;
    std::string_view subject_;
    std::vector<std::pair<std::size_t, std::size_t>> spans_;
    std::shared_ptr<const std::vector<std::pair<std::string, std::size_t>>> names_;
};

// A compiled pattern. Immutable: copies share the program, and concurrent calls on one Regex are safe.
class Regex {
public:
    // Compiles a pattern. Errors: "regex_syntax" (Python would refuse it too; Python's message),
    // "regex_unsupported" (valid Python, cannot run in linear time here), "regex_limit" (too large).
    [[nodiscard]] static Result<Regex> compile(std::string_view pattern, const RegexOptions& options = {});

    // Python pattern.search(text, pos, endpos): the leftmost match (leftmost-first among alternatives).
    [[nodiscard]] Result<std::optional<Match>> search(std::string_view text, std::size_t pos = 0,
                                                      std::size_t endpos = Match::npos,
                                                      const MatchLimits& limits = {}) const;
    // Python pattern.match: a match starting exactly at pos.
    [[nodiscard]] Result<std::optional<Match>> match(std::string_view text, std::size_t pos = 0,
                                                     std::size_t endpos = Match::npos,
                                                     const MatchLimits& limits = {}) const;
    // Python pattern.fullmatch: a match covering [pos, endpos) exactly.
    [[nodiscard]] Result<std::optional<Match>> fullmatch(std::string_view text, std::size_t pos = 0,
                                                         std::size_t endpos = Match::npos,
                                                         const MatchLimits& limits = {}) const;
    // bool(pattern.search(text)).
    [[nodiscard]] Result<bool> contains(std::string_view text, const MatchLimits& limits = {}) const;

    // Python pattern.finditer: calls fn for every match in order (empty matches as Python 3.7+); fn returns false
    // to stop. The step budget covers the whole scan.
    [[nodiscard]] Status for_each(std::string_view text, const std::function<bool(const Match&)>& fn,
                                  const MatchLimits& limits = {}) const;
    // All matches (pattern.finditer as a list); refuses with "limit" past max_matches matches.
    [[nodiscard]] Result<std::vector<Match>> find_all(std::string_view text, std::size_t max_matches = 1'000'000,
                                                      const MatchLimits& limits = {}) const;
    // Python pattern.sub(repl, text, count) with a template: \1..\99, \g<n>, \g<name>, \n \t ... escapes.
    // Template errors carry Python's message ("invalid group reference 3 at position 1").
    [[nodiscard]] Result<std::string> sub(std::string_view repl, std::string_view text, std::size_t count = 0,
                                          const MatchLimits& limits = {}) const;
    // pattern.sub with a function.
    [[nodiscard]] Result<std::string> sub(const std::function<std::string(const Match&)>& repl, std::string_view text,
                                          std::size_t count = 0, const MatchLimits& limits = {}) const;
    // Python pattern.split(text, maxsplit): pieces and groups; nullopt for a group that did not take part.
    [[nodiscard]] Result<std::vector<std::optional<std::string>>> split(std::string_view text, std::size_t maxsplit = 0,
                                                                        const MatchLimits& limits = {}) const;

    // Number of capturing groups (Python pattern.groups).
    [[nodiscard]] std::size_t groups() const noexcept;
    // Index of a named group (pattern.groupindex).
    [[nodiscard]] std::optional<std::size_t> group_index(std::string_view name) const noexcept;
    // The source pattern.
    [[nodiscard]] const std::string& pattern() const noexcept;
    // Number of VM instructions (for tests and limits).
    [[nodiscard]] std::size_t program_size() const noexcept;

    struct Program;   // implementation detail (regex.cpp)

private:
    explicit Regex(std::shared_ptr<const Program> p) noexcept : prog_(std::move(p)) {}
    enum class Anchor { search, match, full };
    struct Workspace;   // thread lists of one call (regex.cpp)
    [[nodiscard]] Result<std::optional<Match>> run(std::string_view text, std::size_t pos, std::size_t endpos,
                                                   Anchor anchor, bool must_advance, std::uint64_t& budget,
                                                   Workspace& ws) const;
    std::shared_ptr<const Program> prog_;
};

// Python re.escape(text).
[[nodiscard]] std::string regex_escape(std::string_view text);

// Python's code-point index of a byte offset of a UTF-8 text (each invalid byte counts as one).
[[nodiscard]] std::size_t char_offset(std::string_view text, std::size_t byte_offset) noexcept;

// Port of astrala/studio.py regex_problem(): why a user's topic/guardrail pattern is refused, or nullopt.
// Same checks and texts; additionally refuses (with "This pattern uses a feature that is not supported: <why>")
// a pattern Python would accept but this engine cannot run (atomic groups, possessive repeats, \N{..}).
[[nodiscard]] std::optional<std::string> regex_problem(std::string_view pattern);

}   // namespace astrala::textlib
