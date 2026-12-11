// Connections, actions, request building, extraction. Python reference: astrala/actions.py (check_base_url,
// clean_connection, connection_refs, public_connection, clean_params, clean_action, parse_path, extract, _scalar,
// coerce_args, build_request, _origin) and the ID_RE of astrala/features/actions.py.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <set>
#include <span>

#include "astrala/base/encoding.hpp"
#include "astrala/db/value.hpp"
#include "astrala/netclient/address.hpp"
#include "astrala/netclient/url.hpp"
#include "common.hpp"
#include "engine.hpp"

namespace astrala::feat_actions {

Error action_error(std::string message) { return Error{"action", std::move(message), 400}; }

// ------------------------------------------------------------------------------------------------ Python helpers

namespace {
std::string py_str_repr(std::string_view s) {
    const bool has_sq = s.find('\'') != std::string_view::npos, has_dq = s.find('"') != std::string_view::npos;
    const char q = (has_sq && !has_dq) ? '"' : '\'';
    std::string out(1, q);
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == static_cast<unsigned char>(q) || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20 || c == 0x7F) {
            out += std::format("\\x{:02x}", c);
        } else if (c >= 0x80) {
            auto cp = text::decode_utf8(s, i);
            if (!cp) {
                out += std::format("\\x{:02x}", c);
                ++i;
                continue;
            }
            const char32_t v = cp->value;
            if (v < 0xA0) out += std::format("\\x{:02x}", static_cast<std::uint32_t>(v));
            else out.append(s.substr(i, cp->length));
            i += cp->length;
            continue;
        } else {
            out += static_cast<char>(c);
        }
        ++i;
    }
    out += q;
    return out;
}
}   // namespace

std::string py_repr(const Json& v) {
    switch (v.kind()) {
        case Json::Kind::null: return "None";
        case Json::Kind::boolean: return v.bool_or(false) ? "True" : "False";
        case Json::Kind::integer: return std::to_string(v.int_or(0));
        case Json::Kind::real: return python_float_repr(v.double_or(0), false);
        case Json::Kind::string: return py_str_repr(v.str());
        case Json::Kind::array: {
            std::string out = "[";
            bool first = true;
            for (const auto& x : v.items()) {
                if (!first) out += ", ";
                first = false;
                out += py_repr(x);
            }
            return out + "]";
        }
        case Json::Kind::object: {
            std::string out = "{";
            bool first = true;
            for (const auto& [k, x] : v.members()) {
                if (!first) out += ", ";
                first = false;
                out += py_str_repr(k) + ": " + py_repr(x);
            }
            return out + "}";
        }
    }
    return "None";
}

std::string py_str(const Json& v) { return v.is_string() ? v.str() : py_repr(v); }
std::string py_str_or_empty(const Json& v) { return v.truthy() ? py_str(v) : std::string(); }

std::string json_key(const Json& v) {
    if (v.is_string()) return v.str();
    if (v.is_null()) return "null";
    if (v.is_bool()) return v.bool_or(false) ? "true" : "false";
    if (v.is_number()) return python_json_dumps(v);
    return py_repr(v);
}

bool py_equal(const Json& a, const Json& b) noexcept {
    auto num = [](const Json& x, double& out) {
        if (x.is_bool()) {
            out = x.bool_or(false) ? 1 : 0;
            return true;
        }
        if (x.is_number()) {
            out = x.double_or(0);
            return true;
        }
        return false;
    };
    double x = 0, y = 0;
    if (num(a, x) && num(b, y)) {
        if (a.is_int() && b.is_int()) return a.int_or(0) == b.int_or(0);
        return x == y;
    }
    return a == b;
}

