// Matches: Python 3.14 difflib (SequenceMatcher with isjunk=None: popular-element heuristic for autojunk,
// find_longest_match, get_matching_blocks, get_opcodes, get_grouped_opcodes; unified_diff and its range format),
// str.splitlines / bytes.splitlines. Used by astrala/tools.py make_diff and astrala/devtools.py hunks.
#include "astrala/textlib/diff.hpp"

#include <algorithm>
#include <format>
#include <tuple>

namespace astrala::textlib {

std::string_view diff_tag_name(DiffTag tag) noexcept {
    switch (tag) {
        case DiffTag::equal: return "equal";
        case DiffTag::replace: return "replace";
        case DiffTag::delete_: return "delete";
        case DiffTag::insert: return "insert";
    }
    return "equal";
}

SequenceMatcher::SequenceMatcher(std::span<const std::string_view> a, std::span<const std::string_view> b, bool autojunk)
    : a_(a), b_(b) {
    for (std::size_t j = 0; j < b.size(); ++j) b2j_[b[j]].push_back(j);
    // isjunk is None: no junk. Popular elements (more than 1% of a long b) are dropped from b2j.
    if (autojunk && b.size() >= 200) {
        const std::size_t ntest = b.size() / 100 + 1;
        std::erase_if(b2j_, [&](const auto& kv) { return kv.second.size() > ntest; });
    }
}

std::array<std::size_t, 3> SequenceMatcher::find_longest_match(std::size_t alo, std::size_t ahi, std::size_t blo, std::size_t bhi) const {
    std::size_t besti = alo, bestj = blo, bestsize = 0;
    // j2len[j] = length of the longest match ending with a[i-1] and b[j]; two maps with touched lists
    std::unordered_map<std::size_t, std::size_t> j2len, newj2len;
    for (std::size_t i = alo; i < ahi; ++i) {
        newj2len.clear();
        const auto it = b2j_.find(a_[i]);
        if (it != b2j_.end()) {
            for (const std::size_t j : it->second) {
                if (j < blo) continue;
                if (j >= bhi) break;
                std::size_t prev = 0;
                if (j > 0)
                    if (const auto p = j2len.find(j - 1); p != j2len.end()) prev = p->second;
                const std::size_t k = prev + 1;
                newj2len[j] = k;
                if (k > bestsize) {
                    besti = i + 1 - k;
                    bestj = j + 1 - k;
                    bestsize = k;
                }
            }
        }
        std::swap(j2len, newj2len);
    }
    // no junk (isjunk is None), so only the non-junk extensions apply: popular elements may extend a match
    while (besti > alo && bestj > blo && a_[besti - 1] == b_[bestj - 1]) --besti, --bestj, ++bestsize;
    while (besti + bestsize < ahi && bestj + bestsize < bhi && a_[besti + bestsize] == b_[bestj + bestsize]) ++bestsize;
    return {besti, bestj, bestsize};
}

std::vector<std::array<std::size_t, 3>> SequenceMatcher::matching_blocks() const {
    const std::size_t la = a_.size(), lb = b_.size();
    std::vector<std::array<std::size_t, 4>> queue{{0, la, 0, lb}};
    std::vector<std::array<std::size_t, 3>> blocks;
    while (!queue.empty()) {
        const auto [alo, ahi, blo, bhi] = queue.back();
        queue.pop_back();
        const auto x = find_longest_match(alo, ahi, blo, bhi);
        const auto [i, j, k] = x;
        if (k) {
            blocks.push_back(x);
            if (alo < i && blo < j) queue.push_back({alo, i, blo, j});
            if (i + k < ahi && j + k < bhi) queue.push_back({i + k, ahi, j + k, bhi});
        }
    }
    std::ranges::sort(blocks);
    std::vector<std::array<std::size_t, 3>> out;
    std::size_t i1 = 0, j1 = 0, k1 = 0;
    for (const auto& [i2, j2, k2] : blocks) {
        if (i1 + k1 == i2 && j1 + k1 == j2) {
            k1 += k2;
        } else {
            if (k1) out.push_back({i1, j1, k1});
            i1 = i2, j1 = j2, k1 = k2;
        }
    }
    if (k1) out.push_back({i1, j1, k1});
    out.push_back({la, lb, 0});
    return out;
}

std::vector<Opcode> SequenceMatcher::opcodes() const {
    std::size_t i = 0, j = 0;
    std::vector<Opcode> out;
    for (const auto& [ai, bj, size] : matching_blocks()) {
        if (i < ai && j < bj) out.push_back({DiffTag::replace, i, ai, j, bj});
        else if (i < ai) out.push_back({DiffTag::delete_, i, ai, j, bj});
        else if (j < bj) out.push_back({DiffTag::insert, i, ai, j, bj});
        i = ai + size;
        j = bj + size;
        if (size) out.push_back({DiffTag::equal, ai, i, bj, j});
    }
    return out;
}

std::vector<std::vector<Opcode>> SequenceMatcher::grouped_opcodes(std::size_t n) const {
    auto codes = opcodes();
    if (codes.empty()) codes.push_back({DiffTag::equal, 0, 1, 0, 1});
    if (codes.front().tag == DiffTag::equal) {
        auto& c = codes.front();
        c.i1 = std::max(c.i1, c.i2 >= n ? c.i2 - n : 0);
        c.j1 = std::max(c.j1, c.j2 >= n ? c.j2 - n : 0);
    }
    if (codes.back().tag == DiffTag::equal) {
        auto& c = codes.back();
        c.i2 = std::min(c.i2, c.i1 + n);
        c.j2 = std::min(c.j2, c.j1 + n);
    }
    const std::size_t nn = n + n;
    std::vector<std::vector<Opcode>> groups;
    std::vector<Opcode> group;
    for (auto c : codes) {
        if (c.tag == DiffTag::equal && c.i2 - c.i1 > nn) {
            group.push_back({DiffTag::equal, c.i1, std::min(c.i2, c.i1 + n), c.j1, std::min(c.j2, c.j1 + n)});
            groups.push_back(std::move(group));
            group.clear();
            c.i1 = std::max(c.i1, c.i2 >= n ? c.i2 - n : 0);
            c.j1 = std::max(c.j1, c.j2 >= n ? c.j2 - n : 0);
        }
        group.push_back(c);
    }
    if (!group.empty() && !(group.size() == 1 && group.front().tag == DiffTag::equal)) groups.push_back(std::move(group));
    return groups;
}

namespace {
std::string format_range(std::size_t start, std::size_t stop) {
    std::size_t beginning = start + 1;
    const std::size_t length = stop - start;
    if (length == 1) return std::format("{}", beginning);
    if (length == 0) --beginning;
    return std::format("{},{}", beginning, length);
}
}   // namespace

std::vector<std::string> unified_diff(std::span<const std::string_view> a, std::span<const std::string_view> b, std::string_view fromfile,
                                      std::string_view tofile, std::string_view fromfiledate, std::string_view tofiledate, std::size_t n,
                                      std::string_view lineterm) {
    std::vector<std::string> out;
    bool started = false;
    for (const auto& group : SequenceMatcher(a, b).grouped_opcodes(n)) {
        if (!started) {
            started = true;
            const std::string fromdate = fromfiledate.empty() ? "" : std::format("\t{}", fromfiledate);
            const std::string todate = tofiledate.empty() ? "" : std::format("\t{}", tofiledate);
            out.push_back(std::format("--- {}{}{}", fromfile, fromdate, lineterm));
            out.push_back(std::format("+++ {}{}{}", tofile, todate, lineterm));
        }
        const auto& first = group.front();
        const auto& last = group.back();
        out.push_back(std::format("@@ -{} +{} @@{}", format_range(first.i1, last.i2), format_range(first.j1, last.j2), lineterm));
        for (const auto& op : group) {
            if (op.tag == DiffTag::equal) {
                for (std::size_t i = op.i1; i < op.i2; ++i) out.push_back(std::format(" {}", a[i]));
                continue;
            }
            if (op.tag == DiffTag::replace || op.tag == DiffTag::delete_)
                for (std::size_t i = op.i1; i < op.i2; ++i) out.push_back(std::format("-{}", a[i]));
            if (op.tag == DiffTag::replace || op.tag == DiffTag::insert)
                for (std::size_t j = op.j1; j < op.j2; ++j) out.push_back(std::format("+{}", b[j]));
        }
    }
    return out;
}

std::vector<std::string_view> split_lines(std::string_view text, bool keepends, bool bytes_mode) {
    std::vector<std::string_view> out;
    std::size_t start = 0, i = 0;
    while (i < text.size()) {
        std::size_t brk = 0;   // length of the line break at i (0 = none)
        const auto c = static_cast<unsigned char>(text[i]);
        if (c == '\n') brk = 1;
        else if (c == '\r') brk = (i + 1 < text.size() && text[i + 1] == '\n') ? 2 : 1;
        else if (!bytes_mode) {
            if (c == 0x0b || c == 0x0c || c == 0x1c || c == 0x1d || c == 0x1e) brk = 1;
            else if (c == 0xC2 && i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0x85) brk = 2;
            else if (c == 0xE2 && i + 2 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0x80 &&
                     (static_cast<unsigned char>(text[i + 2]) == 0xA8 || static_cast<unsigned char>(text[i + 2]) == 0xA9)) brk = 3;
        }
        if (brk == 0) {
            ++i;
            continue;
        }
        out.push_back(text.substr(start, (keepends ? i + brk : i) - start));
        i += brk;
        start = i;
    }
    if (start < text.size()) out.push_back(text.substr(start));
    return out;
}

}   // namespace astrala::textlib
