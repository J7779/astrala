// Port of astrala/redact.py (redact, redact_obj, SECRET_KEY_RE, URL_PATTERNS) onto astrala::textlib.
//
// Python constructs textlib does not run, and their linear equivalents:
//   - PEM pattern `-----BEGIN ((?:[A-Z0-9]+ )*)PRIVATE KEY-----[\s\S]*?-----END \1PRIVATE KEY-----` (back-reference):
//     every BEGIN and END marker is parsed by hand once (overlapping occurrences included), END positions are kept
//     per label, and each BEGIN takes the first END of its label after it (binary search): O(n log n).
//   - `(?!\[REDACTED\])X+` where every character of "[REDACTED]" is in X (webhook, x-header, URL query patterns): the
//     value is written as "a run of X that does not start with [REDACTED]" (not_prefix_run below), case-insensitive
//     when the Python pattern is.
//   - name = value pattern: `(?!\d+\b)` is written as "the run does not start with digits followed by a non-word
//     character or the end"; `(?!\[REDACTED\])` there cannot extend past "[REDACTED" (']' is outside the value
//     class), so the replacement callback leaves exactly that case unchanged, which is what Python does.
//   - single-character look-arounds `(?<![\w\-])`, `(?![\-\[])` run natively (allow_char_lookaround; the patterns
//     are ours, not user input).
#include "astrala/feat_dataops/redact.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "astrala/textlib/regex.hpp"