Json row_json(const db::Row& row) {
    Json out = Json::object();
    const auto names = row.names();
    const auto values = row.values();
    for (std::size_t i = 0; i < names.size() && i < values.size(); ++i) {
        const db::Value& v = values[i];
        Json j;
        if (auto t = v.as_text()) j = Json(*t);
        else if (v.is_null() || v.as_blob() != nullptr) j = Json();
        else if (v.type() == db::Type::integer) j = Json(static_cast<long long>(v.as_int().value_or(0)));
        else if (auto d = v.as_double()) j = Json(*d);
        out.set(names[i], std::move(j));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ validators

bool valid_action_name(std::string_view s) noexcept {
    if (s.empty() || s.size() > 48 || !(s[0] >= 'a' && s[0] <= 'z')) return false;
    return std::ranges::all_of(s, [](char c) { return (c >= 'a' && c <= 'z') || ascii_digit(c) || c == '_'; });
}
bool valid_header_name(std::string_view s) noexcept {
    if (s.empty() || s.size() > 64) return false;
    constexpr std::string_view extra = "!#$%&'*+.^_`|~-";
    return std::ranges::all_of(s, [&](char c) { return ascii_alnum(c) || extra.find(c) != std::string_view::npos; });
}
bool valid_param_name(std::string_view s) noexcept {
    if (s.empty() || s.size() > 64 || !(ascii_alpha(s[0]) || s[0] == '_')) return false;
    return std::ranges::all_of(s.substr(1), [](char c) { return ascii_alnum(c) || c == '_' || c == '.' || c == '-'; });
}
bool forbidden_header(std::string_view lower) noexcept {
    static constexpr std::string_view k[] = {"host", "content-length", "transfer-encoding", "connection", "proxy-authorization",
                                             "te", "upgrade", "keep-alive", "proxy-connection", "accept-encoding"};
    return std::ranges::find(k, lower) != std::end(k);
}
bool valid_id(std::string_view s) noexcept {
    if (s.empty() || s.size() > 64) return false;
    return std::ranges::all_of(s, [](char c) { return ascii_alnum(c) || c == '_' || c == '-'; });
}

// ------------------------------------------------------------------------------------------------ connections

Result<UrlOrigin> url_origin(std::string_view url) {
    auto u = encoding::parse_url(url);
    if (!u) return std::unexpected(action_error("bad host"));
    UrlOrigin o;
    o.scheme = to_lower_ascii(u->scheme);
    auto h = netclient::normalize_host(u->host, netclient::HostRules::strict);
    if (!h) return std::unexpected(action_error("bad host"));
    o.host = h->name;
    o.literal = h->literal;
    o.port = u->port.value_or(0);
    if (o.port == 0) o.port = o.scheme == "https" ? 443 : 80;
    return o;
}

namespace {
std::span<const std::uint16_t> ports_for(bool server_mode) {
    if (server_mode) return kServerPorts;
    return {};
}
bool is_ip(std::string_view host) {
    std::string h(host);
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    return netclient::parse_ip(h).has_value();
}
}   // namespace

Result<std::string> check_base_url(std::string_view url_in, bool server_mode, bool allow_local) {
    if (py_strip(url_in).empty() || cp_len(url_in) > kMaxBaseUrl) return std::unexpected(action_error("The base URL is missing or too long."));
    std::string url(py_strip(url_in));
    while (!url.empty() && url.back() == '/') url.pop_back();
    auto checked = netclient::check_url(url + "/", ports_for(server_mode));
    if (!checked) return std::unexpected(action_error(checked.error().message));
    auto u = encoding::parse_url(url);
    if (!u) return std::unexpected(action_error("The address is not a valid URL."));
    if (!u->query.empty() || !u->fragment.empty()) return std::unexpected(action_error("The base URL cannot have a query or fragment."));
    if (allow_local) {
        if (server_mode) return std::unexpected(action_error("Local network addresses are not allowed in server mode."));
        if (!is_ip(checked->host))
            return std::unexpected(action_error(
                "To allow a local address, the base URL must use the IP address itself (e.g. http://127.0.0.1:8000)."));
    } else {
        auto h = netclient::normalize_host(checked->host, netclient::HostRules::strict);
        if (!h) return std::unexpected(action_error(h.error().message));
        if (h->literal && !netclient::is_public_ip(h->name))
            return std::unexpected(action_error(
                "That address is on a private network. In local mode you can allow it explicitly for this connection."));
    }
    return url;
}

namespace {
bool has_crlf_nul(std::string_view s) { return s.find_first_of(std::string_view("\r\n\0", 3)) != std::string_view::npos; }
bool credential_like(std::string_view k) {
    const std::string l = to_lower_ascii(k);
    if (l == "authorization" || l == "cookie") return true;
    for (auto w : {"key", "token", "secret", "auth"})
        if (l.find(w) != std::string::npos) return true;
    return false;
}
// int(x) / float(x) of a request value as Python does for the few numeric fields (TypeError/ValueError -> nullopt).
std::optional<double> py_float(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1.0 : 0.0;
    if (v.is_number()) return v.double_or(0);
    if (v.is_string()) {
        std::string t;
        const std::string_view s = py_strip(v.str());
        for (std::size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '_' && i > 0 && i + 1 < s.size() && ascii_digit(s[i - 1]) && ascii_digit(s[i + 1])) continue;
            t += s[i];
        }
        const std::string l = to_lower_ascii(t);
        if (l == "inf" || l == "+inf" || l == "infinity" || l == "+infinity") return HUGE_VAL;
        if (l == "-inf" || l == "-infinity") return -HUGE_VAL;
        if (l == "nan" || l == "+nan" || l == "-nan") return std::nan("");
        const char* b = t.data();
        if (!t.empty() && t[0] == '+') ++b;
        double d = 0;
        auto r = std::from_chars(b, t.data() + t.size(), d);
        if (r.ec != std::errc() || r.ptr != t.data() + t.size() || t.empty()) return std::nullopt;
        return d;
    }
    return std::nullopt;
}
std::optional<std::int64_t> py_int(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.is_number()) {
        const double d = v.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) > 9.2e18) return std::nullopt;
        return static_cast<std::int64_t>(std::trunc(d));
    }
    if (v.is_string()) {
        std::string_view s = py_strip(v.str());
        bool neg = false;
        if (!s.empty() && (s[0] == '+' || s[0] == '-')) {
            neg = s[0] == '-';
            s.remove_prefix(1);
        }
        if (s.empty() || !ascii_digit(s.front()) || !ascii_digit(s.back())) return std::nullopt;
        std::int64_t out = 0;
        for (std::size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '_') {
                if (s[i - 1] == '_') return std::nullopt;
                continue;
            }
            if (!ascii_digit(s[i])) return std::nullopt;
            if (__builtin_mul_overflow(out, 10, &out) || __builtin_add_overflow(out, s[i] - '0', &out)) return std::nullopt;
        }
        return neg ? -out : out;
    }
    return std::nullopt;
}
}   // namespace

