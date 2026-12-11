// The guarded HTTP call, authentication with vault references, execution and masking. Python reference:
// astrala/actions.py (guarded_request, read_capped, Resolver, apply_auth, oauth_token, execute, _TOKENS).
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>

#include "astrala/crypto/hash.hpp"
#include "astrala/netclient/url.hpp"
#include "common.hpp"
#include "engine.hpp"

namespace astrala::feat_actions {

std::string HttpResult::header(std::string_view name) const {
    for (const auto& [k, v] : headers)
        if (k == name) return v;
    return {};
}

namespace {

constexpr std::size_t kInflateChunk = 16 * 1024;

// zlib stream with RAII.
class Inflater {
public:
    explicit Inflater(int window_bits) {
        ok_ = inflateInit2(&z_, window_bits) == Z_OK;
    }
    Inflater(const Inflater&) = delete;
    Inflater& operator=(const Inflater&) = delete;
    ~Inflater() {
        if (ok_) inflateEnd(&z_);
    }
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    // Inflates `in` appending to `out` until `out` holds more than `cap` bytes. Returns false on a data error.
    bool feed(std::span<const char> in, std::string& out, std::size_t cap, bool& ended) {
        z_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));   // zlib C API: input is not modified
        z_.avail_in = static_cast<uInt>(in.size());
        std::array<char, kInflateChunk> buf{};
        while (z_.avail_in > 0 && out.size() <= cap && !ended) {
            z_.next_out = reinterpret_cast<Bytef*>(buf.data());   // zlib C API boundary
            z_.avail_out = static_cast<uInt>(buf.size());
            const int rc = inflate(&z_, Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) return false;
            out.append(buf.data(), buf.size() - z_.avail_out);
            if (rc == Z_STREAM_END) ended = true;
            if (rc == Z_BUF_ERROR && z_.avail_out == buf.size()) break;
        }
        return true;
    }

private:
    z_stream z_{};
    bool ok_ = false;
};

std::string upper(std::string_view s) { return text::to_upper_ascii(s); }

}   // namespace

