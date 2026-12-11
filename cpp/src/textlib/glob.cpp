// Matches: Python 3.14 fnmatch.translate/_translate (sets, ranges, empty ranges, escapes) and pathlib.Path.glob
// (segment-wise selection, "**", trailing separator, no symlink recursion). Used by astrala/tools.py (glob, grep
// name filter), astrala/rules.py and astrala/devtools.py (fnmatchcase).
#include "astrala/textlib/glob.hpp"

#if ASTRALA_WINDOWS
#include <windows.h>
#endif

#include <format>
#include <algorithm>
#include <optional>
#include <set>
#include <vector>

#include "astrala/base/text.hpp"

namespace astrala::textlib {

namespace {

// fnmatch._translate with `*` -> ".*" (this engine needs no atomic groups) and ? -> "."
std::string translate(std::string_view pat) {
    std::string res;
    std::size_t i = 0;
    const std::size_t n = pat.size();
    auto chunk_escape = [](std::string_view s) {
        std::string o;
        for (const char c : s) {
            if (c == '\\') o += "\\\\";
            else if (c == '-') o += "\\-";
            else o.push_back(c);
        }
        return o;
    };
    while (i < n) {
        const char c = pat[i++];
        if (c == '*') {
            res += ".*";
            while (i < n && pat[i] == '*') ++i;
        } else if (c == '?') {
            res += ".";
        } else if (c == '[') {
            std::size_t j = i;
            if (j < n && pat[j] == '!') ++j;
            if (j < n && pat[j] == ']') ++j;
            while (j < n && pat[j] != ']') ++j;
            if (j >= n) {
                res += "\\[";
                continue;
            }
            std::string stuff;
            std::string_view inner = pat.substr(i, j - i);
            if (inner.find('-') == std::string_view::npos) {
                for (const char x : inner) stuff += x == '\\' ? std::string("\\\\") : std::string(1, x);
            } else {
                std::vector<std::string> chunks;
                std::size_t start = i;
                std::size_t k = pat[i] == '!' ? i + 2 : i + 1;
                for (;;) {
                    const std::size_t f = k < j ? pat.substr(0, j).find('-', k) : std::string_view::npos;
                    if (f == std::string_view::npos) break;
                    chunks.emplace_back(pat.substr(start, f - start));
                    start = f + 1;
                    k = f + 3;
                }
                std::string last(pat.substr(start, j - start));
                if (!last.empty()) chunks.push_back(last);
                else chunks.back() += "-";
                // remove empty ranges (code points compared, as Python compares characters)
                auto last_start = [](const std::string& x) {
                    std::size_t p = x.size() - 1;
                    while (p > 0 && (static_cast<unsigned char>(x[p]) & 0xC0) == 0x80) --p;
                    return p;
                };
                auto cp_at = [](const std::string& x, std::size_t p) -> std::pair<char32_t, std::size_t> {
                    const auto d = text::decode_utf8(x, p);
                    return d ? std::pair{d->value, d->length} : std::pair{static_cast<char32_t>(static_cast<unsigned char>(x[p])), std::size_t{1}};
                };
                for (std::size_t m = chunks.size() - 1; m > 0; --m) {
                    if (chunks[m - 1].empty() || chunks[m].empty()) continue;
                    const std::size_t ls = last_start(chunks[m - 1]);
                    const auto [lc, llen] = cp_at(chunks[m - 1], ls);
                    const auto [fc, flen] = cp_at(chunks[m], 0);
                    if (lc > fc) {
                        chunks[m - 1] = chunks[m - 1].substr(0, ls) + chunks[m].substr(flen);
                        chunks.erase(chunks.begin() + static_cast<std::ptrdiff_t>(m));
                    }
                    (void)llen;
                }
                for (std::size_t m = 0; m < chunks.size(); ++m) stuff += (m ? "-" : "") + chunk_escape(chunks[m]);
            }
            i = j + 1;
            if (stuff.empty()) {
                res += "[^\\s\\S]";   // empty range: never matches (Python: (?!))
            } else if (stuff == "!") {
                res += ".";
            } else {
                std::string esc;
                for (const char x : stuff) {   // escape set operations && ~~ ||
                    if (x == '&' || x == '~' || x == '|') esc.push_back('\\');
                    esc.push_back(x);
                }
                if (esc[0] == '!') esc[0] = '^';
                else if (esc[0] == '^' || esc[0] == '[') esc.insert(0, 1, '\\');
                res += "[" + esc + "]";
            }
        } else {
            res += regex_escape(std::string_view(&c, 1));
        }
    }
    return "(?s:" + res + ")\\Z";
}

bool has_magic(std::string_view s) { return s.find_first_of("*?[") != std::string_view::npos; }

}   // namespace

Result<FnPattern> FnPattern::compile(std::string_view pattern) {
    if (pattern.size() > kGlobMaxPatternBytes) return fail("limit", "the pattern is too long", 400);
    auto rx = Regex::compile(translate(pattern));
    if (!rx) {
        // a pattern that is not valid UTF-8: compare bytes literally through \xNN-free fallback (never matches text
        // that is valid UTF-8 differently): refuse
        return std::unexpected(rx.error());
    }
    return FnPattern(std::move(*rx));
}

bool FnPattern::match(std::string_view name) const {
    auto m = rx_.match(name);
    return m && m->has_value();
}

bool fnmatchcase(std::string_view name, std::string_view pattern) {
    auto p = FnPattern::compile(pattern);
    return p && p->match(name);
}

bool fnmatch(std::string_view name, std::string_view pattern) { return fnmatchcase(name, pattern); }

namespace {

namespace fs = std::filesystem;

struct Globber {
    std::vector<std::string> segs;
    std::vector<std::optional<FnPattern>> pats;
    bool dir_only = false;
    const std::function<bool(const fs::path&)>& fn;
    bool stopped = false;