Result<Json> clean_connection(const Json& body, bool server_mode) {
    if (!body.is_object()) return std::unexpected(action_error("Bad connection."));
    const std::string name = cp_head(py_strip(py_str_or_empty(body["name"])), 80);
    if (name.empty()) return std::unexpected(action_error("A connection needs a name."));
    const bool allow_local = body["allow_local"].truthy();
    const Json& bu = body["base_url"];
    if (bu.truthy() && !bu.is_string()) return std::unexpected(action_error("The base URL is missing or too long."));
    auto base_url = check_base_url(bu.is_string() ? std::string_view(bu.str()) : std::string_view(), server_mode, allow_local);
    if (!base_url) return std::unexpected(base_url.error());
    const Json auth = body["auth"].truthy() ? body["auth"] : Json::object({{"type", "none"}});
    const Json* tp = auth.is_object() ? auth.find("type") : nullptr;
    const std::string t = tp == nullptr ? std::string("none") : (tp->is_string() ? tp->str() : std::string("\x01"));
    static constexpr std::string_view kAuth[] = {"none", "api_key", "bearer", "basic", "oauth2_cc"};
    if (!auth.is_object() || std::ranges::find(kAuth, t) == std::end(kAuth)) return std::unexpected(action_error("Unknown authentication type."));
    Json clean = Json::object({{"type", t}});
    auto ref = [&](std::string_view field, std::string_view label) -> Result<std::string> {
        const std::string v(py_strip(py_str_or_empty(auth[field])));
        if (!is_ref_only(v))
            return std::unexpected(action_error(std::format(
                "{} must be a vault reference like {{{{secret:NAME}}}} (save the value under Secrets first).", label)));
        return v;
    };
    if (t == "api_key") {
        const std::string in = auth["in"] == Json("query") ? "query" : "header";
        clean.set("in", in);
        const std::string nm(py_strip(auth["name"].truthy() ? py_str(auth["name"]) : (in == "query" ? std::string("api_key") : std::string("X-API-Key"))));
        clean.set("name", nm);
        if (!(in == "header" ? valid_header_name(nm) : valid_param_name(nm)) || forbidden_header(to_lower_ascii(nm)))
            return std::unexpected(action_error("Bad API key header or parameter name."));
        auto v = ref("value", "The API key");
        if (!v) return std::unexpected(v.error());
        clean.set("value", *v);
    } else if (t == "bearer") {
        auto v = ref("value", "The token");
        if (!v) return std::unexpected(v.error());
        clean.set("value", *v);
    } else if (t == "basic") {
        const std::string user = py_str_or_empty(auth["username"]);
        if (cp_len(user) > 200 || user.find(':') != std::string::npos || user.find_first_of("\r\n") != std::string::npos)
            return std::unexpected(action_error("Bad user name."));
        auto v = ref("password", "The password");
        if (!v) return std::unexpected(v.error());
        clean.set("username", user);
        clean.set("password", *v);
    } else if (t == "oauth2_cc") {
        const std::string token_url(py_strip(py_str_or_empty(auth["token_url"])));
        auto chk = netclient::check_url(token_url, ports_for(server_mode));
        if (!chk) return std::unexpected(action_error("Token URL: " + chk.error().message));
        if (chk->scheme != "https" && !allow_local) return std::unexpected(action_error("The token URL must use https."));
        if (!allow_local) {
            auto h = netclient::normalize_host(chk->host, netclient::HostRules::strict);
            if (!h) return std::unexpected(action_error("Token URL: " + h.error().message));
            if (h->literal && !netclient::is_public_ip(h->name)) return std::unexpected(action_error("The token URL is on a private network."));
        } else {
            auto a = url_origin(token_url);
            auto b = url_origin(*base_url);
            // Python: _origin raises ValueError for a host _normalize_host refuses (an uncaught 500 there).
            if (!a || !b || a->host != b->host)
                return std::unexpected(action_error("With a local address allowed, the token URL must be on the same host."));
        }
        clean.set("token_url", token_url);
        const std::string cid(py_strip(py_str_or_empty(auth["client_id"])));
        if (cid.empty() || cp_len(cid) > 300 || cid.find_first_of("\r\n") != std::string::npos)
            return std::unexpected(action_error("A client id is required."));
        auto v = ref("client_secret", "The client secret");
        if (!v) return std::unexpected(v.error());
        clean.set("client_id", cid);
        clean.set("client_secret", *v);
        clean.set("scope", cp_head(py_strip(py_str_or_empty(auth["scope"])), 500));
    }
    const Json headers = body["headers"].truthy() ? body["headers"] : Json::object();
    if (!headers.is_object() || headers.size() > 20) return std::unexpected(action_error("At most 20 headers."));
    Json clean_headers = Json::object();
    for (const auto& [k0, v0] : headers.members()) {
        const std::string k(py_strip(k0));
        const std::string v = py_str(v0);
        if (!valid_header_name(k) || forbidden_header(to_lower_ascii(k)) || has_crlf_nul(v) || cp_len(v) > 2000)
            return std::unexpected(action_error(std::format("Bad header {}.", py_repr(Json(cp_head(k, 40))))));
        if (credential_like(k) && !is_ref_only(v))
            return std::unexpected(action_error(std::format("The header {} looks like a credential: use a vault reference.", k)));
        clean_headers.set(k, v);
    }
    double timeout = 20;
    std::int64_t max_bytes = 1 << 20;
    {
        const Json& tv = body["timeout"];
        auto f = tv.truthy() ? py_float(tv) : std::optional<double>(20.0);
        const Json& mv = body["max_bytes"];
        auto m = mv.truthy() ? py_int(mv) : std::optional<std::int64_t>(1 << 20);
        if (!f || !m || std::isnan(*f)) return std::unexpected(action_error("Bad timeout or size limit."));
        timeout = std::min(std::max(*f, 1.0), 60.0);
        max_bytes = std::min<std::int64_t>(std::max<std::int64_t>(*m, 1024), 5 << 20);
    }
    return Json::object({{"name", name}, {"base_url", *base_url}, {"auth", clean}, {"headers", clean_headers},
                         {"allow_local", allow_local}, {"timeout", timeout}, {"max_bytes", static_cast<long long>(max_bytes)}});
}

