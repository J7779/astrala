// Python matched: astrala/publish.py (pure helpers: slugify, check_slug, clean_branding, snapshot_of, fingerprint,
// clean_host_tools, run_policy, norm_origin, clean_origins, cors_decision, hash_key, utc_day,
// seconds_to_utc_midnight, public_sources, snippets), astrala/web.py (_on_accent), astrala/access.py (PUBLISHED_SAFE,
// HOST_TOOLS).
#include <algorithm>
#include <array>
#include <cmath>
#include <ctime>
#include <format>
#include <set>

#include "astrala/base/text.hpp"
#include "astrala/crypto/hash.hpp"
#include "internal.hpp"

namespace astrala::feat_publish {

namespace detail {

std::string py_str(const Json& v) {
    switch (v.kind()) {
        case Json::Kind::null: return "None";
        case Json::Kind::boolean: return v.bool_or(false) ? "True" : "False";
        case Json::Kind::integer: return std::to_string(v.int_or(0));
        case Json::Kind::real: return python_float_repr(v.double_or(0), false);
        case Json::Kind::string: return v.str();
        default: return python_json_dumps(v, {.ensure_ascii = false});
    }
}

std::string py_str_or_empty(const Json& v) { return v.truthy() ? py_str(v) : std::string(); }

namespace {
bool py_space(char32_t c) noexcept {
    return (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x20) || c == 0x85 || c == 0xa0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}
}   // namespace

std::string_view py_strip(std::string_view s) noexcept {
    std::size_t b = 0;
    while (b < s.size()) {
        auto cp = text::decode_utf8(s, b);
        if (!cp || !py_space(cp->value)) break;
        b += cp->length;
    }
    std::size_t e = s.size();
    while (e > b) {
        std::size_t start = e - 1;
        while (start > b && (static_cast<unsigned char>(s[start]) & 0xC0) == 0x80) --start;
        auto cp = text::decode_utf8(s, start);
        if (!cp || start + cp->length != e || !py_space(cp->value)) break;
        e = start;
    }
    return s.substr(b, e - b);
}

std::string_view cp_prefix(std::string_view s, std::size_t n) noexcept {
    std::size_t pos = 0;
    for (std::size_t i = 0; i < n && pos < s.size(); ++i) {
        auto cp = text::decode_utf8(s, pos);
        pos += cp ? cp->length : 1;
    }
    return s.substr(0, std::min(pos, s.size()));
}

std::size_t cp_len(std::string_view s) noexcept { return text::utf8_length(s); }

std::string lower(std::string_view s) { return text::to_lower_ascii(s); }

std::string dumps(const Json& value) { return python_json_dumps(value, {.ensure_ascii = false}); }

PubError db_error(const Error& e) {
    (void)e;   // never shown to a caller (Python answers a bare 500)
    return PubError{500, "Internal Server Error", "error", {}};
}

db::Value value_of(const Json& v) {
    switch (v.kind()) {
        case Json::Kind::null: return db::Value();
        case Json::Kind::boolean: return db::Value(v.bool_or(false));
        case Json::Kind::integer: return db::Value(static_cast<long long>(v.int_or(0)));
        case Json::Kind::real: return db::Value(v.double_or(0));
        case Json::Kind::string: return db::Value(v.str());
        default: return db::Value();
    }
}

PubResult<std::optional<Json>> one(db::Database& db, std::string_view sql, std::initializer_list<db::Value> params) {
    auto r = db.one(sql, params);
    if (!r) return std::unexpected(db_error(r.error()));
    if (!*r) return std::optional<Json>();
    auto j = db::to_json(**r, db::BlobPolicy::null);
    if (!j) return std::unexpected(db_error(j.error()));
    return std::optional<Json>(std::move(*j));
}

PubResult<Json> all(db::Database& db, std::string_view sql, std::span<const db::Value> params) {
    auto r = db.query(sql, params);
    if (!r) return std::unexpected(db_error(r.error()));
    auto j = db::to_json(std::span<const db::Row>(*r), db::BlobPolicy::null);
    if (!j) return std::unexpected(db_error(j.error()));
    return std::move(*j);
}

PubResult<std::int64_t> exec(db::Database& db, std::string_view sql, std::span<const db::Value> params) {
    auto r = db.execute(sql, params);
    if (!r) return std::unexpected(db_error(r.error()));
    return r->rowcount;
}

PubResult<std::int64_t> exec(db::Database& db, std::string_view sql, std::initializer_list<db::Value> params) {
    auto r = db.execute(sql, params);
    if (!r) return std::unexpected(db_error(r.error()));
    return r->rowcount;
}

}   // namespace detail

using namespace detail;

PubError pub_error(int status, std::string message, std::string code, std::vector<std::pair<std::string, std::string>> headers) {
    if (code.empty()) {
        switch (status) {
            case 400: code = "bad_request"; break;
            case 401: code = "invalid_key"; break;
            case 403: code = "forbidden"; break;
            case 404: code = "not_found"; break;
            case 409: code = "conflict"; break;
            case 413: code = "too_large"; break;
            case 429: code = "rate_limited"; break;
            case 502: code = "agent_error"; break;
            default: code = "error"; break;
        }
    }
    return PubError{status, std::move(message), std::move(code), std::move(headers)};
}

namespace {
constexpr bool alnum_lower(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }
constexpr bool hexdigit(char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
constexpr bool alpha(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
constexpr bool digit(char c) noexcept { return c >= '0' && c <= '9'; }
constexpr std::array<std::string_view, 19> kReserved = {"api", "static", "admin", "embed", "icons", "auth", "login",
                                                         "logout", "new", "default", "v1", "pub", "healthz", "readyz",
                                                         "widget", "www", "null", "undefined", "astrala"};
}   // namespace

bool slug_ok(std::string_view s) noexcept {
    if (s.size() < 3 || s.size() > 48 || !alnum_lower(s.front()) || !alnum_lower(s.back())) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (alnum_lower(c)) continue;
        if (c != '-' || i + 1 >= s.size() || !alnum_lower(s[i + 1])) return false;
    }
    return true;
}

bool slug_reserved(std::string_view slug) noexcept { return std::ranges::find(kReserved, slug) != kReserved.end(); }

std::string slugify(std::string_view name) {
    std::string s;
    bool dash = false;
    for (char c : lower(name)) {
        if (alnum_lower(c)) {
            if (dash && !s.empty()) s.push_back('-');
            dash = false;
            s.push_back(c);
        } else {
            dash = true;
        }
    }
    if (s.size() > 40) s.resize(40);
    while (!s.empty() && s.back() == '-') s.pop_back();
    return s;
}

PubResult<std::string> check_slug(const Json& value) {
    const std::string slug = lower(py_strip(py_str_or_empty(value)));
    if (!slug_ok(slug))
        return std::unexpected(pub_error(400, "The address must be 3 to 48 characters: lowercase letters, digits and single hyphens, "
                                              "starting and ending with a letter or digit."));
    if (slug_reserved(slug)) return std::unexpected(pub_error(400, std::format("'{}' is reserved. Pick another address.", slug)));
    return slug;
}

bool accent_ok(std::string_view v) noexcept {
    return v.size() == 7 && v[0] == '#' && std::ranges::all_of(v.substr(1), hexdigit);
}
bool key_id_ok(std::string_view v) noexcept {
    return v.size() == 12 && std::ranges::all_of(v, [](char c) { return digit(c) || (c >= 'a' && c <= 'f'); });
}
namespace {
constexpr bool urlsafe(char c) noexcept { return alpha(c) || digit(c) || c == '_' || c == '-'; }
}
bool conversation_id_ok(std::string_view v) noexcept {
    return v.size() >= 26 && v.size() <= 50 && v.starts_with("c_") && std::ranges::all_of(v.substr(2), urlsafe);
}
bool end_user_ok(std::string_view v) noexcept {
    return !v.empty() && v.size() <= 128 && std::ranges::all_of(v, [](char c) {
        return alpha(c) || digit(c) || c == '_' || c == '.' || c == '@' || c == ':' || c == '+' || c == '-';
    });
}
bool tool_name_ok(std::string_view v) noexcept {
    return !v.empty() && v.size() <= 120 && alpha(v.front()) &&
           std::ranges::all_of(v.substr(1), [](char c) { return alpha(c) || digit(c) || c == '_' || c == '.' || c == '-'; });
}

Json branding_default() {
    return Json::object({{"name", ""}, {"greeting", ""}, {"accent", ""}, {"placeholder", ""}, {"show_sources", true},
                         {"show_thinking", false}, {"starters", nullptr}});
}

PubResult<Json> clean_branding(const Json& raw, const Json& old) {
    if (!raw.is_object()) return std::unexpected(pub_error(400, "branding must be an object."));
    Json out = branding_default();
    for (const auto& [k, v] : old.members()) out.set(k, v);
    for (const auto& [key, limit] : {std::pair<std::string_view, std::size_t>{"name", 60}, {"greeting", 500}, {"placeholder", 120}}) {
        if (const Json* v = raw.find(key)) out.set(key, std::string(cp_prefix(py_strip(py_str_or_empty(*v)), limit)));
    }
    if (const Json* v = raw.find("accent")) {
        const std::string accent(py_strip(py_str_or_empty(*v)));
        if (!accent.empty() && !accent_ok(accent)) return std::unexpected(pub_error(400, "accent must be a colour like #2f6fd6."));
        out.set("accent", lower(accent));
    }
    for (std::string_view key : {"show_sources", "show_thinking"}) {
        if (const Json* v = raw.find(key)) out.set(key, v->truthy());
    }
    if (const Json* st = raw.find("starters")) {
        if (!st->is_null() && !st->is_array()) return std::unexpected(pub_error(400, "starters must be a list of texts."));
        if (st->is_null()) {
            out.set("starters", nullptr);
        } else {
            Json list = Json::array();
            for (const Json& s : st->items()) {
                const std::string text = py_str(s);
                const std::string_view stripped = py_strip(text);
                if (stripped.empty()) continue;
                if (list.size() < 6) list.push_back(std::string(cp_prefix(stripped, 200)));
            }
            out.set("starters", std::move(list));
        }
    }
    Json result = Json::object();
    for (const auto& [k, _] : branding_default().members()) result.set(k, out[k]);
    return result;
}

Json snapshot_of(const Json& agent) {
    static constexpr std::array<std::string_view, 7> kSkip = {"owner_id", "visibility", "updated", "created", "branding",
                                                              "host_tools", "icon_image"};
    Json out = Json::object();
    for (const auto& [k, v] : agent.members()) {
        if (std::ranges::find(kSkip, k) != kSkip.end() || k.starts_with("_")) continue;
        out.set(k, v);
    }
    return out;
}

std::string fingerprint(const Json& agent) {
    Json snap = snapshot_of(agent);
    if (Json* kbs = snap.find_mutable("knowledge"); kbs != nullptr && kbs->mutable_items() != nullptr) {
        for (Json& kb : *kbs->mutable_items())
            if (kb.is_object()) (void)kb.erase("embedded_with");
    }
    return crypto::sha256_hex(python_json_dumps(snap, {.ensure_ascii = false, .sort_keys = true}));
}

PubResult<Json> clean_host_tools(const Json& raw) {
    if (!raw.is_array() || raw.size() > 100) return std::unexpected(pub_error(400, "tools must be a list of tool names."));
    Json out = Json::array();
    for (const Json& name : raw.items()) {
        if (!name.is_string() || !tool_name_ok(name.str())) return std::unexpected(pub_error(400, "tools must be a list of tool names."));
        if (std::ranges::find(out.items(), name) == out.items().end()) out.push_back(name);
    }
    return out;
}

const std::vector<std::string>& published_safe_tools() {
    static const std::vector<std::string> v = {"knowledge_search", "todo_write", "web_fetch", "web_search"};
    return v;
}
const std::vector<std::string>& host_tools_available() {
    static const std::vector<std::string> v = {"edit_file", "glob", "grep", "list_directory", "read_file", "run_command", "write_file"};
    return v;
}

namespace {
// Python `t in listed` for the value of snapshot["tools"].
bool listed_contains(const Json& listed, std::string_view t) {
    if (listed.is_array()) return std::ranges::any_of(listed.items(), [t](const Json& x) { return x.is_string() && x.str() == t; });
    if (listed.is_string()) return listed.str().find(t) != std::string::npos;
    if (listed.is_object()) return listed.contains(t);
    return false;
}
Json to_array(const std::set<std::string>& s) {
    Json a = Json::array();
    for (const auto& x : s) a.push_back(x);
    return a;
}
}   // namespace

Json run_policy(const Json& snapshot, const Json& host_tools) {
    const Json* listed = snapshot.find("tools");
    std::set<std::string> custom_names;
    for (const Json& t : snapshot["custom_tools"].items())
        if (t.is_object()) custom_names.insert(py_str(t["name"]));
    std::set<std::string> safe_names;
    for (const auto& t : published_safe_tools()) {
        if ((listed == nullptr || listed->is_null() || listed_contains(*listed, t) || t == "knowledge_search") && !custom_names.contains(t))
            safe_names.insert(t);
    }
    std::set<std::string> host;
    for (const Json& t : host_tools.items()) host.insert(py_str(t));
    const bool custom = host.contains("custom");
    std::set<std::string> extra;
    for (const auto& h : host)
        if (h != "custom" && h != "mcp") extra.insert(h);
    std::set<std::string> pre = extra;
    pre.insert(safe_names.begin(), safe_names.end());
    if (custom) pre.insert(custom_names.begin(), custom_names.end());
    std::set<std::string> names = safe_names;
    names.insert(extra.begin(), extra.end());
    return Json::object({{"all", false}, {"names", to_array(names)}, {"mcp", false}, {"custom", custom}, {"auto_mode", false},
                         {"ssrf_guard", true}, {"no_approval", true}, {"preapproved", to_array(pre)}});
}

std::optional<std::string> norm_origin(std::string_view value) {
    if (cp_len(value) > 300) return std::nullopt;
    std::string url;
    for (char c : py_strip(value))
        if (c != '\t' && c != '\r' && c != '\n') url.push_back(c);
    // WHATWG C0 control or space stripped from the front (urlsplit)
    std::size_t lead = 0;
    while (lead < url.size() && static_cast<unsigned char>(url[lead]) <= 0x20) ++lead;
    url.erase(0, lead);
    std::string scheme;
    if (const auto colon = url.find(':'); colon != std::string::npos && colon > 0 && alpha(url[0])) {
        const std::string_view cand(url.data(), colon);
        if (std::ranges::all_of(cand, [](char c) { return alpha(c) || digit(c) || c == '+' || c == '-' || c == '.'; })) {
            scheme = lower(cand);
            url.erase(0, colon + 1);
        }
    }
    std::string netloc;
    if (url.starts_with("//")) {
        const std::size_t end = url.find_first_of("/?#", 2);
        netloc = url.substr(2, end == std::string::npos ? std::string::npos : end - 2);
        url.erase(0, end == std::string::npos ? url.size() : end);
        const bool open = netloc.find('[') != std::string::npos, close = netloc.find(']') != std::string::npos;
        if (open != close) return std::nullopt;   // Invalid IPv6 URL
        if (open) {
            const std::string_view hp = std::string_view(netloc).substr(netloc.rfind('@') == std::string::npos ? 0 : netloc.rfind('@') + 1);
            const auto br = hp.find('[');
            if (br != 0) return std::nullopt;
            const auto rb = hp.find(']');
            const std::string_view host = hp.substr(1, rb - 1), rest = hp.substr(rb + 1);
            if (!rest.empty() && rest.front() != ':') return std::nullopt;
            if (host.empty() || !std::ranges::all_of(host, [](char c) { return hexdigit(c) || c == ':' || c == '.'; }) ||
                host.find(':') == std::string_view::npos)
                return std::nullopt;   // _check_bracketed_host: an IPv6 address (approximated: hex groups and colons)
        }
    }
    std::string fragment, query;
    if (const auto h = url.find('#'); h != std::string::npos) {
        fragment = url.substr(h + 1);
        url.resize(h);
    }
    if (const auto q = url.find('?'); q != std::string::npos) {
        query = url.substr(q + 1);
        url.resize(q);
    }
    const std::string& path = url;
    // _hostinfo / port / username
    const auto at = netloc.rfind('@');
    const bool has_userinfo = at != std::string::npos;
    std::string_view hostinfo = std::string_view(netloc).substr(has_userinfo ? at + 1 : 0);
    std::string hostname, port;
    if (const auto br = hostinfo.find('['); br != std::string_view::npos) {
        const std::string_view bracketed = hostinfo.substr(br + 1);
        const auto rb = bracketed.find(']');
        hostname = std::string(bracketed.substr(0, rb));
        const std::string_view after = rb == std::string_view::npos ? std::string_view() : bracketed.substr(rb + 1);
        const auto c = after.find(':');
        port = c == std::string_view::npos ? std::string() : std::string(after.substr(c + 1));
    } else {
        const auto c = hostinfo.find(':');
        hostname = std::string(hostinfo.substr(0, c));
        port = c == std::string_view::npos ? std::string() : std::string(hostinfo.substr(c + 1));
    }
    std::optional<long> port_num;
    if (!port.empty()) {
        if (!std::ranges::all_of(port, digit) || port.size() > 5) return std::nullopt;
        const long p = std::stol(port);
        if (p > 65535) return std::nullopt;
        port_num = p;
    }
    if ((scheme != "http" && scheme != "https") || hostname.empty() || has_userinfo) return std::nullopt;
    if ((!path.empty() && path != "/") || !query.empty() || !fragment.empty()) return std::nullopt;
    std::string host = lower(hostname);
    const bool name_form = !host.empty() && alnum_lower(host.front()) && alnum_lower(host.back()) &&
                           std::ranges::all_of(host, [](char c) { return alnum_lower(c) || c == '.' || c == '-'; });
    const bool v6_form = !host.empty() && std::ranges::all_of(host, [](char c) { return digit(c) || (c >= 'a' && c <= 'f') || c == ':'; });
    if (!name_form && !v6_form) return std::nullopt;
    if (host.find(':') != std::string::npos) host = "[" + host + "]";
    const long dflt = scheme == "https" ? 443 : 80;
    std::string out = scheme + "://" + host;
    if (port_num && *port_num != 0 && *port_num != dflt) out += ":" + std::to_string(*port_num);
    return out;
}

PubResult<Json> clean_origins(const Json& raw) {
    if (raw.is_null()) return Json::array();
    if (!raw.is_array() || raw.size() > kMaxOrigins)
        return std::unexpected(pub_error(400, std::format("allowed_origins must be a list of up to {} origins.", kMaxOrigins)));
    Json out = Json::array();
    for (const Json& item : raw.items()) {
        std::optional<std::string> origin;
        if (item.is_string() && item.str() == "*") origin = "*";
        else if (item.is_string()) origin = norm_origin(item.str());
        if (!origin)
            return std::unexpected(pub_error(400, std::format("'{}' is not an origin. Write it like https://www.example.com (no path).",
                                                              cp_prefix(py_str(item), 80))));
        if (std::ranges::find(out.items(), Json(*origin)) == out.items().end()) out.push_back(*origin);
    }
    return out;
}

std::pair<bool, std::optional<std::string>> cors_decision(const Json& allowed, std::optional<std::string_view> origin, bool same_origin) {
    if (!origin || same_origin) return {true, std::nullopt};
    const auto has = [&allowed](std::string_view v) {
        return std::ranges::any_of(allowed.items(), [v](const Json& x) { return x.is_string() && x.str() == v; });
    };
    if (has("*")) return {true, std::string("*")};
    if (auto canon = norm_origin(*origin); canon && has(*canon)) return {true, std::string(py_strip(*origin))};
    return {false, std::nullopt};
}

std::string hash_key(std::string_view token) { return crypto::sha256_hex(token); }

std::string utc_day(double now) {
    const std::time_t t = static_cast<std::time_t>(std::floor(now));
    std::tm tm{};
#if ASTRALA_WINDOWS
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    return std::format("{:04}-{:02}-{:02}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

std::int64_t seconds_to_utc_midnight(double now) noexcept {
    const double rem = std::fmod(now, 86400.0);
    return static_cast<std::int64_t>(86400.0 - (rem < 0 ? rem + 86400.0 : rem)) + 1;
}

Json public_sources(const Json& sources) {
    Json out = Json::array();
    for (const Json& s : sources.items()) {
        if (!s.is_object()) continue;
        Json item = Json::object({{"n", s["n"]}, {"title", s["title"]}, {"locator", s["locator"]}, {"snippet", s["snippet"]}});
        const std::string ref = s["ref"].truthy() ? py_str(s["ref"]) : std::string();
        if (s["kind"].is_string() && s["kind"].str() == "url" && (ref.starts_with("http://") || ref.starts_with("https://")))
            item.set("url", s["ref"]);
        out.push_back(std::move(item));
    }
    return out;
}

std::string on_accent(std::string_view accent) {
    std::string h(accent.starts_with('#') ? accent.substr(1) : accent);
    if (h.size() == 3) h = std::string{h[0], h[0], h[1], h[1], h[2], h[2]};
    if (h.size() != 6 || !std::ranges::all_of(h, hexdigit)) return "#ffffff";
    std::array<double, 3> lin{};
    for (std::size_t i = 0; i < 3; ++i) {
        const double c = static_cast<double>(std::stoi(h.substr(i * 2, 2), nullptr, 16)) / 255.0;
        lin.at(i) = c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
    }
    return 0.2126 * lin[0] + 0.7152 * lin[1] + 0.0722 * lin[2] > 0.4 ? "#000000" : "#ffffff";
}

Json snippets(std::string_view base, std::string_view slug, std::optional<std::string_view> widget_key) {
    const std::string_view wid = widget_key ? *widget_key : std::string_view("WIDGET_KEY_ID");
    std::string js = std::format("const res = await fetch('{}/api/pub/chat', {{\n", base);
    js += "  method: 'POST',\n"
          "  headers: { 'Authorization': 'Bearer YOUR_WEB_KEY', 'Content-Type': 'application/json' },\n"
          "  body: JSON.stringify({ message: 'Hello', conversation_id: conversationId /* from the last reply, or omit */ }),\n"
          "});\n"
          "const reader = res.body.getReader(), decoder = new TextDecoder();\n"
          "let buffer = '', conversationId;\n"
          "for (;;) {\n"
          "  const { value, done } = await reader.read();\n"
          "  if (done) break;\n"
          "  buffer += decoder.decode(value, { stream: true });\n"
          "  const lines = buffer.split('\\n');\n"
          "  buffer = lines.pop();\n"
          "  for (const line of lines) {\n"
          "    if (!line.startsWith('data: ')) continue;\n"
          "    const ev = JSON.parse(line.slice(6));\n"
          "    if (ev.type === 'start') conversationId = ev.conversation_id;\n"
          "    if (ev.type === 'text') console.log(ev.text);\n"
          "  }\n"
          "}";
    std::string py = "import httpx\n\n";
    py += std::format("r = httpx.post('{}/api/pub/chat',\n", base);
    py += "               headers={'Authorization': 'Bearer YOUR_WEB_KEY'},\n"
          "               json={'message': 'Hello', 'stream': False}, timeout=300)\n"
          "r.raise_for_status()\n"
          "data = r.json()\n"
          "print(data['reply'])            # keep data['conversation_id'] and send it with the next message";
    std::string oai = "from openai import OpenAI\n\n";
    oai += std::format("client = OpenAI(base_url='{}/v1', api_key='YOUR_WEB_KEY')\n", base);
    oai += std::format("reply = client.chat.completions.create(model='{}', messages=[{{'role': 'user', 'content': 'Hello'}}])\n", slug);
    oai += "print(reply.choices[0].message.content)";
    return Json::object({
        {"curl", std::format("curl -N {}/api/pub/chat \\\n  -H 'Authorization: Bearer YOUR_WEB_KEY' \\\n"
                             "  -H 'Content-Type: application/json' \\\n  -d '{{\"message\": \"Hello\", \"stream\": false}}'", base)},
        {"js", js},
        {"python", py},
        {"python_openai", oai},
        {"widget", std::format("<script src=\"{}/static/widget.js\" data-agent=\"{}\" data-key=\"{}\" async></script>", base, slug, wid)},
        {"iframe", std::format("<iframe src=\"{}/embed/{}?key={}\" title=\"Chat\" width=\"400\" height=\"600\" style=\"border:0\" "
                               "sandbox=\"allow-scripts allow-same-origin allow-forms allow-popups\"></iframe>", base, slug, wid)},
    });
}

}   // namespace astrala::feat_publish