    static bool is_dir(const fs::path& p) {
        std::error_code ec;
        return fs::is_directory(p, ec);
    }
    static bool exists(const fs::path& p) {
        std::error_code ec;
        return fs::exists(fs::symlink_status(p, ec)) && !ec;
    }
    bool dedupe = false;                 // more than one "**": the same path can be reached twice
    std::set<std::string> seen;
    void yield(const fs::path& p) {
        if (stopped) return;
        if (dir_only && !is_dir(p)) return;
        if (dedupe && !seen.insert(p.string()).second) return;
        if (!fn(p)) stopped = true;
    }
    // select(p, k): p exists and segments k.. remain
    void select(const fs::path& p, std::size_t k, std::size_t depth) {
        if (stopped) return;
        if (k == segs.size()) {
            yield(p);
            return;
        }
        const std::string& seg = segs[k];
        if (seg == "**") {
            // zero directories, then every directory below (not through symlinks); at the end also files
            const bool last = k + 1 == segs.size();
            walk(p, k, depth, last);
            return;
        }
        if (!pats[k]) {
            const fs::path q = p / seg;
            if (k + 1 == segs.size()) {
                if (exists(q)) yield(q);
            } else if (is_dir(q)) {
                select(q, k + 1, depth);
            }
            return;
        }
        if (!is_dir(p)) return;
        std::error_code ec;
        for (fs::directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path& q = it->path();
            const std::string name = q.filename().string();
            if (!pats[k]->match(name)) continue;
            if (k + 1 < segs.size()) {
                if (is_dir(q)) select(q, k + 1, depth);
            } else {
                yield(q);
            }
            if (stopped) return;
        }
    }
    void walk(const fs::path& p, std::size_t k, std::size_t depth, bool last) {
        if (stopped || depth > kGlobMaxDepth) return;
        if (last) yield(p);
        else select(p, k + 1, depth);
        std::error_code ec;
        std::vector<fs::path> dirs;
        for (fs::directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
#if ASTRALA_WINDOWS
            // std::filesystem reports only true symlinks as links on Windows: junctions and mount points are links too.
            const DWORD attrs = ::GetFileAttributesW(it->path().c_str());
            const bool link = it->is_symlink(e2) || (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
#else
            const bool link = it->is_symlink(e2);
#endif
            const bool dir = !link && it->is_directory(e2);
            if (dir) dirs.push_back(it->path());
            else if (last && !dir_only) yield(it->path());   // "**/" lists real directories only (no symlinks)
            if (stopped) return;
        }
        for (const auto& d : dirs) walk(d, k, depth + 1, last);
    }
};

}   // namespace

Status glob(const fs::path& base, std::string_view pattern, const std::function<bool(const fs::path&)>& fn) {
    if (pattern.size() > kGlobMaxPatternBytes) return fail("limit", "the pattern is too long", 400);
    if (pattern.empty()) return fail("invalid", "Unacceptable pattern: ''", 400);
    if (pattern.front() == '/') return fail("invalid", "Non-relative patterns are unsupported", 400);
    Globber g{{}, {}, false, fn, false, false, {}};
    std::size_t start = 0;
    while (start <= pattern.size()) {
        const std::size_t slash = pattern.find('/', start);
        const std::string_view seg = pattern.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (!seg.empty() && seg != ".") g.segs.emplace_back(seg);
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    g.dir_only = pattern.back() == '/';
    g.dedupe = std::ranges::count(g.segs, std::string("**")) > 1;
    if (g.segs.empty()) return fail("invalid", std::format("Unacceptable pattern: '{}'", pattern), 400);
    for (const auto& s : g.segs) {
        if (s == "**" || !has_magic(s)) {
            g.pats.emplace_back(std::nullopt);
            continue;
        }
        auto p = FnPattern::compile(s);
        if (!p) return std::unexpected(p.error());
        g.pats.emplace_back(std::move(*p));
    }
    g.select(base, 0, 0);
    return {};
}

}   // namespace astrala::textlib
