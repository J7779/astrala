// Python matched: astrala/engines.py (valid_version, version_key, newer, _is_pre, parse_pypi, parse_github, canon,
// _TAG_RE, _NAME_RE, ASSET_RE). PEP 440 parsing / ordering / specifiers follow PEP 440 and packaging's rules
// (VERSION_PATTERN, _cmpkey, Specifier operators) for the subset Astrala uses.
#include "versions.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <tuple>

namespace astrala::appmgmt {

namespace {

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
bool is_alnum(char c) noexcept { return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
char lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
bool is_sep(char c) noexcept { return c == '-' || c == '_' || c == '.'; }

struct Cursor {
    std::string_view s;
    std::size_t i = 0;
    [[nodiscard]] bool done() const noexcept { return i >= s.size(); }
    [[nodiscard]] char peek(std::size_t k = 0) const noexcept { return i + k < s.size() ? s[i + k] : '\0'; }
    bool number(std::uint64_t& out) {
        if (!is_digit(peek())) return false;
        std::uint64_t v = 0;
        while (is_digit(peek())) {
            if (__builtin_mul_overflow(v, 10U, &v) || __builtin_add_overflow(v, static_cast<std::uint64_t>(peek() - '0'), &v))
                return false;
            ++i;
        }
        out = v;
        return true;
    }
    bool literal(std::string_view w) {
        if (s.substr(i).starts_with(w)) {
            i += w.size();
            return true;
        }
        return false;
    }
    // [-_.]?N? after a label: the separator is only taken together with digits.
    std::uint64_t optional_number(bool& bad) {
        std::uint64_t n = 0;
        if (is_sep(peek()) && is_digit(peek(1))) {
            ++i;
            if (!number(n)) bad = true;
        } else if (is_digit(peek())) {
            if (!number(n)) bad = true;
        }
        return n;
    }
};

// Tri-state comparison helpers for _cmpkey's Infinity / NegativeInfinity.
template <class T>
int cmp(const T& a, const T& b) noexcept {
    return a < b ? -1 : (b < a ? 1 : 0);
}

std::vector<std::uint64_t> digits_of(std::string_view s) {
    std::vector<std::uint64_t> out;
    for (std::size_t i = 0; i < s.size();) {
        if (!is_digit(s[i])) { ++i; continue; }
        std::uint64_t v = 0;
        while (i < s.size() && is_digit(s[i])) {
            v = (v > UINT64_MAX / 10) ? UINT64_MAX : v * 10 + static_cast<std::uint64_t>(s[i] - '0');
            ++i;
        }
        out.push_back(v);
    }
    return out;
}

bool truthy(const Json& j) {
    switch (j.kind()) {
        case Json::Kind::null: return false;
        case Json::Kind::boolean: return j.bool_or(false);
        case Json::Kind::integer: return j.int_or(0) != 0;
        case Json::Kind::real: return j.double_or(0) != 0;
        case Json::Kind::string: return !j.str().empty();
        case Json::Kind::array: return j.size() != 0;
        case Json::Kind::object: return !j.members().empty();
    }
    return false;
}

// str(x or "") for scalar JSON values.
std::string py_str_or_empty(const Json& j) {
    if (!truthy(j)) return "";
    if (j.is_string()) return j.str();
    if (j.is_bool()) return "True";
    if (j.is_int()) return std::to_string(j.int_or(0));
    return "";
}

bool fullmatch_hex64(std::string_view s) noexcept {
    return s.size() == 64 && std::ranges::all_of(s, [](char c) {
        return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

bool asset_name_ok(std::string_view name) noexcept {
    if (name.empty()) return false;
    if (!std::ranges::all_of(name, [](char c) { return is_alnum(c) || c == '.' || c == '_' || c == '-'; })) return false;
    return name.ends_with("-bin-macos-arm64.zip") || name.ends_with("-bin-macos-arm64.tar.gz");
}

}   // namespace

std::optional<Pep440> parse_pep440(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) text.remove_suffix(1);
    if (text.size() > 256) return std::nullopt;
    std::string low;
    for (const char c : text) low.push_back(lower(c));
    Cursor c{low};
    Pep440 v;
    bool bad = false;
    c.literal("v");
    std::uint64_t n = 0;
    if (!c.number(n)) return std::nullopt;
    if (c.peek() == '!') {
        v.epoch = n;
        ++c.i;
        if (!c.number(n)) return std::nullopt;
    }
    v.release.push_back(n);
    while (c.peek() == '.' && is_digit(c.peek(1))) {
        ++c.i;
        if (!c.number(n) || v.release.size() >= kMaxReleaseParts) return std::nullopt;
        v.release.push_back(n);
    }
    // pre
    {
        const std::size_t save = c.i;
        if (is_sep(c.peek())) ++c.i;
        constexpr std::pair<std::string_view, int> labels[] = {{"alpha", 0}, {"beta", 1}, {"preview", 2}, {"pre", 2},
                                                               {"rc", 2},    {"a", 0},    {"b", 1},       {"c", 2}};
        bool found = false;
        for (const auto& [w, k] : labels) {
            if (c.literal(w)) {
                v.pre = std::pair<int, std::uint64_t>{k, c.optional_number(bad)};
                found = true;
                break;
            }
        }
        if (!found) c.i = save;
    }
    // post
    {
        const std::size_t save = c.i;
        if (c.peek() == '-' && is_digit(c.peek(1))) {
            ++c.i;
            if (!c.number(n)) return std::nullopt;
            v.post = n;
        } else {
            if (is_sep(c.peek())) ++c.i;
            if (c.literal("post") || c.literal("rev") || c.literal("r")) v.post = c.optional_number(bad);
            else c.i = save;
        }
    }
    // dev
    {
        const std::size_t save = c.i;
        if (is_sep(c.peek())) ++c.i;
        if (c.literal("dev")) v.dev = c.optional_number(bad);
        else c.i = save;
    }
    // local
    if (c.peek() == '+') {
        ++c.i;
        std::string seg;
        auto flush = [&]() -> bool {
            if (seg.empty()) return false;
            if (std::ranges::all_of(seg, is_digit)) {
                std::uint64_t x = 0;
                Cursor d{seg};
                if (!d.number(x)) return false;
                v.local.emplace_back(x);
            } else {
                v.local.emplace_back(seg);
            }
            seg.clear();
            return true;
        };
        while (!c.done()) {
            const char ch = c.peek();
            if (is_alnum(ch)) seg.push_back(ch);
            else if (is_sep(ch)) { if (!flush()) return std::nullopt; }
            else return std::nullopt;
            ++c.i;
        }
        if (!flush()) return std::nullopt;
    }
    if (!c.done() || bad) return std::nullopt;
    return v;
}

int compare_pep440(const Pep440& a, const Pep440& b) noexcept {
    if (int r = cmp(a.epoch, b.epoch)) return r;
    auto strip = [](std::vector<std::uint64_t> r) {
        while (!r.empty() && r.back() == 0) r.pop_back();
        return r;
    };
    if (int r = cmp(strip(a.release), strip(b.release))) return r;
    // pre: -inf when only dev, +inf when none
    auto pre_key = [](const Pep440& v) -> std::tuple<int, int, std::uint64_t> {
        if (!v.pre && !v.post && v.dev) return {-1, 0, 0};
        if (!v.pre) return {1, 0, 0};
        return {0, v.pre->first, v.pre->second};
    };
    if (int r = cmp(pre_key(a), pre_key(b))) return r;
    auto post_key = [](const Pep440& v) -> std::pair<int, std::uint64_t> {
        return v.post ? std::pair<int, std::uint64_t>{0, *v.post} : std::pair<int, std::uint64_t>{-1, 0};
    };
    if (int r = cmp(post_key(a), post_key(b))) return r;
    auto dev_key = [](const Pep440& v) -> std::pair<int, std::uint64_t> {
        return v.dev ? std::pair<int, std::uint64_t>{0, *v.dev} : std::pair<int, std::uint64_t>{1, 0};
    };
    if (int r = cmp(dev_key(a), dev_key(b))) return r;
    if (a.local.empty() || b.local.empty()) return cmp(!a.local.empty(), !b.local.empty());
    const std::size_t m = std::min(a.local.size(), b.local.size());
    for (std::size_t i = 0; i < m; ++i) {
        const auto& x = a.local[i];
        const auto& y = b.local[i];
        if (x.index() != y.index()) return x.index() == 0 ? 1 : -1;   // numbers sort after strings
        if (x.index() == 0) {
            if (int r = cmp(std::get<0>(x), std::get<0>(y))) return r;
        } else if (int r = cmp(std::get<1>(x), std::get<1>(y))) {
            return r;
        }
    }
    return cmp(a.local.size(), b.local.size());
}

std::optional<bool> specifier_contains(std::string_view spec, const Pep440& version) {
    bool all = true;
    std::size_t start = 0;
    while (start <= spec.size()) {
        const auto comma = spec.find(',', start);
        std::string_view one = spec.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
        while (!one.empty() && std::isspace(static_cast<unsigned char>(one.front())) != 0) one.remove_prefix(1);
        while (!one.empty() && std::isspace(static_cast<unsigned char>(one.back())) != 0) one.remove_suffix(1);
        if (one.empty()) {
            if (comma == std::string_view::npos && start == 0) return true;   // "" = every version
            if (comma != std::string_view::npos || start != 0) return std::nullopt;
        }
        constexpr std::string_view ops[] = {"~=", "===", "==", "!=", "<=", ">=", "<", ">"};
        std::string_view op;
        for (const auto o : ops)
            if (one.starts_with(o)) { op = o; break; }
        if (op.empty()) return std::nullopt;
        std::string_view ver = one.substr(op.size());
        while (!ver.empty() && std::isspace(static_cast<unsigned char>(ver.front())) != 0) ver.remove_prefix(1);
        if (ver.empty()) return std::nullopt;
        bool ok = false;
        if (op == "===") {
            ok = false;   // arbitrary equality never matches a normalised interpreter version string here
        } else {
            const bool wildcard = ver.ends_with(".*");
            if (wildcard && op != "==" && op != "!=") return std::nullopt;
            auto target = parse_pep440(wildcard ? ver.substr(0, ver.size() - 2) : ver);
            if (!target) return std::nullopt;
            if (!target->local.empty() && op != "==" && op != "!=") return std::nullopt;
            if (wildcard && !target->local.empty()) return std::nullopt;
            if (op == "~=" && target->release.size() < 2) return std::nullopt;
            Pep440 cand = version;
            if (target->local.empty()) cand.local.clear();
            const int c = compare_pep440(cand, *target);
            auto prefix_eq = [&](const Pep440& p) {
                if (cand.epoch != p.epoch) return false;
                std::vector<std::uint64_t> r = cand.release;
                r.resize(std::max(r.size(), p.release.size()), 0);
                return std::equal(p.release.begin(), p.release.end(), r.begin()) && !p.pre && !p.post && !p.dev;
            };
            if (op == "==") ok = wildcard ? prefix_eq(*target) : c == 0;
            else if (op == "!=") ok = wildcard ? !prefix_eq(*target) : c != 0;
            else if (op == "<=") ok = c <= 0;
            else if (op == ">=") ok = c >= 0;
            else if (op == "<") ok = c < 0;
            else if (op == ">") ok = c > 0 && !(cand.post && !target->post && cand.release == target->release);
            else if (op == "~=") {
                Pep440 p = *target;
                p.release.pop_back();
                p.pre.reset(); p.post.reset(); p.dev.reset();
                ok = c >= 0 && prefix_eq(p);
            }
        }
        all = all && ok;
        if (comma == std::string_view::npos) break;
        start = comma + 1;
    }
    return all;
}

bool valid_version(std::string_view v) noexcept {
    if (v.empty() || v.size() > kMaxVersionChars || !is_alnum(v[0])) return false;
    return std::ranges::all_of(v.substr(1), [](char c) {
        return is_alnum(c) || c == '.' || c == '+' || c == '!' || c == '_' || c == '-';
    });
}

bool is_llama_tag(std::string_view t) noexcept {
    return t.size() >= 2 && t.size() <= 8 && t[0] == 'b' && std::ranges::all_of(t.substr(1), is_digit);
}

bool valid_dist_name(std::string_view n) noexcept {
    if (n.empty() || n.size() > 100 || !is_alnum(n[0])) return false;
    return std::ranges::all_of(n.substr(1), [](char c) { return is_alnum(c) || c == '.' || c == '_' || c == '-'; });
}

std::string canon(std::string_view name) {
    std::string out;
    bool in_sep = false;
    for (const char c : name) {
        if (is_sep(c)) {
            if (!in_sep) out.push_back('-');
            in_sep = true;
        } else {
            out.push_back(lower(c));
            in_sep = false;
        }
    }
    return out;
}

bool version_greater(std::string_view a, std::string_view b) {
    const auto pa = parse_pep440(a), pb = parse_pep440(b);
    if (pa.has_value() != pb.has_value()) return pa.has_value();
    if (pa) return compare_pep440(*pa, *pb) > 0;
    return digits_of(a) > digits_of(b);
}

bool newer(std::string_view a, std::string_view b) {
    if (a.empty() || b.empty()) return false;
    const auto pa = parse_pep440(a), pb = parse_pep440(b);
    if (pa && pb) return compare_pep440(*pb, *pa) > 0;
    const auto na = digits_of(a), nb = digits_of(b);
    return !na.empty() && !nb.empty() && nb > na;
}

std::vector<std::string> parse_pypi(const Json& data, std::optional<std::string_view> python_version, std::size_t limit) {
    std::optional<Pep440> pyv;
    if (python_version) pyv = parse_pep440(*python_version);
    std::vector<std::string> out;
    const Json* releases = data.find("releases");
    if (releases == nullptr || !releases->is_object()) return out;
    for (const auto& [ver, files] : releases->members()) {
        if (!valid_version(ver)) continue;
        const auto pv = parse_pep440(ver);
        if (!pv || pv->is_prerelease() || !files.is_array()) continue;
        bool ok = false;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const Json& f = files[i];
            if (!f.is_object() || truthy(f["yanked"])) continue;
            const Json& rp = f["requires_python"];
            if (truthy(rp)) {
                if (!rp.is_string()) continue;
                if (pyv) {
                    const auto in = specifier_contains(rp.str(), *pyv);
                    if (!in || !*in) continue;
                } else if (!specifier_contains(rp.str(), Pep440{.release = {3, 99}})) {
                    continue;   // invalid specifier
                }
            }
            ok = true;
            break;
        }
        if (ok) out.push_back(ver);
    }
    std::ranges::stable_sort(out, [](const std::string& x, const std::string& y) { return version_greater(x, y); });
    if (out.size() > limit) out.resize(limit);
    return out;
}

Result<GithubVersions> parse_github(const Json& releases, std::string_view tag_prefix, bool runtime, std::size_t limit) {
    GithubVersions g;
    if (releases.is_array()) {
        for (std::size_t i = 0; i < releases.size(); ++i) {
            const Json& r = releases[i];
            if (!r.is_object() || truthy(r["draft"]) || (truthy(r["prerelease"]) && !runtime)) continue;
            const std::string tag = py_str_or_empty(r["tag_name"]);
            if (runtime) {
                if (!is_llama_tag(tag)) continue;
                const Json& assets = r["assets"];
                if (truthy(assets) && !assets.is_array()) return fail("parse", "AttributeError");
                for (std::size_t k = 0; k < assets.size(); ++k) {
                    const Json& a = assets[k];
                    if (!a.is_object()) return fail("parse", "AttributeError");
                    const std::string name = py_str_or_empty(a["name"]);
                    if (!asset_name_ok(name)) continue;
                    const std::string digest = py_str_or_empty(a["digest"]);
                    GithubAsset asset;
                    asset.name = name;
                    asset.url = py_str_or_empty(a["browser_download_url"]);
                    const Json& size = a["size"];
                    if (!truthy(size)) asset.size = 0;
                    else if (size.is_int() || size.is_bool()) asset.size = size.is_bool() ? 1 : size.int_or(0);
                    else if (size.is_number()) asset.size = static_cast<std::int64_t>(size.double_or(0));
                    else if (size.is_string() && !size.str().empty() && size.str().size() < 19 &&
                             std::ranges::all_of(size.str(), is_digit))
                        asset.size = std::stoll(size.str());
                    else return fail("parse", size.is_string() ? "ValueError" : "TypeError");
                    if (digest.size() == 71 && digest.starts_with("sha256:") && fullmatch_hex64(digest.substr(7))) {
                        for (const char c : digest.substr(7)) asset.sha256.push_back(lower(c));
                    }
                    g.assets[tag] = std::move(asset);
                    break;
                }
                if (g.assets.contains(tag)) g.versions.push_back(tag);
            } else {
                std::string v = (!tag_prefix.empty() && tag.starts_with(tag_prefix)) ? tag.substr(tag_prefix.size()) : tag;
                if (valid_version(v) && is_digit(v[0])) g.versions.push_back(std::move(v));
            }
        }
    }
    std::ranges::stable_sort(g.versions, [](const std::string& x, const std::string& y) { return version_greater(x, y); });
    if (g.versions.size() > limit) g.versions.resize(limit);
    return g;
}

}   // namespace astrala::appmgmt
