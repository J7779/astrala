// WP-14 feat_studiotest: permission-rule engine. Python reference: astrala/rules.py (parse_command, command_allowed,
// _deny_candidates, command_denied, resolve_target, folder_of, inside, evaluate, suggestions, validate, redact,
// summarize_args, rules_for, add_rule) and astrala/tools.py (_shell_words, _command_heads, command_forms,
// command_blocked, PRECOMMANDS, SHELL_KEYWORDS, SHELL_NAMES).
#include "astrala/feat_studiotest/rules.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <format>
#include <map>

#include "astrala/app/services.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/textlib/glob.hpp"
#include "astrala/textlib/regex.hpp"
#include "pytext.hpp"
#include "schema.hpp"

namespace astrala::feat_studiotest::rules {

namespace fs = std::filesystem;
using textlib::Regex;

namespace {


constexpr std::array<std::string_view, 12> kWrappers = {"sudo", "doas", "env", "command", "exec", "nohup",
                                                         "time", "nice", "builtin", "xargs", "su", "eval"};
constexpr std::array<std::string_view, 28> kBroad = {"sh", "bash", "zsh", "fish", "dash", "python", "python3",
                                                      "node", "perl", "ruby", "eval", "rm", "sudo", "env", "curl",
                                                      "wget", "xargs", "find", "osascript", "open", "ssh", "scp",
                                                      "dd", "chmod", "chown", "mv", "cp", "kill"};
constexpr std::array<std::string_view, 30> kPrecommands = {
    "sudo", "doas", "env", "command", "exec", "nohup", "time", "nice", "builtin", "xargs", "su", "eval", "noglob",
    "nocorrect", "-", "busybox", "toybox", "stdbuf", "timeout", "gtimeout", "caffeinate", "ionice", "setsid", "arch",
    "chronic", "unbuffer", "watch", "chrt", "taskset", "nocache"};
constexpr std::array<std::string_view, 16> kShellKeywords = {"if", "then", "else", "elif", "while", "until", "do", "!",
                                                              "{", "}", "coproc", "export", "local", "typeset",
                                                              "declare", "readonly"};
constexpr std::array<std::string_view, 7> kShellNames = {"sh", "bash", "zsh", "dash", "ksh", "fish", "ash"};
constexpr std::array<std::string_view, 5> kDeclare = {"export", "local", "typeset", "declare", "readonly"};
constexpr std::string_view kSpecial = "$`*?[]{}<>()";

template <std::size_t N>
bool in(const std::array<std::string_view, N>& set, std::string_view s) noexcept {
    return std::ranges::find(set, s) != set.end();
}

// The fixed patterns of the Python modules, compiled once per thread (a pattern that cannot compile never matches).
const Regex& rx(std::string_view pattern) {
    static thread_local std::map<std::string, Regex, std::less<>> cache;
    if (auto it = cache.find(pattern); it != cache.end()) return it->second;
    auto r = Regex::compile(pattern);
    auto [it, _] = cache.emplace(std::string(pattern), r ? std::move(*r) : *Regex::compile("[^\\s\\S]"));
    return it->second;
}

bool rx_match(std::string_view pattern, std::string_view s, std::size_t pos = 0) {
    auto m = rx(pattern).match(s, pos);
    return m && m->has_value();
}
std::size_t rx_match_end(std::string_view pattern, std::string_view s, std::size_t pos) {
    auto m = rx(pattern).match(s, pos);
    return (m && m->has_value()) ? (*m)->end() : std::string_view::npos;
}
bool rx_search(std::string_view pattern, std::string_view s) {
    auto m = rx(pattern).search(s);
    return m && m->has_value();
}
bool rx_full(std::string_view pattern, std::string_view s) {
    auto m = rx(pattern).fullmatch(s);
    return m && m->has_value();
}

std::string_view basename(std::string_view w) noexcept {
    const auto k = w.rfind('/');
    return k == std::string_view::npos ? w : w.substr(k + 1);
}

bool assign(std::string_view w) { return rx_match(R"(^[A-Za-z_][A-Za-z0-9_]*=)", w); }

// The char after `pos` is end of text, white space, or one of ;&|) (the look-ahead of the Python patterns).
bool boundary_at(std::string_view s, std::size_t pos) {
    if (pos >= s.size()) return true;
    const char c = s[pos];
    if (c == ';' || c == '&' || c == '|' || c == ')') return true;
    return py::isspace(py::char_at(s, pos).cp);
}

std::string_view lstrip_blank(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
}

}   // namespace

std::string_view schema_sql() noexcept { return kRulesSchema; }

// ------------------------------------------------------------------ shell parsing

std::optional<Parsed> parse_command(std::string_view cmd) {
    Parsed out;
    std::string cur;
    char quote = 0;
    const std::size_t n = cmd.size();
    auto cut = [&] {
        const auto s = py::strip(cur);
        if (!s.empty()) out.segments.emplace_back(s);
        cur.clear();
    };
    auto at = [&](std::size_t k) -> char { return k < n ? cmd[k] : '\0'; };
    std::size_t i = 0;
    while (i < n) {
        const char c = cmd[i];
        if (quote == '\'') {
            cur += c;
            if (c == '\'') quote = 0;
            ++i;
            continue;
        }
        if (c == '\\') {
            if (i + 1 >= n) return std::nullopt;
            if (cmd[i + 1] == '\n') {   // line continuation
                i += 2;
                continue;
            }
            cur.append(cmd.substr(i, 2));
            i += 2;
            continue;
        }
        if (c == '`' || (c == '$' && at(i + 1) == '(')) out.unsafe = true;
        if (quote == 0 && (c == '(' || c == ')')) out.unsafe = true;   // subshell, zsh =(cmd), <(cmd), glob qualifiers
        if (quote == 0 && c == '$' && at(i + 1) == '\'') return std::nullopt;   // ANSI-C quoting: never on a guess
        if (quote == '"') {
            cur += c;
            if (c == '"') quote = 0;
            ++i;
            continue;
        }
        if (c == '\'' || c == '"') {
            quote = c;
            cur += c;
            ++i;
            continue;
        }
        if (c == ';' || c == '&' || c == '|' || c == '\n' || c == '\r') {
            cut();
            ++i;
            continue;
        }
        if ((c == '<' || c == '>') && at(i + 1) == '(') out.unsafe = true;   // process substitution
        if (c == '>') {
            std::size_t j = i + 1;
            if (at(j) == '>' || at(j) == '|') ++j;
            if (at(j) == '&') {   // 2>&1: duplicate a descriptor, no file
                const std::size_t e = rx_match_end(R"(\d+)", cmd, j + 1);
                if (e != std::string_view::npos && boundary_at(cmd, e)) {
                    cur.append(cmd.substr(i, e - i));
                    i = e;
                    continue;
                }
            }
            const std::string_view rest = lstrip_blank(cmd.substr(j));
            if (rest.starts_with("/dev/null") && boundary_at(rest, 9)) {
                cur += ">/dev/null";
                i = n - rest.size() + 9;
                continue;
            }
            out.unsafe = true;
        }
        cur += c;
        ++i;
    }
    if (quote != 0) return std::nullopt;
    cut();
    return out;
}

namespace {

bool has_wrapper(std::string_view seg) {
    const auto words = py::split(seg);
    const std::string_view first = words.empty() ? std::string_view() : words[0];
    return assign(first) || in(kWrappers, basename(first));
}

std::string strip_wrappers(std::string_view seg) {
    auto words = py::split(seg);
    std::size_t k = 0;
    while (k < words.size() && (assign(words[k]) || in(kWrappers, basename(words[k])) || words[k].starts_with("-"))) ++k;
    std::string out;
    for (; k < words.size(); ++k) {
        if (!out.empty()) out += ' ';
        out += words[k];
    }
    return out;
}

bool seg_allowed(std::string_view seg_raw, std::string_view pattern_raw) {
    const std::string seg = py::norm(seg_raw), pattern = py::norm(pattern_raw);
    if (!textlib::fnmatchcase(seg, pattern)) return false;
    if (has_wrapper(seg)) {   // the pattern must spell the wrapper out literally
        const auto pw = py::split(pattern), sw = py::split(seg);
        return !pw.empty() && !sw.empty() && pw[0] == sw[0];
    }
    return true;
}

// re.sub(r"\$\(|[`(){}]|[<>]\(", ";", cmd) (with_braces) or the command_forms variant without {}.
std::string rough_text(std::string_view cmd, bool with_braces) {
    std::string out;
    out.reserve(cmd.size());
    for (std::size_t i = 0; i < cmd.size(); ++i) {
        const char c = cmd[i];
        const char nx = i + 1 < cmd.size() ? cmd[i + 1] : '\0';
        if (c == '$' && nx == '(') {
            out += ';';
            ++i;
        } else if (c == '`' || c == '(' || c == ')' || (with_braces && (c == '{' || c == '}'))) {
            out += ';';
        } else if ((c == '<' || c == '>') && nx == '(') {
            out += ';';
            ++i;
        } else {
            out += c;
        }
    }
    return out;
}

// re.split(r"[;&|\n\r]+", s): pieces between runs of separators (empty pieces kept, as Python).
std::vector<std::string_view> split_ops(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t start = 0, i = 0;
    auto sep = [](char c) { return c == ';' || c == '&' || c == '|' || c == '\n' || c == '\r'; };
    while (i < s.size()) {
        if (sep(s[i])) {
            out.push_back(s.substr(start, i - start));
            while (i < s.size() && sep(s[i])) ++i;
            start = i;
        } else {
            ++i;
        }
    }
    out.push_back(s.substr(start));
    return out;
}

std::set<std::string> deny_candidates(std::string_view cmd) {
    std::set<std::string> out{py::norm(cmd)};
    if (auto parsed = parse_command(cmd)) {
        for (const auto& s : parsed->segments) out.insert(py::norm(s));
    }
    const std::string rough = rough_text(cmd, true);
    for (auto part : split_ops(rough)) {
        out.insert(py::norm(part));
        out.insert(py::norm(py::replace(py::replace(part, "'", ""), "\"", "")));
    }
    std::set<std::string> all = out;
    for (const auto& s : out) all.insert(strip_wrappers(s));
    all.erase(std::string());
    return all;
}

}   // namespace

bool command_allowed(std::string_view cmd, const std::vector<std::string>& patterns) {
    auto parsed = parse_command(cmd);
    if (!parsed || parsed->unsafe || parsed->segments.empty()) return false;
    for (const auto& s : parsed->segments) {
        bool any = false;
        for (const auto& p : patterns) any = any || seg_allowed(s, p);
        if (!any) return false;
    }
    return true;
}

bool command_denied(std::string_view cmd, const std::vector<std::string>& patterns) {
    const auto cands = deny_candidates(cmd);
    for (const auto& p : patterns) {
        auto fp = textlib::FnPattern::compile(py::norm(p));
        if (!fp) continue;
        for (const auto& c : cands) {
            if (fp->match(c)) return true;
        }
    }
    // The resolved form too: /bin/rm, \rm, "r"m, command rm, env X=1 rm, variables set on the same line (EXEC-8).
    return command_blocked(cmd, patterns).first == "deny";
}

// ------------------------------------------------------------------ command forms (tools.py)

namespace {

using Vars = std::map<std::string, std::string, std::less<>>;

bool dynamic(std::string_view s) { return rx_search(R"([$`*?\[\]{}<>()])", s); }

// tools._CMD_BRACE on one word: (prefix, alternatives body, suffix) of the leftmost simple brace list.
std::optional<std::array<std::string_view, 3>> brace_list(std::string_view w) {
    for (std::size_t i = 0; i < w.size(); ++i) {
        if (w[i] != '{') continue;
        const std::size_t j = w.find_first_of("{}", i + 1);
        if (j == std::string_view::npos) return std::nullopt;   // no closing brace anywhere after: none further either
        if (w[j] == '}' && w.substr(i + 1, j - i - 1).find(',') != std::string_view::npos)
            return std::array<std::string_view, 3>{w.substr(0, i), w.substr(i + 1, j - i - 1), w.substr(j + 1)};
    }
    return std::nullopt;
}

std::optional<std::vector<std::string>> shell_words(std::string_view seg, const Vars& variables) {
    std::vector<std::string> words;
    std::string cur;
    bool started = false;
    char quote = 0;
    const std::size_t n = seg.size();
    auto flush = [&] {
        if (started) words.push_back(cur);
        cur.clear();
        started = false;
    };
    auto special = [](char c, std::string_view set) { return set.find(c) != std::string_view::npos; };
    std::size_t i = 0;
    while (i < n) {
        const char c = seg[i];
        if (quote == '\'') {
            if (c == '\'') quote = 0;
            else cur += special(c, kSpecial) ? '\0' : c;
            ++i;
            continue;
        }
        if (c == '\\') {
            if (i + 1 >= n) return std::nullopt;
            const char nxt = seg[i + 1];
            if (nxt != '\n') {
                cur += special(nxt, kSpecial) ? '\0' : nxt;
                started = true;
            }
            i += 2;
            continue;
        }
        if (c == '$') {
            // _CMD_VAR: $NAME or ${NAME}
            std::string_view name;
            std::size_t end = i;
            if (i + 1 < n && seg[i + 1] == '{') {
                std::size_t k = i + 2;
                if (k < n && (std::isalpha(static_cast<unsigned char>(seg[k])) != 0 || seg[k] == '_')) {
                    while (k < n && (std::isalnum(static_cast<unsigned char>(seg[k])) != 0 || seg[k] == '_')) ++k;
                    if (k < n && seg[k] == '}') {
                        name = seg.substr(i + 2, k - i - 2);
                        end = k + 1;
                    }
                }
            } else if (i + 1 < n && (std::isalpha(static_cast<unsigned char>(seg[i + 1])) != 0 || seg[i + 1] == '_')) {
                std::size_t k = i + 1;
                while (k < n && (std::isalnum(static_cast<unsigned char>(seg[k])) != 0 || seg[k] == '_')) ++k;
                name = seg.substr(i + 1, k - i - 1);
                end = k;
            }
            if (!name.empty()) {
                if (auto it = variables.find(name); it != variables.end()) {
                    const std::string& value = it->second;
                    if (quote == 0 && value.find_first_of(" \t\n") != std::string::npos) {
                        std::vector<std::string_view> parts;   // re.split(r"[ \t\n]+", value)
                        std::size_t s0 = 0, k = 0;
                        auto ws = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\n'; };
                        while (k < value.size()) {
                            if (ws(value[k])) {
                                parts.emplace_back(std::string_view(value).substr(s0, k - s0));
                                while (k < value.size() && ws(value[k])) ++k;
                                s0 = k;
                            } else {
                                ++k;
                            }
                        }
                        parts.emplace_back(std::string_view(value).substr(s0));
                        cur += parts[0];
                        started = started || !parts[0].empty();
                        for (std::size_t p = 1; p < parts.size(); ++p) {
                            flush();
                            cur += parts[p];
                            started = !parts[p].empty();
                        }
                    } else {
                        cur += value;
                        started = true;
                    }
                    i = end;
                    continue;
                }
            }
            cur += c;
            started = true;
            ++i;
            continue;
        }
        if (quote == '"') {
            if (c == '"') quote = 0;
            else cur += special(c, "*?[]{}<>()") ? '\0' : c;
            ++i;
            continue;
        }
        if (c == '\'' || c == '"') {
            quote = c;
            started = true;
            ++i;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            flush();
            ++i;
            continue;
        }
        cur += c;
        started = true;
        ++i;
    }
    if (quote != 0) return std::nullopt;
    flush();
    std::vector<std::string> out;
    for (const auto& w : words) {   // simple brace lists: {rm,-rf,x} is three words, a{b,c} two
        std::vector<std::string> todo{w}, done;
        while (!todo.empty() && done.size() + todo.size() <= kMaxBraceWords) {
            std::string x = std::move(todo.front());
            todo.erase(todo.begin());
            if (auto m = brace_list(x)) {
                std::vector<std::string> alts;
                for (auto alt : text::split((*m)[1], ',')) alts.push_back(std::string((*m)[0]) + std::string(alt) + std::string((*m)[2]));
                alts.insert(alts.end(), std::make_move_iterator(todo.begin()), std::make_move_iterator(todo.end()));
                todo = std::move(alts);
            } else {
                done.push_back(std::move(x));
            }
        }
        out.insert(out.end(), done.begin(), done.end());
        out.insert(out.end(), todo.begin(), todo.end());
    }
    return out;
}

struct Head {
    std::vector<std::string> words;
    bool xargs = false;
};

std::vector<Head> command_heads(std::vector<std::string> words, int depth = 0) {
    bool wrapped = false, took_option = false, xargs = false;
    std::size_t k = 0;
    while (k < words.size()) {
        const std::string& w = words[k];
        const std::string_view base = basename(w);
        if (assign(w) || in(kShellKeywords, w)) {
            ++k;
        } else if (in(kPrecommands, base)) {
            wrapped = true;
            xargs = xargs || base == "xargs";
            ++k;
        } else if (wrapped && w.starts_with("-") && py::len(w) > 1) {
            took_option = true;
            ++k;
        } else if (wrapped && rx_match(R"(^\d+(\.\d+)?[smhd]?$)", w)) {
            ++k;
        } else {
            break;
        }
    }
    words.erase(words.begin(), words.begin() + static_cast<std::ptrdiff_t>(k));
    std::vector<Head> out;
    if (!words.empty()) out.push_back({words, xargs});
    if (took_option && words.size() > 1 && depth < 4) {   // the first word may have been an option's argument
        for (auto& h : command_heads(std::vector<std::string>(words.begin() + 1, words.end()), depth + 1)) {
            h.xargs = h.xargs || xargs;
            out.push_back(std::move(h));
        }
    }
    return out;
}

std::string without_nul(std::string_view s) { return py::replace(s, std::string_view("\0", 1), ""); }

}   // namespace

Forms command_forms(std::string_view cmd, int depth) {
    Forms out;
    auto parsed = parse_command(cmd);
    std::vector<std::pair<std::string, bool>> work;
    if (parsed) {
        for (auto& s : parsed->segments) work.emplace_back(std::move(s), true);
    }
    // The insides of substitutions, subshells and groups too (they never set unresolved).
    const std::string rough = rough_text(cmd, false);
    for (auto p : split_ops(rough)) {
        if (!py::strip(p).empty()) work.emplace_back(std::string(p), false);
    }
    out.unresolved = !parsed.has_value();
    Vars variables{{"IFS", " "}};
    for (const auto& [seg, counts] : work) {
        auto words = shell_words(seg, variables);
        if (!words) {
            out.unresolved = out.unresolved || counts;
            continue;
        }
        std::size_t k = 0;
        while (k < words->size() && (in(kDeclare, (*words)[k]) || assign((*words)[k]))) {
            const std::string& w = (*words)[k];
            if (const auto eq = w.find('='); eq != std::string::npos) {
                const std::string name = w.substr(0, eq), value = w.substr(eq + 1);
                if (dynamic(value)) variables.erase(name);   // assigned from something we cannot see
                else variables[name] = without_nul(value);
            }
            ++k;
        }
        for (const auto& head : command_heads(*words)) {
            std::string_view word = head.words[0];
            if (word.starts_with("=") && py::len(word) > 1) word.remove_prefix(1);   // zsh: =rm is the path of rm
            std::string_view name_view = basename(word);
            if (name_view.empty() || dynamic(name_view)) {
                out.unresolved = out.unresolved || counts;   // $X, `...`, $(...), a glob: the shell decides
                continue;
            }
            std::vector<std::string> args;
            for (std::size_t a = 1; a < head.words.size(); ++a) args.push_back(without_nul(head.words[a]));
            const std::string name = without_nul(name_view);
            std::vector<std::string> no_opts, skipped;
            for (const auto& a : args) {
                if (!a.starts_with("-")) no_opts.push_back(a);
            }
            bool skip = false;
            for (const auto& a : args) {   // options together with one argument each: git -C . push
                if (skip) skip = false;
                else if (a.starts_with("-") && py::len(a) > 1) skip = a.find('=') == std::string::npos;
                else skipped.push_back(a);
            }
            for (const auto* v : {&args, &no_opts, &skipped}) {
                std::string f = name;
                for (const auto& a : *v) f += " " + a;
                out.forms.insert(f);
                if (head.xargs) out.forms.insert(f + " <arguments>");   // xargs appends what it reads
            }
            if (in(kShellNames, name) && depth < kShellDepth) {   // sh -c 'rm -rf x': the string is a command line
                for (std::size_t j = 1; j < head.words.size(); ++j) {
                    if (rx_full(R"(-[A-Za-z]*c[A-Za-z]*)", head.words[j]) && j + 1 < head.words.size()) {
                        Forms inner = command_forms(without_nul(head.words[j + 1]), depth + 1);
                        out.forms.insert(inner.forms.begin(), inner.forms.end());
                        out.unresolved = out.unresolved || (inner.unresolved && counts);
                        break;
                    }
                }
            }
        }
    }
    out.forms.erase(std::string());
    return out;
}

std::pair<std::string, std::string> command_blocked(std::string_view cmd, const std::vector<std::string>& deny_patterns) {
    std::vector<std::string> pats;
    for (const auto& p : deny_patterns) {
        if (!py::strip(p).empty()) pats.push_back(py::norm(p));
    }
    if (pats.empty()) return {"", ""};
    const Forms f = command_forms(cmd);
    std::vector<textlib::FnPattern> compiled;
    std::vector<std::size_t> index;
    for (std::size_t i = 0; i < pats.size(); ++i) {
        if (auto c = textlib::FnPattern::compile(pats[i])) {
            compiled.push_back(std::move(*c));
            index.push_back(i);
        }
    }
    for (const auto& form : f.forms) {   // sorted, as Python's sorted(forms)
        for (std::size_t i = 0; i < compiled.size(); ++i) {
            if (compiled[i].match(form)) return {"deny", pats[index[i]]};
        }
    }
    return f.unresolved ? std::pair<std::string, std::string>{"unresolved", ""} : std::pair<std::string, std::string>{"", ""};
}

// ------------------------------------------------------------------ folders

namespace {

std::optional<fs::path> resolve_target(std::string_view path, std::string_view cwd) {
    if (path.find('\0') != std::string_view::npos || cwd.find('\0') != std::string_view::npos) return std::nullopt;
    const std::string base = cwd.empty() ? fs::current_path().string() : std::string(cwd);
    return feat_agent::resolve_path(path.empty() ? std::string_view(".") : path, base);
}

std::optional<fs::path> folder_of(std::string_view pattern) {
    const std::string p = feat_agent::expand_user(py::strip(pattern));
    if (p.empty() || p.find('\0') != std::string::npos || !fs::path(p).is_absolute()) return std::nullopt;
    return feat_agent::resolve_path(p, "/");
}

bool contains_path(const fs::path& folder, const fs::path& target) {
    std::string f = folder.lexically_normal().generic_string(), t = target.lexically_normal().generic_string();
#if ASTRALA_WINDOWS
    f = text::to_lower_ascii(f);   // names differ in more than letter case there
    t = text::to_lower_ascii(t);
#endif
    if (t == f) return true;
    if (f.ends_with('/')) return t.size() > f.size() && t.starts_with(f);   // a root: "/", "c:/"
    return t.size() > f.size() && t.starts_with(f) && t[f.size()] == '/';
}

bool inside(const fs::path& target, std::string_view pattern) {
    if (py::strip(pattern) == "*") return true;
    auto folder = folder_of(pattern);
    return folder && contains_path(*folder, target);
}

std::string pattern_of(const Json& r) { return r["pattern"].is_string() ? r["pattern"].str() : std::string(); }

}   // namespace

// ------------------------------------------------------------------ evaluation

Verdict evaluate(const Json& rules, std::string_view tool, const Json& args_in, std::string_view cwd) {
    std::vector<const Json*> denies, allows;
    for (const auto& r : rules.items()) {
        if (!r["tool"].is_string() || r["tool"].str() != tool) continue;
        const std::string_view effect = r["effect"].string_or("");
        if (effect == "deny") denies.push_back(&r);
        else if (effect == "allow") allows.push_back(&r);
    }
    if (denies.empty() && allows.empty()) return {};   // no rule for this tool (or none with a known effect)
    const Json args = args_in.is_object() ? args_in : Json::object();
    if (tool == kCommandTool) {
        const std::string cmd = args["command"].is_string() ? args["command"].str() : std::string();
        for (const auto* r : denies) {
            if (command_denied(cmd, {pattern_of(*r)})) return {"deny", *r};
        }
        if (!allows.empty()) {
            std::vector<std::string> pats;
            for (const auto* r : allows) pats.push_back(pattern_of(*r));
            if (command_allowed(cmd, pats)) return {"allow", *allows[0]};
        }
        return {};
    }
    if (tool == "write_file" || tool == "edit_file") {
        const Json& path = args["path"];
        if (!path.is_string() || path.str().empty()) {
            for (const auto* r : denies) {
                if (py::strip(pattern_of(*r)) == "*") return {"deny", *denies[0]};
            }
            return {};
        }
        auto target = resolve_target(path.str(), cwd);
        if (!target) return denies.empty() ? Verdict{} : Verdict{"deny", *denies[0]};
        for (const auto* r : denies) {
            if (inside(*target, pattern_of(*r))) return {"deny", *r};
        }
        for (const auto* r : allows) {
            if (inside(*target, pattern_of(*r))) return {"allow", *r};
        }
        return {};
    }
    for (const auto* r : denies) {
        if (py::strip(pattern_of(*r)) == "*") return {"deny", *r};
    }
    for (const auto* r : allows) {
        if (py::strip(pattern_of(*r)) == "*") return {"allow", *r};
    }
    return {};
}

Json suggestions(std::string_view tool, const Json& args_in, std::string_view cwd) {
    const Json args = args_in.is_object() ? args_in : Json::object();
    Json out = Json::array();
    auto add = [&](std::string label, std::string pattern) {
        Json rule = Json::object({{"effect", "allow"}, {"tool", std::string(tool)}, {"pattern", std::move(pattern)}});
        for (const auto& s : out.items()) {
            if (s["rule"] == rule) return;
        }
        if (out.size() < kMaxSuggestions) out.push_back(Json::object({{"label", std::move(label)}, {"rule", std::move(rule)}}));
    };
    if (tool == kCommandTool) {
        const Json& cmd = args["command"];
        if (!cmd.is_string() || py::len(cmd.str()) > kMaxSuggestCommandChars) return Json::array();
        auto parsed = parse_command(cmd.str());
        if (!parsed || parsed->unsafe || parsed->segments.size() != 1) return Json::array();
        const std::string seg = py::norm(parsed->segments[0]);
        if (seg.find_first_of("*?[") != std::string::npos) return Json::array();   // a glob character would widen the rule
        add(std::format("Always allow `{}`", seg), seg);
        const auto words = py::split(seg);
        if (!has_wrapper(seg) && !in(kBroad, basename(words[0]))) {
            if (words.size() >= 3) add(std::format("Always allow `{} {} …`", words[0], words[1]), std::format("{} {}*", words[0], words[1]));
            else if (words.size() == 2) add(std::format("Always allow `{} …`", words[0]), std::format("{} *", words[0]));
        }
        return out;
    }
    if (tool == "write_file" || tool == "edit_file") {
        const Json& path = args["path"];
        if (!path.is_string() || path.str().empty()) return Json::array();
        auto target = resolve_target(path.str(), cwd);
        if (!target) return Json::array();
        const fs::path folder = target->parent_path();
        const fs::path home = feat_agent::resolve_path("~", "/");
        std::size_t parts = 0;
        for (const auto& part : folder.relative_path()) parts += part.empty() ? 0 : 1;
        if (folder == home || parts < 2) return Json::array();   // a root or a folder directly in it: too wide
        add(std::format("Always allow writes in `{}`", folder.string()), folder.string());
        return out;
    }
    add(std::format("Always allow `{}`", tool), "*");
    return out;
}

std::optional<std::string> validate(const Json& effect, const Json& tool, const Json& pattern) {
    if (!effect.is_string() || (effect.str() != "allow" && effect.str() != "deny")) return "effect must be allow or deny";
    if (!tool.is_string() || !rx_full(R"([A-Za-z0-9_.\-]{1,200})", tool.str())) return "tool must be a tool name";
    if (!pattern.is_string() || py::strip(pattern.str()).empty() || py::len(pattern.str()) > kMaxPatternChars ||
        pattern.str().find('\n') != std::string::npos)
        return "pattern must be a single line of at most 500 characters";
    const std::string& t = tool.str();
    const bool write = t == "write_file" || t == "edit_file";
    if (write && py::strip(pattern.str()) != "*" && !folder_of(pattern.str()))
        return "for file tools the pattern is an absolute folder (or ~/folder), or *";
    if (!write && t != kCommandTool && py::strip(pattern.str()) != "*") return "for this tool the pattern must be *";
    return std::nullopt;
}

// ------------------------------------------------------------------ audit helpers

Json redact(const Json& value, int depth) {
    if (depth > kRedactDepth) return Json("…");
    if (value.is_object()) {
        Json out = Json::object();
        for (const auto& [k, v] : value.members()) {
            static const auto secret_key = Regex::compile("key|token|secret|password|passwd|authorization",
                                                          textlib::RegexOptions{.flags = textlib::kIgnoreCase,
                                                                                .allow_char_lookaround = false});
            const bool secret = !secret_key || secret_key->contains(k).value_or(true);   // fail closed
            out.set(k, secret ? Json("[redacted]") : redact(v, depth + 1));
        }
        return out;
    }
    if (value.is_array()) {
        Json out = Json::array();
        for (const auto& v : value.items()) out.push_back(redact(v, depth + 1));
        return out;
    }
    return value;
}

std::string summarize_args(const Json& args, std::size_t limit) {
    const std::string text = py::dumps(redact(args));
    if (py::len(text) <= limit) return text;
    return std::string(py::prefix(text, limit == 0 ? 0 : limit - 1)) + "…";
}

// ------------------------------------------------------------------ storage

Result<Json> rules_for(db::Database& db, std::string_view user) {
    auto rows = db.query("SELECT id, user_id, effect, tool, pattern, created FROM permission_rules WHERE user_id IN (?, '*')",
                         {db::Value(user.empty() ? std::string("owner") : std::string(user))});
    if (!rows) return std::unexpected(rows.error());
    return db::to_json(std::span<const db::Row>(*rows), db::BlobPolicy::null);
}

Result<std::int64_t> add_rule(db::Database& db, std::string_view user, std::string_view effect, std::string_view tool,
                              std::string_view pattern, double now) {
    auto row = db.one("SELECT id FROM permission_rules WHERE user_id=? AND effect=? AND tool=? AND pattern=?",
                      {db::Value(std::string(user)), db::Value(std::string(effect)), db::Value(std::string(tool)),
                       db::Value(std::string(pattern))});
    if (!row) return std::unexpected(row.error());
    if (*row) return (*row)->int_or("id", 0);
    return db.insert("permission_rules", {{"user_id", db::Value(std::string(user))}, {"effect", db::Value(std::string(effect))},
                                          {"tool", db::Value(std::string(tool))}, {"pattern", db::Value(std::string(pattern))},
                                          {"created", db::Value(now)}});
}

// ------------------------------------------------------------------ the service

std::string RulesService::evaluate(std::string_view user, std::string_view tool, const Json& args, std::string_view cwd) {
    auto rs = rules_for(svc_->db(), user);
    if (!rs) return std::string();   // Python: an unreadable rule table means no rule (the approval card still asks)
    return rules::evaluate(*rs, tool, args, cwd).effect;
}

Json RulesService::suggestions(std::string_view tool, const Json& args, std::string_view cwd) {
    return rules::suggestions(tool, args, cwd);
}

Status RulesService::add_rule(std::string_view user, std::string_view effect, std::string_view tool, std::string_view pattern) {
    if (auto err = validate(Json(effect), Json(tool), Json(pattern))) return fail("invalid", *err, 400);
    auto r = rules::add_rule(svc_->db(), user.empty() ? std::string_view("owner") : user, effect, tool, py::strip(pattern),
                             svc_->clock().now());
    if (!r) return std::unexpected(r.error());
    return {};
}

std::pair<std::string, std::string> RulesService::command_verdict(std::string_view user, std::string_view command) {
    auto rs = rules_for(svc_->db(), user);
    if (!rs) return {"", ""};   // tools._deny_patterns: an exception gives no patterns
    std::vector<std::string> pats;
    for (const auto& r : rs->items()) {
        if (r["tool"].string_or("") == kCommandTool && r["effect"].string_or("") == "deny") pats.push_back(pattern_of(r));
    }
    return command_blocked(command, pats);
}

}   // namespace astrala::feat_studiotest::rules