std::vector<std::string> connection_refs(const Json& conn) {
    std::set<std::string> names;
    for (const auto* part : {&conn["auth"], &conn["headers"]}) {
        for (const auto& [k, v] : part->members()) {
            (void)k;
            for (auto& n : secret_refs(py_str(v))) names.insert(std::move(n));
        }
    }
    return {names.begin(), names.end()};
}

namespace {
Json parse_or(const Json& v, Json fallback) {
    if (v.is_null() || (v.is_string() && v.str().empty())) return fallback;
    if (!v.is_string()) return v;
    auto p = Json::parse(v.str());
    return p ? std::move(*p) : fallback;
}
}   // namespace

Json public_connection(const Json& row) {
    return Json::object({{"id", row["id"]}, {"name", row["name"]}, {"scope", row["scope"].truthy() ? row["scope"] : Json("user")},
                         {"base_url", row["base_url"]}, {"auth", parse_or(row["auth"], Json::object({{"type", "none"}}))},
                         {"headers", parse_or(row["headers"], Json::object())}, {"allow_local", row["allow_local"].truthy()},
                         {"timeout", row["timeout"]}, {"max_bytes", row["max_bytes"]}, {"created", row["created"]},
                         {"updated", row["updated"]}, {"mine", true}});
}

// ------------------------------------------------------------------------------------------------ actions

namespace {
constexpr std::string_view kTypes[] = {"string", "integer", "number", "boolean", "array", "object"};
bool scalar_json(const Json& x) { return x.is_string() || x.is_number() || x.is_bool(); }
}   // namespace

