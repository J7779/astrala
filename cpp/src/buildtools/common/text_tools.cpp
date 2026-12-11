// Port of tools/route_table.py (PUBLIC_NOTES, collect() columns, render(), the --write/--check splice) and
// tools/make_shell_template.py.
#include "text_tools.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <tuple>

#include "astrala/textlib/regex.hpp"

namespace astrala::buildtools {
namespace {

struct PublicNote {
    std::string_view pattern, who, csrf, limit;
};

// route_table.py PUBLIC_NOTES, in order (first match wins).
constexpr std::array<PublicNote, 20> kPublicNotes{{
    {R"(^/(healthz|readyz|favicon\.ico|robots\.txt)$)", "anyone", "-", "-"},
    {R"(^/static/)", "anyone (static files)", "-", "-"},
    {R"(^/sw\.js$)", "anyone (service worker script: caches static shell files only)", "-", "-"},
    {R"(^/lock$)", "anyone (local mode: the app-lock page; unlocking needs the passphrase)", "-", "per address"},
    {R"(^/icons/)", "anyone (random ids, raster images only)", "-", "-"},
    {R"(^/login$)", "anyone", "-", "-"},
    {R"(^/auth/(login|register)$)", "anyone", "form token (double submit) + Origin", "per address + per account lockout"},
    {R"(^/auth/invite/)", "holder of a one-time invitation link", "form token + Origin", "per address"},
    {R"(^/auth/reset/)", "holder of a one-time reset link", "form token + Origin", "per address"},
    {R"(^/auth/oidc/[^/]+/callback$)", "identity provider redirect", "state + nonce + PKCE, bound to the browser by cookie", "per address"},
    {R"(^/auth/oidc/)", "anyone", "-", "per address"},
    {R"(^/auth/)", "signed-in session (checked in the handler)", "X-CSRF-Token + Origin (handler)", "per address where a secret is checked"},
    {R"(^/a/)", "anyone with the address of a published agent", "no cookie: signed bootstrap token", "per key + per address"},
    {R"(^/embed/)", "anyone; framing limited to the key's origins", "no cookie", "per key + per address"},
    {R"(^/api/pub/)", "web key of a published agent (or visitor session)", "no cookie: key in header", "per key rate, quota, per-address failures"},
    {R"(^/v1/)", "personal API key, web key, or session", "X-CSRF-Token for sessions; keys carry no ambient credential", "per key rate + token quota; account quota"},
    {R"(^/canvas/katex\.css$)", "anyone (static stylesheet for the sandboxed preview frame)", "-", "-"},
    {R"(^/ollama/?$)", "anyone (fixed banner text)", "-", "-"},
    {R"(^/ollama/)", "personal API key or session", "X-CSRF-Token for sessions", "per key rate + token quota; account quota"},
    {R"(^$)", "", "", ""},   // sentinel, never matches a probe (probes start with '/')
}};

bool search(std::string_view pattern, std::string_view text) {
    auto re = textlib::Regex::compile(pattern);
    if (!re) return false;
    auto m = re->search(text);
    return m && m->has_value();
}

// re.sub(r"\{[^}]+\}", "x", path.replace("/*", "/x"))
std::string probe_of(std::string_view path) {
    std::string p;
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (path[i] == '/' && i + 1 < path.size() && path[i + 1] == '*') {
            p += "/x";
            ++i;
        } else {
            p += path[i];
        }
    }
    std::string out;
    for (std::size_t i = 0; i < p.size(); ++i) {
        if (p[i] == '{') {
            const auto close = p.find('}', i + 1);
            if (close != std::string::npos && close > i + 1) {
                out += 'x';
                i = close;
                continue;
            }
        }
        out += p[i];
    }
    return out;
}

void replace_all(std::string& s, std::string_view from, std::string_view to) {
    std::size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

}   // namespace

Result<RouteRows> route_rows(const Json& server_rows) {
    if (!server_rows.is_array()) return fail("invalid", "the server's route list is not a JSON array");
    if (server_rows.size() > kMaxRouteRows) return fail("invalid", "too many routes");
    RouteRows out;
    for (const Json& r : server_rows.items()) {
        if (!r.is_object() || !r["path"].is_string() || !r["method"].is_string() || !r["role"].is_string()) {
            return fail("invalid", "a route row lacks path, method or role");
        }
        RouteRow row{r["path"].str(), r["method"].str(), r["role"].str(), true, {}, {}, {}};
        if (r.contains("explicit")) row.explicit_rule = r["explicit"].bool_or(false);
        else out.explicit_known = false;
        const std::string probe = probe_of(row.path);
        const bool unsafe = row.method != "GET" && row.method != "HEAD" && row.method != "OPTIONS";
        row.who = row.role;
        row.csrf = unsafe ? "X-CSRF-Token + Origin" : "-";
        row.limit = "account quotas where it generates";
        if (row.role == "public") {
            bool found = false;
            for (const auto& n : kPublicNotes) {
                if (n.who.empty()) break;
                if (search(n.pattern, probe)) {
                    row.who = n.who;
                    row.csrf = unsafe ? std::string(n.csrf) : "-";
                    row.limit = n.limit;
                    found = true;
                    break;
                }
            }
            if (!found) {
                row.who = "UNDOCUMENTED PUBLIC ROUTE";
                row.csrf = "?";
                row.limit = "?";
            }
        } else {
            if (row.role == "user") row.who = "any signed-in account";
            else if (row.role == "builder") row.who = "builder or admin";
            else if (row.role == "admin") row.who = "admin only";
            else return fail("invalid", std::format("unknown role {}", row.role));
            if (!search(R"(^/api/(chat|compact)$|^/api/(compare|media|kb)/)", probe)) row.limit = "-";
        }
        out.rows.push_back(std::move(row));
    }
    std::ranges::stable_sort(out.rows, [](const RouteRow& a, const RouteRow& b) {
        return std::tie(a.path, a.method) < std::tie(b.path, b.method);
    });
    return out;
}

std::string render_route_table(const std::vector<RouteRow>& rows) {
    std::string out =
        "| Method | Path | Minimum role (server mode) | Who / how authenticated | CSRF (unsafe methods) | Rate limit / quota |\n"
        "| --- | --- | --- | --- | --- | --- |";
    std::size_t pub = 0, user = 0, builder = 0, admin = 0, unclassified = 0;
    for (const auto& r : rows) {
        out += std::format("\n| {} | `{}` | {}{} | {} | {} | {} |", r.method, r.path, r.role,
                           r.explicit_rule ? "" : " (DEFAULT - not classified)", r.who, r.csrf, r.limit);
        pub += r.role == "public";
        user += r.role == "user";
        builder += r.role == "builder";
        admin += r.role == "admin";
        unclassified += !r.explicit_rule;
    }
    out += "\n\n";
    out += std::format("{} route/method pairs: {} public, {} user, {} builder, {} admin; {} without an explicit rule. "
                       "Local mode: every route is the single owner's (loopback only, Host and Origin checked; with "
                       "`--host` a shared access token).",
                       rows.size(), pub, user, builder, admin, unclassified);
    return out;
}

Result<std::string> replace_route_table(std::string_view doc, std::string_view table) {
    const auto b = doc.find(kRouteTableBegin);
    const auto e = doc.find(kRouteTableEnd);
    if (b == std::string_view::npos || e == std::string_view::npos) return fail("invalid", "docs/SECURITY.md has no route-table markers");
    const auto b_end = doc.find("-->", b);
    if (b_end == std::string_view::npos || b_end + 3 > e) return fail("invalid", "docs/SECURITY.md has no route-table markers");
    std::string out(doc.substr(0, b_end + 3));
    out += "\n";
    out += table;
    out += "\n";
    out += doc.substr(e);
    return out;
}

Result<std::string> make_shell_template(std::string_view index_html) {
    if (index_html.find("{{") != std::string_view::npos || index_html.find("{%") != std::string_view::npos) {
        return fail("invalid", "index.html must not contain template syntax");
    }
    std::string out(index_html);
    replace_all(out, "<title>Astrala</title>", "<title>{{ app_name }}</title>");
    constexpr std::string_view boot = R"(<script src="/static/js/boot.js"></script>)";
    if (out.find(boot) == std::string::npos) return fail("invalid", "index.html has no boot.js script tag");
    replace_all(out, boot,
                "<script type=\"application/json\" id=\"bootstrap\" nonce=\"{{ nonce }}\">{{ bootstrap|tojson }}</script>\n"
                "<script nonce=\"{{ nonce }}\" src=\"/static/js/boot.js\"></script>");
    replace_all(out, R"(<script type="module" src=)", R"(<script type="module" nonce="{{ nonce }}" src=)");
    return "{# Generated by tools/make_shell_template.py from static/index.html. Edit that file, then regenerate. #}\n" + out;
}

std::size_t code_points(std::string_view utf8) noexcept {
    return static_cast<std::size_t>(std::ranges::count_if(utf8, [](char c) {
        return (static_cast<unsigned char>(c) & 0xC0u) != 0x80u;
    }));
}

}   // namespace astrala::buildtools
