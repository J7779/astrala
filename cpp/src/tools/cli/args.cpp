// argparse behaviour of tools/astrala_cli.py's parser(): long options with unique-prefix abbreviations (except
// --key-file, which must be spelled out), --opt=value, short flags -h/-q (also clustered), "--" ends options,
// negative numbers and words with spaces are positionals, positionals may be intermixed with options.
#include "args.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <string_view>

#include "astrala/clitools/common.hpp"

namespace astrala::clitools::cli {

namespace {

constexpr double kMaxTimeoutSeconds = 86'400;
constexpr std::size_t kMaxEchoedOption = 40;

enum class Id { help, url, key_file, timeout, output_format, json, quiet, model, agent, cwd, mode, max_turns, no_tools,
                allow, session, detach, limit };

struct Opt {
    std::string_view name;
    Id id;
    bool takes_value;
    bool exact_only;   // no abbreviation (a mistyped "--key ak_..." must not be taken for --key-file)
};

constexpr std::array kOptions{
    Opt{"--help", Id::help, false, false},          Opt{"--url", Id::url, true, false},
    Opt{"--key-file", Id::key_file, true, true},    Opt{"--timeout", Id::timeout, true, false},
    Opt{"--output-format", Id::output_format, true, false}, Opt{"--json", Id::json, false, false},
    Opt{"--quiet", Id::quiet, false, false},        Opt{"--model", Id::model, true, false},
    Opt{"--agent", Id::agent, true, false},         Opt{"--cwd", Id::cwd, true, false},
    Opt{"--mode", Id::mode, true, false},           Opt{"--max-turns", Id::max_turns, true, false},
    Opt{"--no-tools", Id::no_tools, false, false},  Opt{"--allow", Id::allow, true, false},
    Opt{"--session", Id::session, true, false},     Opt{"--detach", Id::detach, false, false},
    Opt{"--limit", Id::limit, true, false},
};

bool is_negative_number(std::string_view a) {
    // argparse: '^-\d+$|^-\d*\.\d+$'
    if (a.size() < 2 || a[0] != '-') return false;
    const std::string_view r = a.substr(1);
    const auto dot = r.find('.');
    auto digits = [](std::string_view s) {
        for (const char c : s)
            if (c < '0' || c > '9') return false;
        return true;
    };
    if (dot == std::string_view::npos) return digits(r);
    return digits(r.substr(0, dot)) && dot + 1 < r.size() && digits(r.substr(dot + 1));
}

// A word that argparse treats as a positional even though it starts with '-'.
bool positional_like(std::string_view a) {
    return a.size() < 2 || a[0] != '-' || is_negative_number(a) ||
           (a.find(' ') != std::string_view::npos && a.find('=') == std::string_view::npos);
}

std::string echo_option(std::string_view a) {
    const auto eq = a.find('=');
    if (eq != std::string_view::npos) a = a.substr(0, eq);
    return terminal_safe(first_code_points(a, kMaxEchoedOption));
}

std::string display(const Opt& o) {
    if (o.id == Id::help) return "-h/--help";
    if (o.id == Id::quiet) return "-q/--quiet";
    return std::string(o.name);
}

std::string strip_underscores(std::string_view s, bool& ok) {
    // Python int()/float(): single underscores only between digits.
    std::string out;
    ok = true;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '_') {
            const bool between = i > 0 && i + 1 < s.size() && std::isdigit(static_cast<unsigned char>(s[i - 1])) != 0 &&
                                 std::isdigit(static_cast<unsigned char>(s[i + 1])) != 0;
            if (!between) ok = false;
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string_view ascii_strip(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || (s.front() >= '\t' && s.front() <= '\r'))) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || (s.back() >= '\t' && s.back() <= '\r'))) s.remove_suffix(1);
    return s;
}

// Python int(text) for decimal text; values beyond long long saturate (only range checks follow).
std::optional<long long> parse_int(std::string_view text) {
    bool ok = true;
    const std::string s = strip_underscores(ascii_strip(text), ok);
    if (!ok || s.empty()) return std::nullopt;
    std::size_t i = 0;
    bool neg = false;
    if (s[0] == '+' || s[0] == '-') {
        neg = s[0] == '-';
        i = 1;
    }
    if (i >= s.size()) return std::nullopt;
    unsigned long long v = 0;
    bool big = false;
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return std::nullopt;
        const auto d = static_cast<unsigned long long>(s[i] - '0');
        if (v > (9'000'000'000'000'000'000ULL - d) / 10) big = true;
        else v = v * 10 + d;
    }
    if (big) return neg ? -9'000'000'000'000'000'000LL : 9'000'000'000'000'000'000LL;
    const auto sv = static_cast<long long>(v);
    return neg ? -sv : sv;
}

std::optional<double> parse_float(std::string_view text) {
    bool ok = true;
    std::string s = strip_underscores(ascii_strip(text), ok);
    if (!ok || s.empty()) return std::nullopt;
    std::string_view body = s;
    bool neg = false;
    if (body[0] == '+' || body[0] == '-') {
        neg = body[0] == '-';
        body.remove_prefix(1);
    }
    std::string lower;
    for (const char c : body) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (lower == "inf" || lower == "infinity") return neg ? -HUGE_VAL : HUGE_VAL;
    if (lower == "nan") return std::nan("");
    double v = 0;
    const auto [p, ec] = std::from_chars(body.data(), body.data() + body.size(), v);
    if (ec != std::errc() || p != body.data() + body.size()) return std::nullopt;
    return neg ? -v : v;
}

