// Custom tool contract checks. Python matched: astrala/customtools.py validate (`^def\s+run\s*\(` rule, replaced by
// the JavaScript form) and the refusal of stored Python tools (new).
#include "astrala/helperkit/customtool.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <string>

namespace astrala::helperkit::customtool {

namespace {

bool ident_start(char c) noexcept { return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_'; }
bool ident_char(char c) noexcept { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }
bool space(char c) noexcept { return c == ' ' || c == '\t'; }

std::string_view skip_space(std::string_view s) noexcept {
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    return s;
}
bool take_word(std::string_view& s, std::string_view w) noexcept {
    if (!s.starts_with(w)) return false;
    if (s.size() > w.size() && ident_char(s[w.size()])) return false;
    s.remove_prefix(w.size());
    return true;
}
std::string_view take_ident(std::string_view& s) noexcept {
    std::size_t n = 0;
    if (s.empty() || !ident_start(s.front())) return {};
    while (n < s.size() && ident_char(s[n])) ++n;
    auto id = s.substr(0, n);
    s.remove_prefix(n);
    return id;
}
// A dotted module name: ident(.ident)*
bool take_module(std::string_view& s) noexcept {
    if (take_ident(s).empty()) return false;
    while (!s.empty() && s.front() == '.') {
        s.remove_prefix(1);
        if (take_ident(s).empty()) return false;
    }
    return true;
}
std::string_view rstrip(std::string_view s) noexcept {
    while (!s.empty() && (space(s.back()) || s.back() == '\r')) s.remove_suffix(1);
    return s;
}
std::string_view drop_comment(std::string_view s) noexcept {
    const auto h = s.find('#');
    return h == std::string_view::npos ? s : s.substr(0, h);
}

bool python_line(std::string_view line) noexcept {
    std::string_view s = skip_space(line);
    // def name(...):      (a JavaScript script never has `def` followed by a call and a trailing colon)
    if (std::string_view t = s; take_word(t, "def")) {
        t = skip_space(t);
        if (take_ident(t).empty()) return false;
        t = skip_space(t);
        if (t.empty() || t.front() != '(') return false;
        const std::string_view rest = rstrip(drop_comment(t));
        return !rest.empty() && rest.back() == ':';
    }
    // from a.b import c
    if (std::string_view t = s; take_word(t, "from")) {
        t = skip_space(t);
        if (!take_module(t)) return false;
        t = skip_space(t);
        return take_word(t, "import");
    }
    // import a.b [as c][, d]      (JavaScript imports always name a quoted module or use braces / `*`)
    if (std::string_view t = s; take_word(t, "import")) {
        t = skip_space(t);
        if (!take_module(t)) return false;
        const std::string_view rest = rstrip(drop_comment(t));
        return std::ranges::none_of(rest, [](char c) { return c == '\'' || c == '"' || c == '`' || c == '{' || c == ';' || c == '('; });
    }
    return false;
}

}   // namespace

bool looks_like_python(std::string_view code) noexcept {
    while (!code.empty()) {
        const auto nl = code.find('\n');
        if (python_line(code.substr(0, nl))) return true;
        if (nl == std::string_view::npos) break;
        code.remove_prefix(nl + 1);
    }
    return false;
}

bool defines_run(std::string_view code) noexcept {
    while (!code.empty()) {
        const auto nl = code.find('\n');
        std::string_view s = skip_space(code.substr(0, nl));
        if (std::string_view t = s; take_word(t, "async")) s = skip_space(t);
        if (std::string_view t = s; take_word(t, "function")) {
            t = skip_space(t);
            if (take_word(t, "run") && skip_space(t).starts_with("(")) return true;
        }
        for (std::string_view kw : {"const", "let", "var"}) {
            if (std::string_view t = s; take_word(t, kw)) {
                t = skip_space(t);
                if (take_word(t, "run") && skip_space(t).starts_with("=")) return true;
            }
        }
        if (nl == std::string_view::npos) break;
        code.remove_prefix(nl + 1);
    }
    return false;
}

Result<Json> validate_http_request(const Json& data) {
    if (!data.is_object()) return fail("invalid", "http.request needs an object {method, url, headers, body}.");
    const Json& url = data["url"];
    if (!url.is_string() || url.str().empty()) return fail("invalid", "http.request needs a url.");
    if (url.str().size() > kMaxUrlBytes) return fail("invalid", "The url is too long.");
    std::string method = data["method"].is_null() ? std::string("GET") : std::string(data["method"].string_or(""));
    std::ranges::transform(method, method.begin(), [](char c) { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); });
    if (std::ranges::find(kHttpMethods, std::string_view(method)) == std::end(kHttpMethods))
        return fail("invalid", "Only GET, HEAD and POST requests are allowed.");
    Json headers = Json::array();
    const Json& h = data["headers"];
    if (!h.is_null()) {
        if (!h.is_object()) return fail("invalid", "http.request headers must be an object of strings.");
        if (h.size() > kMaxHttpHeaders) return fail("invalid", "Too many request headers.");
        for (const auto& [k, v] : h.members()) {
            if (!v.is_string()) return fail("invalid", "http.request headers must be an object of strings.");
            if (k.size() + v.str().size() > kMaxHeaderBytes) return fail("invalid", "A request header is too long.");
            if (k.empty() || !std::ranges::all_of(k, [](char c) {
                    return std::isalnum(static_cast<unsigned char>(c)) != 0 || std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
                }))
                return fail("invalid", "A request header name is not valid.");
            if (std::ranges::any_of(v.str(), [](char c) { return c == '\r' || c == '\n' || c == '\0'; }))
                return fail("invalid", "A request header value is not valid.");
            std::string lower(k);
            std::ranges::transform(lower, lower.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
            for (std::string_view banned : {"host", "content-length", "transfer-encoding", "connection", "cookie", "upgrade"})
                if (lower == banned) return fail("invalid", std::format("The {} header cannot be set by a tool.", k));
            headers.push_back(Json(Json::Array{Json(k), v}));
        }
    }
    const Json& body = data["body"];
    if (!body.is_null() && !body.is_string()) return fail("invalid", "http.request body must be a string.");
    if (body.is_string() && body.str().size() > kMaxRequestBody) return fail("invalid", "The request body is larger than 256 KiB.");
    if (body.is_string() && !body.str().empty() && method != "POST") return fail("invalid", "Only a POST request may carry a body.");
    long long timeout = kDefaultHttpTimeout.count();
    if (const Json& t = data["timeout_ms"]; t.is_number()) {
        const double d = t.double_or(0);
        if (!(d >= 1)) return fail("invalid", "timeout_ms must be a positive number.");
        timeout = d > static_cast<double>(kMaxHttpTimeout.count()) ? kMaxHttpTimeout.count() : static_cast<long long>(d);
    } else if (!t.is_null()) {
        return fail("invalid", "timeout_ms must be a positive number.");
    }
    return Json::object({{"method", method}, {"url", url}, {"headers", std::move(headers)},
                         {"body", body.is_string() ? body : Json("")}, {"timeout_ms", timeout}});
}

}   // namespace astrala::helperkit::customtool
