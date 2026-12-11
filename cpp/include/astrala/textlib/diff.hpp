// difflib.SequenceMatcher and difflib.unified_diff on lines, identical in output to Python's difflib.
// Cost is that of difflib: O(len(a) * len(b)) in the worst case; callers cap the input (devtools.py REVIEW_MAX_LINES).
#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace astrala::textlib {

enum class DiffTag { equal, replace, delete_, insert };

// One get_opcodes() entry: a[i1:i2] relates to b[j1:j2] by `tag`.
struct Opcode {
    DiffTag tag = DiffTag::equal;
    std::size_t i1 = 0, i2 = 0, j1 = 0, j2 = 0;
    friend bool operator==(const Opcode&, const Opcode&) = default;
};

// "equal" / "replace" / "delete" / "insert" (difflib's tag strings).
[[nodiscard]] std::string_view diff_tag_name(DiffTag tag) noexcept;

// difflib.SequenceMatcher(None, a, b, autojunk) over sequences of lines. The views must outlive the matcher.
class SequenceMatcher {
public:
    SequenceMatcher(std::span<const std::string_view> a, std::span<const std::string_view> b, bool autojunk = true);
    // get_matching_blocks(): (i, j, n) triples, ending with (len(a), len(b), 0).
    [[nodiscard]] std::vector<std::array<std::size_t, 3>> matching_blocks() const;
    // get_opcodes().
    [[nodiscard]] std::vector<Opcode> opcodes() const;
    // get_grouped_opcodes(n).
    [[nodiscard]] std::vector<std::vector<Opcode>> grouped_opcodes(std::size_t n = 3) const;
    // find_longest_match(alo, ahi, blo, bhi) as (i, j, size).
    [[nodiscard]] std::array<std::size_t, 3> find_longest_match(std::size_t alo, std::size_t ahi, std::size_t blo, std::size_t bhi) const;

private:
    std::span<const std::string_view> a_, b_;
    std::unordered_map<std::string_view, std::vector<std::size_t>> b2j_;
};

// difflib.unified_diff(a, b, fromfile, tofile, fromfiledate, tofiledate, n, lineterm) as a list of lines.
[[nodiscard]] std::vector<std::string> unified_diff(std::span<const std::string_view> a, std::span<const std::string_view> b,
                                                    std::string_view fromfile = "", std::string_view tofile = "",
                                                    std::string_view fromfiledate = "", std::string_view tofiledate = "",
                                                    std::size_t n = 3, std::string_view lineterm = "\n");

// Python's splitlines: `bytes_mode` splits on \n, \r\n and \r (bytes.splitlines); otherwise also on \v \f \x1c \x1d
// \x1e U+0085 U+2028 U+2029 (str.splitlines). Views into `text`.
[[nodiscard]] std::vector<std::string_view> split_lines(std::string_view text, bool keepends = false, bool bytes_mode = false);

}   // namespace astrala::textlib