namespace astrala::feat_dataops {

namespace {

using textlib::Match;
using textlib::Regex;
using textlib::RegexOptions;

constexpr std::string_view kSecretName =
    R"([A-Za-z0-9_\-]*(?:api[_\-]?key|apikey|secret|password|passwd|pwd|token|access[_\-]?key)"
    R"(|private[_\-]?key|auth[_\-]?key|session[_\-]?id|sessionid|csrf))";

// The Python escape of one character for use in a pattern / a class.
std::string esc(char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) return std::string(1, c);
    return std::string{'\\', c};
}

// A maximal run of [^excl] (at least `min` characters) that does not start with `lit` (every character of `lit` is
// in the class): the linear form of `(?!lit)[^excl]{min,}`.
std::string not_prefix_run(std::string_view excl, std::string_view lit, std::size_t min) {
    const std::string cls = "[^" + std::string(excl) + "]";
    auto quant = [](std::size_t n) -> std::string {
        if (n == 0) return "*";
        if (n == 1) return "+";
        return "{" + std::to_string(n) + ",}";
    };
    std::string out = "(?:";
    std::string prefix;
    bool first = true;
    for (std::size_t k = 0; k < lit.size(); ++k) {
        if (!first) out += "|";
        first = false;
        const std::size_t rest = min > k + 1 ? min - k - 1 : 0;
        out += prefix + "[^" + std::string(excl) + esc(lit[k]) + "]" + cls + quant(rest);
        if (k >= min && k >= 1) out += "|" + prefix + "(?!" + cls + ")";
        prefix += esc(lit[k]);
    }
    return out + ")";
}

// name = value: the value class and its digits rule (see the file comment).
std::string secret_value() {
    const std::string c = R"([^\s"',;&}\]])";
    const std::string nd = R"([^\s"',;&}\]\d])";
    const std::string wnd = R"([^\W\d])";
    return "(" + nd + c + "{3,}|\\d{3,}" + wnd + c + "*|\\d{2}" + wnd + c + "+|\\d" + wnd + c + "{2,})";
}

struct Step {
    Regex re;
    // Either a Python replacement template or a function of the match.
    std::variant<std::string, std::function<std::string(const Match&)>> repl;
};

struct Compiled {
    std::vector<Step> steps;      // _PATTERNS after the PEM one
    std::vector<Step> url_steps;  // URL_PATTERNS
    std::optional<Regex> secret_key;
    std::optional<Regex> cookie_inner;
    bool ok = false;
    std::string problem;          // the first pattern that failed to compile, with textlib's message
};

std::optional<Regex> compile(std::string_view pattern, unsigned flags, bool lookaround = false, std::string* problem = nullptr) {
    auto r = Regex::compile(pattern, RegexOptions{.flags = flags, .allow_char_lookaround = lookaround});
    if (!r) {
        if (problem != nullptr && problem->empty()) *problem = std::string(pattern) + ": " + r.error().message;
        return std::nullopt;
    }
    return std::move(*r);
}

bool iequal_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

const Compiled& compiled() noexcept {
    static const Compiled c = []() noexcept {
        Compiled out;
        try {
            using textlib::kIgnoreCase;
            const std::string mask(kMask);
            bool fine = true;
            auto add = [&](std::vector<Step>& to, std::string_view pat, unsigned flags,
                           std::variant<std::string, std::function<std::string(const Match&)>> repl) {
                // Fixed patterns of ours, never user input: textlib's one-character look-arounds (still linear) are allowed.
                auto r = compile(pat, flags, /*lookaround=*/true, &out.problem);
                if (!r) {
                    fine = false;
                    return;
                }
                to.push_back(Step{std::move(*r), std::move(repl)});
            };
            out.cookie_inner = compile(R"(([^=;\s]+)=([^;]*))", 0);
            // user:password@ in URLs
            add(out.steps, R"(\b([a-z][a-z0-9+.\-]*://)([^\s/:@]+):([^\s/@]+)@)", kIgnoreCase, std::string(R"(\1\2:[REDACTED]@)"));
            // Authorization headers
            add(out.steps,
                R"(\b((?:proxy-)?authorization\s*[:=]\s*["']?)(?:(bearer|basic|token|digest)\s+)?[^\s"',;]+)", kIgnoreCase,
                std::function<std::string(const Match&)>([mask](const Match& m) {
                    std::string s(m.group(1).value_or(""));
                    if (auto g = m.group(2)) s += std::string(*g) + " ";
                    return s + mask;
                }));
            add(out.steps, R"(\b(bearer)\s+[A-Za-z0-9\-._~+/]{8,}=*)", kIgnoreCase, std::string(R"(\1 [REDACTED])"));
            // Cookie headers: names kept
            const Regex* inner = out.cookie_inner ? &*out.cookie_inner : nullptr;
            add(out.steps, R"(\b((?:set-)?cookie\s*:\s*)([^\r\n]+))", kIgnoreCase,
                std::function<std::string(const Match&)>([inner, mask](const Match& m) {
                    std::string head(m.group(1).value_or(""));
                    const std::string_view body = m.group(2).value_or("");
                    if (inner == nullptr) return head + mask;
                    auto r = inner->sub(R"(\1=[REDACTED])", body);
                    return head + (r ? *r : mask);
                }));
            add(out.steps, R"(\b(wk_[0-9a-f]{6,16}_)[A-Za-z0-9_\-]{16,})", 0, std::string(R"(\1[REDACTED])"));
            add(out.steps, R"(\bak_[A-Za-z0-9_\-]{16,})", 0, std::string("ak_[REDACTED]"));
            add(out.steps, std::string(R"((/api/pub/hooks/[A-Za-z0-9_.~%\-]+/))") + not_prefix_run(R"(\s/?#"'<>\\)", kMask, 1), 0,
                std::string(R"(\1[REDACTED])"));
            for (const char* p : {R"(\bsk-(?:ant-|proj-|svcacct-)?[A-Za-z0-9_\-]{20,})",
                                  R"(\b(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{30,}\b)",
                                  R"(\bgithub_pat_[A-Za-z0-9_]{22,})",
                                  R"(\bglpat-[A-Za-z0-9_\-]{20,})",
                                  R"(\bhf_[A-Za-z0-9]{30,}\b)",
                                  R"(\b(?:AKIA|ASIA|AGPA|AIDA|AROA)[A-Z0-9]{16}\b)",
                                  R"(\bAIza[0-9A-Za-z_\-]{35})",
                                  R"(\bya29\.[0-9A-Za-z_\-]{20,})",
                                  R"(\bxox[abposr]-[A-Za-z0-9\-]{10,})",
                                  R"(\b(?:sk|rk)_(?:live|test)_[A-Za-z0-9]{16,})",
                                  R"(\beyJ[A-Za-z0-9_\-]{8,}\.eyJ[A-Za-z0-9_\-]{8,}\.[A-Za-z0-9_\-]{8,})"}) {
                add(out.steps, p, 0, std::string("[REDACTED]"));
            }
            add(out.steps, R"(\b(AccountKey|SharedAccessKey|SharedAccessSignature)=([^;\s"']+))", kIgnoreCase,
                std::string(R"(\1=[REDACTED])"));
            add(out.steps,
                R"(([?&](?:api[_\-]?key|key|token|access_token|refresh_token|auth|sig|signature|password|secret|client_secret)=)[^&\s#"']+)",
                kIgnoreCase, std::string(R"(\1[REDACTED])"));
            // name = value
            add(out.steps, std::string(R"(\b()") + std::string(kSecretName) + R"()\b(["']?\s*[:=]\s*["']?))" + secret_value(),
                kIgnoreCase, std::function<std::string(const Match&)>([mask](const Match& m) {
                    const std::string_view value = m.group(3).value_or("");
                    const std::string_view subject = m.subject();
                    const std::size_t end = m.end(0);
                    if (iequal_ascii(value, "[REDACTED") && end < subject.size() && subject[end] == ']') {
                        return std::string(m.group(0).value_or(""));
                    }
                    return std::string(m.group(1).value_or("")) + std::string(m.group(2).value_or("")) + mask;
                }));
            // x-...-key headers
            add(out.steps,
                std::string(R"(\b(x-[a-z0-9\-]*(?:key|token|auth|secret)[a-z0-9\-]*["']?\s*[:=]\s*["']?))") +
                    not_prefix_run(R"(\s"',;)", kMask, 4),
                kIgnoreCase, std::string(R"(\1[REDACTED])"));
            // --secret-flag VALUE
            add(out.steps, std::string(R"((?<![\w\-])(--?(?:)") + std::string(kSecretName) + R"())(\s+)(?![\-\[])([^\s"']{4,}))",
                kIgnoreCase, std::string(R"(\1\2[REDACTED])"));

            add(out.url_steps, R"(\b([a-z][a-z0-9+.\-]*://)([^\s/:@]+):([^\s/@]+)@)", kIgnoreCase, std::string(R"(\1\2:[REDACTED]@)"));
            add(out.url_steps, R"(\b([a-z][a-z0-9+.\-]*://):([^\s/@]+)@)", kIgnoreCase, std::string(R"(\1:[REDACTED]@)"));
            add(out.url_steps,
                std::string(R"(([?&#;](?:api[_\-]?key|key|token|access_token|refresh_token|id_token|auth|sig|signature|password|passwd|pwd)"
                            R"(|secret|client_secret)=))") + not_prefix_run(R"(&\s#"';)", kMask, 1),
                kIgnoreCase, std::string(R"(\1[REDACTED])"));
            out.secret_key = compile(std::string("^(?:") + std::string(kSecretName) + "|authorization|cookie|set-cookie|headers)$",
                                     kIgnoreCase);
            out.ok = fine && out.secret_key.has_value() && out.cookie_inner.has_value();
        } catch (...) {
            out.ok = false;
        }
        return out;
    }();
    return c;
}