Result<Json> clean_params(const Json& schema_in) {
    Json schema = schema_in;
    if (schema.is_null() || (schema.is_string() && schema.str().empty())) schema = Json::object({{"type", "object"}, {"properties", Json::object()}});
    if (schema.is_string()) {
        auto p = Json::parse(schema.str());
        if (!p) return std::unexpected(action_error("The parameters are not valid JSON."));
        schema = std::move(*p);
    }
    const Json* pr = schema.is_object() ? schema.find("properties") : nullptr;
    if (!schema.is_object() || (pr != nullptr && !pr->is_object()))
        return std::unexpected(action_error("Parameters must be a JSON schema object with properties."));
    const Json props = pr != nullptr ? *pr : Json::object();
    if (props.size() > kMaxParams) return std::unexpected(action_error(std::format("At most {} parameters.", kMaxParams)));
    Json out = Json::object();
    for (const auto& [name, p] : props.members()) {
        if (!valid_param_name(name) || !p.is_object())
            return std::unexpected(action_error(std::format("Bad parameter {}.", py_repr(Json(cp_head(name, 40))))));
        const Json t = p.contains("type") ? p["type"] : Json("string");
        if (!t.is_string() || std::ranges::find(kTypes, t.str()) == std::end(kTypes))
            return std::unexpected(action_error(std::format("Parameter {}: unknown type {}.", name, py_repr(t))));
        const Json where = p.contains("x-in") ? p["x-in"] : Json("query");
        static constexpr std::string_view kWhere[] = {"path", "query", "header", "body"};
        if (!where.is_string() || std::ranges::find(kWhere, where.str()) == std::end(kWhere))
            return std::unexpected(action_error(std::format("Parameter {}: 'x-in' is path, query, header or body.", name)));
        if (where.str() == "header") {
            const std::string l = to_lower_ascii(name);
            if (!valid_header_name(name) || forbidden_header(l) || l == "authorization" || l == "cookie")
                return std::unexpected(action_error(std::format("Parameter {} cannot be sent as that header.", name)));
        }
        Json q = Json::object({{"type", t}, {"x-in", where}});
        if (p["description"].truthy()) q.set("description", cp_head(py_str(p["description"]), 300));
        if (p["enum"].is_array() && p["enum"].size() <= 50) {
            Json e = Json::array();
            for (const auto& x : p["enum"].items())
                if (scalar_json(x)) e.push_back(x);
            q.set("enum", std::move(e));
        }
        if (p.contains("default") && scalar_json(p["default"])) q.set("default", p["default"]);
        if (t.str() == "array") {
            const Json& it = p["items"];
            q.set("items", it.is_object() && python_json_dumps(it).size() < 2000 ? it : Json::object({{"type", "string"}}));
        }
        out.set(name, std::move(q));
    }
    Json required = Json::array();
    const Json& req = schema["required"];
    if (req.truthy()) {
        for (const auto& r : req.items())
            if (r.is_string() && out.contains(r.str())) required.push_back(r);
    }
    return Json::object({{"type", "object"}, {"properties", out}, {"required", required}});
}