std::expected<void, std::string> apply(Args& a, const Opt& o, std::optional<std::string_view> value) {
    const std::string v = value ? std::string(*value) : std::string();
    switch (o.id) {
        case Id::help: a.help = true; break;
        case Id::url: a.url = v; break;
        case Id::key_file: a.key_file = v; break;
        case Id::timeout: {
            const auto f = parse_float(v);
            if (!f) return std::unexpected(std::format("argument --timeout: invalid float value: '{}'", terminal_safe(v)));
            if (!(*f > 0)) return std::unexpected(std::string("argument --timeout: must be a positive number of seconds"));
            a.timeout = std::min(*f, kMaxTimeoutSeconds);
            break;
        }
        case Id::output_format:
            if (v != "text" && v != "json" && v != "stream-json")
                return std::unexpected(std::format("argument --output-format: invalid choice: '{}' (choose from text, json, stream-json)",
                                                   terminal_safe(v)));
            a.output_format = v;
            break;
        case Id::json: a.output_format = "json"; break;
        case Id::quiet: a.quiet = true; break;
        case Id::model: a.model = v; break;
        case Id::agent: a.agent = v; break;
        case Id::cwd: a.cwd = v; break;
        case Id::mode:
            if (v != "plan" && v != "ask" && v != "auto")
                return std::unexpected(std::format("argument --mode: invalid choice: '{}' (choose from plan, ask, auto)", terminal_safe(v)));
            a.mode = v;
            break;
        case Id::max_turns: {
            const auto n = parse_int(v);
            if (!n) return std::unexpected(std::format("argument --max-turns: invalid int value: '{}'", terminal_safe(v)));
            a.max_turns = *n;
            break;
        }
        case Id::no_tools: a.no_tools = true; break;
        case Id::allow: a.allow = v; break;
        case Id::session: a.session = v; break;
        case Id::detach: a.detach = true; break;
        case Id::limit: {
            const auto n = parse_int(v);
            if (!n) return std::unexpected(std::format("argument --limit: invalid int value: '{}'", terminal_safe(v)));
            a.limit = *n;
            break;
        }
    }
    return {};
}

}   // namespace

std::string usage_text() {
    return "usage: astrala-cli [-h] [--url URL] [--key-file KEY_FILE] [--timeout TIMEOUT]\n"
           "                   [--output-format {text,json,stream-json}] [--json] [-q]\n"
           "                   [--model MODEL] [--agent AGENT] [--cwd CWD]\n"
           "                   [--mode {plan,ask,auto}] [--max-turns MAX_TURNS]\n"
           "                   [--no-tools] [--allow ALLOW] [--session SESSION]\n"
           "                   [--detach] [--limit LIMIT]\n"
           "                   [prompt ...]\n";
}

std::expected<Args, std::string> parse_args(std::span<const std::string> argv) {
    Args a;
    std::vector<std::string> unknown;
    bool only_positionals = false;
    for (std::size_t i = 0; i < argv.size(); ++i) {
        const std::string_view arg = argv[i];
        if (only_positionals || positional_like(arg)) {
            a.prompt.emplace_back(arg);
            continue;
        }
        if (arg == "--") {
            only_positionals = true;
            continue;
        }
        if (arg.starts_with("--")) {
            const auto eq = arg.find('=');
            const std::string_view name = arg.substr(0, eq);
            std::optional<std::string_view> inline_value;
            if (eq != std::string_view::npos) inline_value = arg.substr(eq + 1);
            const Opt* match = nullptr;
            std::vector<const Opt*> prefixed;
            for (const auto& o : kOptions) {
                if (o.name == name) {
                    match = &o;
                    break;
                }
                if (!o.exact_only && o.name.starts_with(name)) prefixed.push_back(&o);
            }
            if (match == nullptr && prefixed.size() > 1) {
                std::string names;
                for (const auto* o : prefixed) names += (names.empty() ? "" : ", ") + std::string(o->name);
                return std::unexpected(std::format("ambiguous option: {} could match {}", echo_option(name), names));
            }
            if (match == nullptr && prefixed.size() == 1) match = prefixed.front();
            if (match == nullptr) {
                unknown.push_back(echo_option(arg));
                continue;
            }
            if (!match->takes_value) {
                if (inline_value)
                    return std::unexpected(std::format("argument {}: ignored explicit argument '{}'", display(*match),
                                                       terminal_safe(*inline_value)));
                if (auto r = apply(a, *match, std::nullopt); !r) return std::unexpected(r.error());
                if (a.help) return a;
                continue;
            }
            if (!inline_value) {
                if (i + 1 >= argv.size() || !positional_like(argv[i + 1]) || argv[i + 1] == "--")
                    return std::unexpected(std::format("argument {}: expected one argument", display(*match)));
                inline_value = argv[++i];
            }
            if (auto r = apply(a, *match, inline_value); !r) return std::unexpected(r.error());
            continue;
        }
        // short options: -h, -q, clustered (-qh)
        for (std::size_t k = 1; k < arg.size(); ++k) {
            const char c = arg[k];
            const Opt* o = c == 'h' ? &kOptions[0] : c == 'q' ? &kOptions[6] : nullptr;
            if (o == nullptr) {
                if (k == 1) unknown.push_back(echo_option(arg));
                else return std::unexpected(std::format("argument {}: ignored explicit argument '{}'",
                                                        display(arg[k - 1] == 'h' ? kOptions[0] : kOptions[6]),
                                                        terminal_safe(arg.substr(k))));
                break;
            }
            if (auto r = apply(a, *o, std::nullopt); !r) return std::unexpected(r.error());
            if (a.help) return a;
        }
    }
    if (!unknown.empty()) {
        std::string list;
        for (const auto& u : unknown) list += (list.empty() ? "" : " ") + u;
        return std::unexpected("unrecognized arguments: " + list);
    }
    return a;
}

}   // namespace astrala::clitools::cli