// ---------------------------------------------------------------- PEM private keys

bool is_label_char(char c) noexcept { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }

// At `i` (just after "-----BEGIN " or "-----END "): the label "((?:[A-Z0-9]+ )*)" when "PRIVATE KEY-----" follows
// it; returns the label length, or npos.
std::size_t pem_label(std::string_view s, std::size_t i) noexcept {
    constexpr std::string_view kTail = "PRIVATE KEY-----";
    std::size_t j = i;
    while (j < s.size() && (is_label_char(s[j]) || s[j] == ' ')) ++j;
    // The label is followed by "PRIVATE KEY" (11 run characters) and "-----": the label ends 11 before the run end.
    if (j - i < 11) return std::string_view::npos;
    const std::size_t k = j - 11;
    if (s.substr(k).substr(0, kTail.size()) != kTail) return std::string_view::npos;
    // (word ' ')*: no leading space, no double space, ends with a space or is empty.
    const std::string_view label = s.substr(i, k - i);
    if (!label.empty()) {
        if (label.front() == ' ' || label.back() != ' ') return std::string_view::npos;
        for (std::size_t x = 1; x < label.size(); ++x) {
            if (label[x] == ' ' && label[x - 1] == ' ') return std::string_view::npos;
        }
    }
    return k - i;
}