Result<Json> clean_action(const Json& body) {
    if (!body.is_object()) return std::unexpected(action_error("Bad action."));
    const std::string name(py_strip(py_str_or_empty(body["name"])));
    if (!valid_action_name(name))
        return std::unexpected(action_error("An action name is lower case letters, digits and _ (starting with a letter, at most 48)."));
    std::string method = text::to_upper_ascii(body["method"].truthy() ? py_str(body["method"]) : std::string("GET"));
    static constexpr std::string_view kMethods[] = {"GET", "POST", "PUT", "PATCH", "DELETE"};
    if (std::ranges::find(kMethods, method) == std::end(kMethods))
        return std::unexpected(action_error("Method must be GET, POST, PUT, PATCH or DELETE."));
    const std::string path(py_strip(body["path"].truthy() ? py_str(body["path"]) : std::string("/")));
    bool ctl = false;
    for (char c : path) ctl = ctl || static_cast<unsigned char>(c) < 33;
    if (!path.starts_with('/') || cp_len(path) > 1000 || path.find("//") != std::string::npos || path.find("..") != std::string::npos ||
        path.find('#') != std::string::npos || ctl || has_ref(path))
        return std::unexpected(action_error("The path starts with / and cannot contain '..', '//', '#', spaces or secret references."));
    auto params = clean_params(body["params"]);
    if (!params) return std::unexpected(params.error());
    const std::size_t qpos = path.find('?');
    const std::string after_q = qpos == std::string::npos ? std::string() : path.substr(qpos + 1);
    if (after_q.find_first_of("{}") != std::string::npos)
        return std::unexpected(action_error("Placeholders belong in the path, before the '?'. Use a query parameter (x-in: query) instead."));
    const std::string before_q = path.substr(0, qpos);
    Json& required = *params->find_mutable("required");
    for (std::size_t i = 0; i < before_q.size(); ++i) {
        if (before_q[i] != '{') continue;
        const std::size_t j = before_q.find_first_of("{}", i + 1);
        if (j == std::string::npos || before_q[j] != '}') continue;
        const std::string ph = before_q.substr(i + 1, j - i - 1);
        const Json* prop = (*params)["properties"].find(ph);
        if (prop == nullptr || (*prop)["x-in"] != Json("path"))
            return std::unexpected(action_error(std::format("The path placeholder {{{}}} needs a parameter with x-in: path.", ph)));
        bool have = false;
        for (const auto& r : required.items()) have = have || r == Json(ph);
        if (!have) required.push_back(ph);
        i = j;
    }
    const std::string ex = cp_head(py_strip(py_str_or_empty(body["extract"])), 300);
    if (!ex.empty()) {
        if (auto p = parse_path(ex); !p) return std::unexpected(p.error());
    }
    std::int64_t max_chars = 4000;
    if (body["max_chars"].truthy()) {
        auto m = py_int(body["max_chars"]);
        if (!m) return std::unexpected(action_error("Bad result size."));
        max_chars = *m;
    }
    max_chars = std::min<std::int64_t>(std::max<std::int64_t>(max_chars, 200), 50'000);
    const Json* na = body.find("needs_approval");
    const bool needs = (na == nullptr || na->is_null()) ? method != "GET" : na->truthy();
    const Json* en = body.find("enabled");
    return Json::object({{"name", name}, {"description", cp_head(py_strip(py_str_or_empty(body["description"])), 1000)},
                         {"method", method}, {"path", path}, {"params", *params}, {"extract", ex},
                         {"max_chars", static_cast<long long>(max_chars)}, {"needs_approval", needs},
                         {"enabled", en == nullptr ? true : en->truthy()}, {"connection_id", py_str_or_empty(body["connection_id"])}});
}

Json public_action(const Json& r) {
    return Json::object({{"id", r["id"]}, {"user_id", r["user_id"]}, {"agent_id", r["agent_id"]}, {"connection_id", r["connection_id"]},
                         {"name", r["name"]}, {"description", r["description"].truthy() ? r["description"] : Json("")},
                         {"method", r["method"]}, {"path", r["path"]},
                         {"params", parse_or(r["params"], Json::object({{"type", "object"}, {"properties", Json::object()}}))},
                         {"extract", r["extract"].truthy() ? r["extract"] : Json("")},
                         {"max_chars", r["max_chars"].truthy() ? r["max_chars"] : Json(4000)},
                         {"needs_approval", r["needs_approval"].truthy()},
                         {"enabled", r.contains("enabled") ? r["enabled"].truthy() : true}, {"updated", r["updated"]}});
}

// ---------------------------------------------------------------- JSONPath-like extraction

namespace {
bool word_char(char c) { return ascii_alnum(c) || c == '_' || static_cast<unsigned char>(c) >= 0x80; }
}   // namespace

Result<std::vector<PathSegment>> parse_path(std::string_view expr_in) {
    std::string expr(py_strip(expr_in));
    std::vector<PathSegment> segs;
    if (expr.empty() || expr == "$") return segs;
    if (!expr.starts_with('$')) expr = "$." + expr;
    std::size_t pos = 1;
    while (pos < expr.size()) {
        const std::string_view rest = std::string_view(expr).substr(pos);
        std::size_t used = 0;
        if (rest.size() >= 2 && rest[0] == '.' && (ascii_alpha(rest[1]) || rest[1] == '_' || rest[1] == '$')) {
            std::size_t j = 2;
            while (j < rest.size() && (word_char(rest[j]) || rest[j] == '$' || rest[j] == '-')) ++j;
            segs.emplace_back(std::string(rest.substr(1, j - 1)));
            used = j;
        } else if (rest.size() >= 3 && rest[0] == '[' && (ascii_digit(rest[1]) || rest[1] == '*' || rest[1] == '-')) {
            if (rest[1] == '*' && rest[2] == ']') {
                segs.emplace_back(Star{});
                used = 3;
            } else {
                std::size_t j = 1;
                const bool neg = rest[1] == '-';
                if (neg) ++j;
                const std::size_t d0 = j;
                while (j < rest.size() && ascii_digit(rest[j])) ++j;
                if (j > d0 && j < rest.size() && rest[j] == ']') {
                    std::int64_t v = 0;
                    bool big = false;
                    for (std::size_t k = d0; k < j; ++k)
                        if (__builtin_mul_overflow(v, 10, &v) || __builtin_add_overflow(v, rest[k] - '0', &v)) big = true;
                    if (big) v = INT64_MAX;   // never a valid index (Python: a big int that matches nothing)
                    segs.emplace_back(neg ? -v : v);
                    used = j + 1;
                }
            }
        } else if (rest.size() >= 4 && rest[0] == '[' && (rest[1] == '\'' || rest[1] == '"')) {
            std::size_t j = 2;
            while (j < rest.size() && rest[j] != '\'' && rest[j] != '"') ++j;
            const std::size_t n = cp_len(rest.substr(2, j - 2));
            if (j + 1 < rest.size() && rest[j + 1] == ']' && n >= 1 && n <= 100) {
                segs.emplace_back(std::string(rest.substr(2, j - 2)));
                used = j + 2;
            }
        }
        if (used == 0 && rest.size() >= 2 && rest[0] == '.' && rest[1] == '*') {
            segs.emplace_back(Star{});
            used = 2;
        }
        if (used == 0)
            return std::unexpected(action_error(std::format("Cannot read the selection {} at position {}.", py_repr(Json(cp_head(expr, 60))),
                                                            cp_len(std::string_view(expr).substr(0, pos)))));
        pos += used;
        if (segs.size() > 30) return std::unexpected(action_error("The selection is too long."));
    }
    return segs;
}

Result<Json> extract(const Json& data, std::string_view expr) {
    auto segs = parse_path(expr);
    if (!segs) return std::unexpected(segs.error());
    std::vector<Json> nodes{data};
    bool wild = false;
    constexpr std::size_t kMaxNodes = 10'000;
    for (const auto& seg : *segs) {
        std::vector<Json> nxt;
        for (const auto& n : nodes) {
            if (std::holds_alternative<Star>(seg)) {
                wild = true;
                if (n.is_object())
                    for (const auto& [k, v] : n.members()) nxt.push_back(v);
                else if (n.is_array())
                    for (const auto& v : n.items()) nxt.push_back(v);
            } else if (const auto* idx = std::get_if<std::int64_t>(&seg)) {
                if (n.is_array()) {
                    const auto len = static_cast<std::int64_t>(n.size());
                    if (-len <= *idx && *idx < len) nxt.push_back(n[static_cast<std::size_t>(*idx < 0 ? *idx + len : *idx)]);
                }
            } else if (n.is_object()) {
                if (const Json* v = n.find(std::get<std::string>(seg))) nxt.push_back(*v);
            }
            if (nxt.size() > kMaxNodes * 4) break;
        }
        if (nxt.size() > kMaxNodes) nxt.resize(kMaxNodes);
        nodes = std::move(nxt);
    }
    if (wild) {
        Json out = Json::array();
        for (auto& n : nodes) out.push_back(std::move(n));
        return out;
    }
    return nodes.empty() ? Json() : nodes.front();
}

// ---------------------------------------------------------------- request building

void header_set(HeaderList& h, std::string_view key, std::string value) {
    for (auto& [k, v] : h) {
        if (k == key) {
            v = std::move(value);
            return;
        }
    }
    h.emplace_back(std::string(key), std::move(value));
}

namespace {
Result<std::string> scalar_text(const Json& v) {
    if (v.is_bool()) return std::string(v.bool_or(false) ? "true" : "false");
    if (v.is_string()) return v.str();
    if (v.is_number()) return py_repr(v);
    return std::unexpected(action_error("Only plain values can go in the path, query or headers."));
}
}   // namespace

Result<Json> coerce_args(const Json& action, const Json& args) {
    const Json& props = action["params"]["properties"];
    if (!args.is_object()) return std::unexpected(action_error("The arguments must be an object."));
    Json out = Json::object();
    for (const auto& [k, v0] : args.members()) {
        const Json* p = props.find(k);
        if (p == nullptr) continue;   // unknown arguments are ignored (never sent)
        const std::string t((*p)["type"].string_or("string"));
        Json v = v0;
        const auto bad = [&] { return std::unexpected(action_error(std::format("Parameter {} must be a {}.", k, t))); };
        if (t == "integer" && !v.is_bool()) {
            auto i = py_int(v);
            if (!i) return bad();
            v = Json(static_cast<long long>(*i));
        } else if (t == "number" && !v.is_bool()) {
            auto f = py_float(v);
            if (!f) return bad();
            v = Json(*f);
        } else if (t == "boolean" && v.is_string()) {
            const std::string l = to_lower_ascii(py_strip(v.str()));
            v = Json(l == "1" || l == "true" || l == "yes");
        } else if (t == "string" && (v.is_number() || v.is_bool())) {
            v = Json(v.is_bool() ? std::string(v.bool_or(false) ? "True" : "False") : py_repr(v));
        }
        const Json& en = (*p)["enum"];
        if (en.truthy()) {
            bool in = false;
            for (const auto& e : en.items()) in = in || py_equal(e, v);
            if (!in) {
                Json first = Json::array();
                for (std::size_t i = 0; i < en.size() && i < 10; ++i) first.push_back(en[i]);
                return std::unexpected(action_error(std::format("Parameter {} must be one of {}.", k, py_repr(first))));
            }
        }
        if (v.is_string() && cp_len(v.str()) > kMaxArgChars) return std::unexpected(action_error(std::format("Parameter {} is too long.", k)));
        out.set(k, std::move(v));
    }
    for (const auto& [k, p] : props.members()) {
        if (!out.contains(k) && p.contains("default")) out.set(k, p["default"]);
    }
    std::string missing;
    for (const auto& r : action["params"]["required"].items()) {
        if (r.is_string() && !out.contains(r.str())) missing += (missing.empty() ? "" : ", ") + r.str();
    }
    if (!missing.empty()) return std::unexpected(action_error(std::format("Missing parameter(s): {}.", missing)));
    return out;
}

Result<BuiltRequest> build_request(const Json& action, const Json& conn, const Json& args_in) {
    auto args = coerce_args(action, args_in);
    if (!args) return std::unexpected(args.error());
    const Json& props = action["params"]["properties"];
    std::string base(conn["base_url"].string_or(""));
    while (!base.empty() && base.back() == '/') base.pop_back();
    // re.sub(r"\{([^{}]+)\}", fill, path)
    const std::string tpl(action["path"].string_or("/"));
    std::string path;
    for (std::size_t i = 0; i < tpl.size();) {
        if (tpl[i] == '{') {
            const std::size_t j = tpl.find_first_of("{}", i + 1);
            if (j != std::string::npos && tpl[j] == '}' && j > i + 1) {
                const std::string ph = tpl.substr(i + 1, j - i - 1);
                const Json* v = args->find(ph);
                if (v == nullptr) return std::unexpected(action_error(std::format("Missing parameter(s): {}.", ph)));
                auto s = scalar_text(*v);
                if (!s) return std::unexpected(s.error());
                if (*s == "" || *s == "." || *s == "..")
                    return std::unexpected(action_error(std::format("Parameter {} cannot be {}.", ph, py_repr(Json(*s)))));
                path += percent_encode(*s, "");
                i = j + 1;
                continue;
            }
        }
        path += tpl[i++];
    }
    encoding::Pairs query;
    BuiltRequest out;
    out.method = std::string(action["method"].string_or("GET"));
    Json body = Json::object();
    for (const auto& [k, v] : args->members()) {
        const std::string where((*props.find(k))["x-in"].string_or("query"));
        if (where == "query") {
            if (v.is_array()) {
                for (const auto& item : v.items()) {
                    auto s = scalar_text(item);
                    if (!s) return std::unexpected(s.error());
                    query.emplace_back(k, *s);
                }
            } else {
                auto s = scalar_text(v);
                if (!s) return std::unexpected(s.error());
                query.emplace_back(k, *s);
            }
        } else if (where == "header") {
            auto s = scalar_text(v);
            if (!s) return std::unexpected(s.error());
            if (has_crlf_nul(*s)) return std::unexpected(action_error(std::format("Parameter {} contains a line break.", k)));
            header_set(out.headers, k, *s);
        } else if (where == "body") {
            body.set(k, v);
        }
    }
    std::string url = base + path;
    if (!query.empty()) url += (url.find('?') != std::string::npos ? "&" : "?") + encoding::build_query(query);
    auto o1 = url_origin(url);
    auto o2 = url_origin(base);
    auto u1 = encoding::parse_url(url);
    auto u2 = encoding::parse_url(base);
    if (!o1 || !o2 || !(*o1 == *o2) || !u1 || !u2 || !u1->path.starts_with(u2->path.empty() ? std::string("/") : u2->path))
        return std::unexpected(action_error("The rendered address leaves the connection's base URL."));
    if (body.size() > 0 && out.method != "GET") {
        out.content = python_json_dumps(body, PythonDumpOptions{.ensure_ascii = false});
        header_set(out.headers, "content-type", "application/json");
    }
    out.url = std::move(url);
    return out;
}

}   // namespace astrala::feat_actions