Result<HttpResult> guarded_request(const Net& net, std::string_view method_in, std::string_view url, const HeaderList& headers,
                                   const std::optional<std::string>& content, const HttpOptions& options_in, std::stop_token stop) {
    HttpOptions opt = options_in;
    std::string verb = upper(method_in.empty() ? std::string_view("GET") : method_in);
    static constexpr std::string_view kAllowed[] = {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD"};
    if (std::ranges::find(kAllowed, verb) == std::end(kAllowed)) return std::unexpected(action_error(std::format("Method {} is not allowed.", verb)));
    if (opt.server_mode) opt.allow_local = false;
    auto pin = url_origin(url);
    if (!pin) return std::unexpected(action_error("The address is not valid."));
    const std::span<const std::uint16_t> ports = opt.server_mode ? std::span<const std::uint16_t>(kServerPorts) : std::span<const std::uint16_t>();
    HeaderList send{{"accept", "application/json, text/*;q=0.9, */*;q=0.5"}};
    for (const auto& [k0, v] : headers) {
        const std::string k = to_lower_ascii(py_strip(k0));
        if (forbidden_header(k) || !valid_header_name(k) || k == "user-agent") continue;
        if (v.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos) return std::unexpected(action_error("A header value contains a line break."));
        header_set(send, k, v);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<std::int64_t>(opt.timeout * 1000));
    std::string current(url);
    std::optional<std::string> body = content;
    netclient::Policy policy = netclient::Policy::public_only();
    policy.allowed_ports.assign(ports.begin(), ports.end());
    policy.allowed_methods = {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD"};
    if (opt.allow_local && pin->literal) {
        policy.trusted_origins.push_back(netclient::Origin{pin->scheme, pin->host, pin->port});
    }
    netclient::ClientOptions co;
    co.user_agent = "Astrala-Actions/1";
    co.resolver = net.resolver;
    co.test = net.test;
    const netclient::Client client(policy, co);
    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        auto checked = netclient::check_url(current, ports);
        if (!checked) return std::unexpected(action_error(checked.error().message));
        auto host = netclient::normalize_host(checked->host, netclient::HostRules::strict);
        if (!host) return std::unexpected(action_error(host.error().message));
        if (checked->scheme != pin->scheme || host->name != pin->host || checked->port != pin->port)
            return std::unexpected(action_error("Requests may only go to the connection's own host."));
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) return std::unexpected(action_error("The request timed out."));
        netclient::Request req;
        req.method = verb;
        req.url = current;
        for (const auto& [k, v] : send) req.headers.push_back({k, v});
        if (body) req.body = *body;
        netclient::Limits limits;
        limits.follow_redirects = false;
        limits.max_redirects = 0;
        limits.total_timeout = left;
        limits.connect_timeout = std::min(left, std::chrono::milliseconds(10'000));
        // Body: the raw bytes, capped; gzip / deflate inflated piece by piece with an output cap (read_capped).
        std::string raw, out;
        bool truncated = false, ended = false, bad_encoding = false, inflate_error = false;
        std::string enc;
        std::unique_ptr<Inflater> inflater;
        bool first = true;
        int status = 0;
        netclient::ResponseHead head_copy;
        netclient::StreamHandlers h;
        h.on_head = [&](const netclient::ResponseHead& head) {
            status = head.status;
            head_copy.headers = head.headers;
            const bool redirect = (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) &&
                                  head.header("location").has_value() && hop < kMaxRedirects;
            if (redirect || verb == "HEAD") return false;
            enc = to_lower_ascii(py_strip(head.header("content-encoding").value_or("identity")));
            if (enc.empty() || enc == "identity") return true;
            if (enc == "gzip" || enc == "x-gzip") inflater = std::make_unique<Inflater>(16 + MAX_WBITS);
            else if (enc == "deflate") inflater = std::make_unique<Inflater>(-MAX_WBITS);
            else {
                bad_encoding = true;
                return false;
            }
            return true;
        };
        h.on_data = [&](std::span<const char> chunk) {
            if (!inflater) {
                const std::size_t room = opt.max_bytes - out.size();
                if (chunk.size() > room) {
                    out.append(chunk.data(), room);
                    truncated = true;
                    return false;
                }
                out.append(chunk.data(), chunk.size());
                return true;
            }
            if (first && enc == "deflate" && !chunk.empty() && (static_cast<unsigned char>(chunk[0]) & 0x0F) == 8)
                inflater = std::make_unique<Inflater>(MAX_WBITS);   // zlib-wrapped deflate (what most servers send)
            first = false;
            if (!inflater->ok() || !inflater->feed(chunk, out, opt.max_bytes, ended)) {
                inflate_error = true;
                return false;
            }
            if (out.size() > opt.max_bytes) {
                out.resize(opt.max_bytes);
                truncated = true;
                return false;
            }
            return !ended;
        };
        auto r = client.stream(req, limits, h, stop);
        if (bad_encoding)
            return std::unexpected(action_error(std::format("The response uses a content encoding that is not accepted ({}).", cp_head(enc, 20))));
        if (inflate_error) return std::unexpected(action_error("The response could not be decompressed."));
        if (!r) {
            const auto& e = r.error();
            if (e.code == "timeout" || e.code == "stalled") return std::unexpected(action_error("The request timed out."));
            if (e.code == "cancelled") return std::unexpected(action_error("The request was cancelled."));
            if (e.code == "blocked" || e.code == "invalid") return std::unexpected(action_error(e.message));
            if (status != 0) return std::unexpected(action_error("The response could not be read (ReadError)."));
            return std::unexpected(action_error("The host could not be reached (ConnectError)."));
        }
        const auto location = r->header("location");
        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && location && hop < kMaxRedirects) {
            const std::string nxt = netclient::url_join(current, py_strip(*location));
            bool same = false;
            if (auto o = url_origin(nxt)) same = *o == *pin && std::ranges::none_of(nxt, [](char c) { return static_cast<unsigned char>(c) < 33; });
            if (same) {
                current = nxt;
                if (status == 303 || ((status == 301 || status == 302) && verb == "POST")) {
                    verb = "GET";
                    body.reset();
                    std::erase_if(send, [](const auto& kv) { return kv.first == "content-type"; });
                }
                continue;
            }
            HttpResult res;
            res.url = current;
            res.status = status;
            res.headers = {{"location", "(another host)"}};
            res.redirect_refused = true;
            return res;
        }
        HttpResult res;
        res.url = current;
        res.status = r->status;
        for (const auto& hd : r->headers) {
            bool found = false;
            for (auto& [k, v] : res.headers) {
                if (k == hd.name) {
                    v += ", " + hd.value;
                    found = true;
                }
            }
            if (!found) res.headers.emplace_back(hd.name, hd.value);
        }
        res.body = std::move(out);
        res.truncated = truncated;
        return res;
    }
    return std::unexpected(action_error("Too many redirects."));
}

// ------------------------------------------------------------------------------------------------ secrets

SecretResolver::~SecretResolver() {
    for (auto& v : values_) wipe_string(v);
}

Result<std::string> SecretResolver::one(std::string_view tmpl) {
    std::string out;
    std::size_t i = 0;
    for (const auto& ref : find_secret_refs(tmpl)) {
        out.append(tmpl.substr(i, ref.begin - i));
        auto secret = vault_.get(scope_, owner_, ref.name, actor_, purpose_);
        if (!secret) {
            wipe_string(out);
            return std::unexpected(action_error(secret.error().message));
        }
        remember(secret->reveal());
        out.append(secret->reveal());
        i = ref.end;
    }
    out.append(tmpl.substr(std::min(i, tmpl.size())));
    return out;
}

void SecretResolver::remember(std::string_view raw) {
    if (raw.empty()) return;
    if (!maskable(raw)) unmasked_ = true;
    if (std::ranges::find(values_, raw) == values_.end()) values_.emplace_back(raw);
}

std::string SecretResolver::mask(std::string_view text) const { return feat_actions::mask(text, values_); }

// ------------------------------------------------------------------------------------------------ OAuth2 token cache

std::optional<TokenCache::Entry> TokenCache::get(std::string_view cid) const {
    std::scoped_lock l(mu_);
    for (const auto& [k, e] : entries_)
        if (k == cid) return e;
    return std::nullopt;
}
void TokenCache::put(std::string cid, Entry e) {
    std::scoped_lock l(mu_);
    for (auto& [k, v] : entries_) {
        if (k == cid) {
            wipe_string(v.token);
            v = std::move(e);
            return;
        }
    }
    entries_.emplace_back(std::move(cid), std::move(e));
    if (entries_.size() > kTokenCacheMax) {
        wipe_string(entries_.front().second.token);
        entries_.erase(entries_.begin());
    }
}
void TokenCache::drop(std::string_view cid) {
    std::scoped_lock l(mu_);
    std::erase_if(entries_, [&](auto& kv) {
        if (kv.first != cid) return false;
        wipe_string(kv.second.token);
        return true;
    });
}
void TokenCache::clear() {
    std::scoped_lock l(mu_);
    for (auto& kv : entries_) wipe_string(kv.second.token);
    entries_.clear();
}
TokenCache& token_cache() {
    static TokenCache cache;
    return cache;
}

namespace {

Result<std::string> oauth_token(const Net& net, const Json& conn, SecretResolver& res, bool server_mode, std::stop_token stop) {
    const Json& auth = conn["auth"];
    auto secret = res.one(auth["client_secret"].string_or(""));
    if (!secret) return std::unexpected(secret.error());
    const std::string fp = crypto::sha256_hex(std::format("{}|{}|{}|{}", auth["token_url"].string_or(""), auth["client_id"].string_or(""),
                                                          *secret, auth["scope"].string_or("")));
    const std::string cid(conn["id"].string_or(""));
    if (auto cached = token_cache().get(cid); cached && cached->fingerprint == fp && cached->expires > now_unix() + 30) {
        res.remember(cached->token);
        wipe_string(*secret);
        return cached->token;
    }
    encoding::Pairs form{{"grant_type", "client_credentials"}};
    if (auth["scope"].truthy()) form.emplace_back("scope", auth["scope"].str());
    std::string basic = base64_encode(percent_encode(auth["client_id"].string_or(""), "") + ":" + percent_encode(*secret, ""));
    wipe_string(*secret);
    res.remember(basic);
    HttpOptions o;
    o.allow_local = conn["allow_local"].truthy();
    o.server_mode = server_mode;
    o.timeout = conn["timeout"].truthy() ? conn["timeout"].double_or(20) : 20.0;
    o.max_bytes = kOauthMaxBytes;
    HeaderList h{{"authorization", "Basic " + basic}, {"content-type", "application/x-www-form-urlencoded"}};
    auto r = guarded_request(net, "POST", auth["token_url"].string_or(""), h, encoding::build_query(form), o, stop);
    wipe_string(h.front().second);
    wipe_string(basic);
    if (!r) return std::unexpected(r.error());
    auto data = Json::parse(r->body.empty() ? std::string_view("{}") : std::string_view(r->body));
    Json d = data ? std::move(*data) : Json::object();
    const Json token = d.is_object() ? d["access_token"] : Json();
    if (r->status != 200 || !token.is_string() || token.str().empty())
        return std::unexpected(action_error(std::format("The token request failed (HTTP {}).", r->status)));
    res.remember(token.str());
    double ttl = 300;
    if (d["expires_in"].truthy()) {
        const Json& e = d["expires_in"];
        if (e.is_number() || e.is_bool()) ttl = std::trunc(e.double_or(300));
        else if (e.is_string()) {
            std::int64_t v = 0;
            const std::string_view sv = py_strip(e.str());
            auto rr = std::from_chars(sv.data(), sv.data() + sv.size(), v);
            ttl = (rr.ec == std::errc() && rr.ptr == sv.data() + sv.size()) ? static_cast<double>(v) : 300;
        }
    }
    ttl = std::min(std::max(ttl, 30.0), 86400.0);
    token_cache().put(cid, TokenCache::Entry{token.str(), now_unix() + ttl, fp});
    return token.str();
}

Result<BuiltRequest> apply_auth(const Net& net, const Json& conn, BuiltRequest req, SecretResolver& res, bool server_mode, std::stop_token stop) {
    for (const auto& [k, v] : conn["headers"].members()) {
        auto val = res.one(py_str(v));
        if (!val) return std::unexpected(val.error());
        header_set(req.headers, k, std::move(*val));
    }
    const Json& auth = conn["auth"];
    const std::string t(auth["type"].string_or("none"));
    if (t == "api_key") {
        auto value = res.one(auth["value"].string_or(""));
        if (!value) return std::unexpected(value.error());
        if (auth["in"] == Json("query")) {
            req.url += (req.url.find('?') != std::string::npos ? "&" : "?") +
                       encoding::build_query({{std::string(auth["name"].string_or("api_key")), *value}});
        } else {
            header_set(req.headers, auth["name"].string_or("X-API-Key"), *value);
        }
        wipe_string(*value);
    } else if (t == "bearer") {
        auto value = res.one(auth["value"].string_or(""));
        if (!value) return std::unexpected(value.error());
        header_set(req.headers, "authorization", "Bearer " + *value);
        wipe_string(*value);
    } else if (t == "basic") {
        auto pw = res.one(auth["password"].string_or(""));
        if (!pw) return std::unexpected(pw.error());
        std::string raw = std::format("{}:{}", auth["username"].string_or(""), *pw);
        std::string enc = base64_encode(raw);
        wipe_string(raw);
        wipe_string(*pw);
        res.remember(enc);
        header_set(req.headers, "authorization", "Basic " + enc);
        wipe_string(enc);
    } else if (t == "oauth2_cc") {
        auto tok = oauth_token(net, conn, res, server_mode, stop);
        if (!tok) return std::unexpected(tok.error());
        header_set(req.headers, "authorization", "Bearer " + *tok);
        wipe_string(*tok);
    }
    return req;
}

void wipe_headers(HeaderList& h) {
    for (auto& [k, v] : h) wipe_string(v);
}

}   // namespace

Result<Json> execute(Vault& vault, const Net& net, const Json& conn, const Json& action, const Json& args, std::string_view actor,
                     bool server_mode, std::stop_token stop) {
    const bool deployment = conn["scope"] == Json("deployment");
    SecretResolver res(vault, deployment ? "deployment" : "user", deployment ? std::string("*") : std::string(conn["user_id"].string_or("")),
                       std::string(actor), std::format("action {}", action["name"].string_or("")));
    auto req = build_request(action, conn, args);
    if (!req) return std::unexpected(req.error());
    const auto t0 = std::chrono::steady_clock::now();
    auto full = apply_auth(net, conn, std::move(*req), res, server_mode, stop);
    if (!full) return std::unexpected(action_error(res.mask(full.error().message)));
    HttpOptions o;
    o.allow_local = conn["allow_local"].truthy();
    o.server_mode = server_mode;
    o.timeout = conn["timeout"].truthy() ? conn["timeout"].double_or(20) : 20.0;
    o.max_bytes = conn["max_bytes"].truthy() ? static_cast<std::size_t>(std::max<std::int64_t>(conn["max_bytes"].int_or(1 << 20), 0)) : (1u << 20);
    auto r = guarded_request(net, full->method, full->url, full->headers, full->content, o, stop);
    if (!r) {
        wipe_headers(full->headers);
        return std::unexpected(action_error(res.mask(r.error().message)));
    }
    const double duration = std::round(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * 1000) / 1000;
    const std::string raw = text::repair_utf8(r->body);
    const std::string ctype = to_lower_ascii(r->header("content-type"));
    std::string txt = raw;
    if (r->redirect_refused) {
        txt = std::format("HTTP {}: the server redirected to another host; the redirect was not followed.", r->status);
    } else if (ctype.find("json") != std::string::npos || raw.starts_with('{') || raw.starts_with('[')) {
        if (auto data = Json::parse(raw)) {
            Json d = std::move(*data);
            bool ok = true;
            if (action["extract"].truthy()) {
                auto e = extract(d, action["extract"].str());
                if (!e) {
                    wipe_headers(full->headers);
                    return std::unexpected(e.error());
                }
                d = std::move(*e);
            }
            if (ok) txt = python_json_dumps(d, PythonDumpOptions{.ensure_ascii = false, .indent = 1});
        }
    }
    txt = res.mask(txt);
    const std::size_t limit = static_cast<std::size_t>(std::max<std::int64_t>(action["max_chars"].truthy() ? action["max_chars"].int_or(4000) : 4000, 0));
    if (const std::size_t n = cp_len(txt); n > limit) txt = cp_head(txt, limit) + std::format("\n[truncated {} characters]", n - limit);
    if (r->truncated) txt += "\n[the response was larger than the size limit and was cut]";
    const bool ok = r->status >= 200 && r->status < 300;
    Json shown = Json::object();
    const std::string auth_name = to_lower_ascii(conn["auth"]["name"].string_or(""));
    for (const auto& [k, v] : full->headers) {
        const std::string l = to_lower_ascii(k);
        shown.set(k, (l == "authorization" || l == "cookie" || (!auth_name.empty() && auth_name == l)) ? std::string("****") : res.mask(v));
    }
    const std::string body_text = text::repair_utf8(full->content.value_or(""));
    Json out = Json::object({{"ok", ok}, {"status", r->status}, {"duration", duration}, {"unmasked_secret", res.unmasked()},
                             {"request", Json::object({{"method", full->method}, {"url", res.mask(full->url)}, {"headers", shown},
                                                       {"body", cp_head(res.mask(body_text), 4000)}})},
                             {"response", Json::object({{"status", r->status}, {"content_type", cp_head(ctype, 100)},
                                                        {"body", cp_head(res.mask(raw), 20'000)}, {"truncated", r->truncated}})},
                             {"text", ok ? txt : std::format("HTTP {} error.\n{}", r->status, txt)}});
    wipe_headers(full->headers);
    wipe_string(full->url);
    return out;
}

}   // namespace astrala::feat_actions