std::string pass_pem(std::string_view s) {
    constexpr std::string_view kBegin = "-----BEGIN ";
    constexpr std::string_view kEnd = "-----END ";
    constexpr std::string_view kTail = "PRIVATE KEY-----";
    if (s.find(kBegin) == std::string_view::npos) return std::string(s);
    std::map<std::string, std::vector<std::size_t>, std::less<>> ends;   // label -> END marker starts (ascending)
    for (std::size_t p = s.find(kEnd); p != std::string_view::npos; p = s.find(kEnd, p + 1)) {
        const std::size_t n = pem_label(s, p + kEnd.size());
        if (n != std::string_view::npos) ends[std::string(s.substr(p + kEnd.size(), n))].push_back(p);
    }
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t b = s.find(kBegin, i);
        if (b == std::string_view::npos) break;
        const std::size_t n = pem_label(s, b + kBegin.size());
        std::size_t stop = std::string_view::npos;
        std::string_view label;
        if (n != std::string_view::npos) {
            label = s.substr(b + kBegin.size(), n);
            const std::size_t body = b + kBegin.size() + n + kTail.size();
            if (auto it = ends.find(label); it != ends.end()) {
                auto e = std::lower_bound(it->second.begin(), it->second.end(), body);
                if (e != it->second.end()) stop = *e;
            }
        }
        if (stop == std::string_view::npos) {
            out.append(s.substr(i, b + 1 - i));
            i = b + 1;
            continue;
        }
        out.append(s.substr(i, b - i));
        out.append("-----BEGIN ").append(label).append(kTail).append(kMask);
        out.append("-----END ").append(label).append(kTail);
        i = stop + kEnd.size() + label.size() + kTail.size();
    }
    if (i < s.size()) out.append(s.substr(i));
    return out;
}

// Applies steps in order; nullopt on any failure.
std::optional<std::string> run_steps(const std::vector<Step>& steps, std::string text) {
    for (const Step& st : steps) {
        if (text.empty()) break;
        auto r = std::holds_alternative<std::string>(st.repl) ? st.re.sub(std::get<std::string>(st.repl), text)
                                                              : st.re.sub(std::get<1>(st.repl), text);
        if (!r) return std::nullopt;
        text = std::move(*r);
    }
    return text;
}

}   // namespace

std::string redact(std::string_view text) noexcept {
    try {
        if (text.empty()) return {};
        const Compiled& c = compiled();
        if (!c.ok) return std::string(kMask);
        auto r = run_steps(c.steps, pass_pem(text));
        return r ? std::move(*r) : std::string(kMask);
    } catch (...) {
        try {
            return std::string(kMask);
        } catch (...) {
            return {};
        }
    }
}

std::string redact_urls(std::string_view text) noexcept {
    try {
        if (text.empty()) return {};
        const Compiled& c = compiled();
        if (!c.ok) return std::string(kMask);
        auto r = run_steps(c.url_steps, std::string(text));
        return r ? std::move(*r) : std::string(kMask);
    } catch (...) {
        try {
            return std::string(kMask);
        } catch (...) {
            return {};
        }
    }
}

std::optional<std::string> redact_problem() {
    const Compiled& c = compiled();
    if (c.ok) return std::nullopt;
    return c.problem.empty() ? std::string("redaction patterns unavailable") : c.problem;
}

bool is_secret_key(std::string_view key) noexcept {
    try {
        const Compiled& c = compiled();
        if (!c.ok) return true;
        auto r = c.secret_key->match(key);
        return !r || r->has_value();
    } catch (...) {
        return true;
    }
}

namespace {
Json redact_obj_at(const Json& v, int depth) {
    if (depth > kRedactObjMaxDepth) return Json(kMask);
    if (v.is_object()) {
        Json out = Json::object();
        for (const auto& [k, x] : v.members()) {
            if (is_secret_key(k) && (x.is_string() || x.is_object()) && x.truthy()) {
                if (x.is_string()) {
                    out.set(k, Json(kMask));
                } else {
                    Json masked = Json::object();
                    for (const auto& [kk, ignored] : x.members()) masked.set(kk, Json(kMask));
                    out.set(k, std::move(masked));
                }
            } else {
                out.set(k, redact_obj_at(x, depth + 1));
            }
        }
        return out;
    }
    if (v.is_array()) {
        Json out = Json::array();
        for (const Json& x : v.items()) out.push_back(redact_obj_at(x, depth + 1));
        return out;
    }
    if (v.is_string()) return Json(redact(v.str()));
    return v;
}
}   // namespace

Json redact_obj(const Json& value) noexcept {
    try {
        return redact_obj_at(value, 0);
    } catch (...) {
        return Json();
    }
}

}   // namespace astrala::feat_dataops
