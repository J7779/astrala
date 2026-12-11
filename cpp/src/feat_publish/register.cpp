// Features of the publish package (ARCHITECTURE §5): "publish" (order 50: astrala/publish.py install(), its SCHEMA,
// the account and agent-deletion listeners, Services::set_publisher) and "lanserve" (109: astrala/features/lanserve.py
// with its POLICY verbatim; the listener itself is lanserve.cpp).
#if !ASTRALA_WINDOWS
#include <arpa/inet.h>
#endif

#include <algorithm>
#include <array>
#include <cstdlib>
#include <format>
#include <memory>
#include <mutex>
#include <span>

#include "astrala/app/errors.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_publish/lanserve.hpp"
#include "astrala/feat_publish/publish.hpp"
#include "internal.hpp"

namespace astrala::feat_publish {
namespace {

using app::Feature;
using app::HandlerResult;
using app::PolicyRule;
using app::Role;
using app::SchemaStep;

constexpr std::string_view kSchemaSql =
#include "schema.sql.inc"
    ;
constexpr SchemaStep kPublishSchema[] = {{kSchemaSql, {}, {}, {}}};
// features/lanserve.POLICY, verbatim.
constexpr PolicyRule kLanPolicy[] = {{app::kAnyMethod, R"(^/api/lanserve(/|$))", Role::admin}};

double wall_clock() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// Services::publisher(): web keys for the core's body limit and other packages.
class PublisherImpl final : public app::Publisher {
public:
    explicit PublisherImpl(std::shared_ptr<PublishStore> store) : store_(std::move(store)) {}
    Result<app::Principal> authenticate(std::string_view web_key) override {
        auto a = store_->authenticate(web_key);
        if (!a) return fail(a.error().status == 429 ? "rate_limited" : "unauthorized", a.error().message, a.error().status);
        app::Principal p;
        p.id = a->key["created_by"].is_string() ? a->key["created_by"].str() : std::string();
        p.role = Role::public_;
        p.via = app::Via::web_key;
        app::KeyScope scope;
        scope.key_id = a->key_id();
        scope.agent_id = a->agent_id();
        for (const Json& o : a->key["allowed_origins"].items())
            if (o.is_string()) scope.origins.push_back(o.str());
        scope.requests_per_minute = a->key["rate_per_min"].int_or(kDefaultRatePerMin);
        if (a->key["quota_tokens_day"].truthy()) scope.tokens_per_day = a->key["quota_tokens_day"].int_or(0);
        p.key = std::move(scope);
        return p;
    }

private:
    std::shared_ptr<PublishStore> store_;
};

app::Handler bind_route(const std::shared_ptr<PublishApi>& api, HandlerResult (PublishApi::*fn)(app::Context&)) {
    return [api, fn](app::Context& ctx) { return ((*api).*fn)(ctx); };
}

Status install_publish(app::Routes& routes, app::Services& svc) {
    auto store = std::make_shared<PublishStore>(svc.db(), wall_clock);
    auto api = std::make_shared<PublishApi>(svc, store);
    if (auto st = svc.provide<PublishStore>(store); !st) return st;
    if (auto st = svc.provide<PublishApi>(api); !st) return st;
    if (auto st = svc.set_publisher(std::make_shared<PublisherImpl>(store)); !st) return st;
    // users.on_account_off: disabled or deleted = offline at once; a deletion also disables the keys.
    std::weak_ptr<PublishStore> weak = store;
    svc.auth().on_account_off([weak](std::string_view id) {
        if (auto s = weak.lock()) (void)s->owner_gone(id, false);
    });
    svc.auth().on_account_deleted([weak](std::string_view id) {
        if (auto s = weak.lock()) (void)s->owner_gone(id, true);
    });
    const std::string icons = svc.paths().icons;
    svc.studio().on_deleted([weak, icons](std::string_view id) {
        if (auto s = weak.lock()) s->delete_agent(id, icons);
    });

    using A = PublishApi;
    const app::RouteOptions streaming{.stream = true, .max_body = 0, .streaming_body = false};
    Status st;
    const auto add = [&](app::MethodSet m, std::string_view path, HandlerResult (A::*fn)(app::Context&), app::RouteOptions o = {}) {
        if (st) st = routes.add(m, path, bind_route(api, fn), o);
    };
    const auto M = [](app::Method m) { return app::methods(m); };
    add(M(app::Method::options), "/api/pub/{rest:path}", &A::preflight);
    add(M(app::Method::post), "/api/pub/session", &A::pub_session);
    add(M(app::Method::get), "/api/pub/agent", &A::pub_agent);
    add(M(app::Method::post), "/api/pub/chat", &A::pub_chat, streaming);
    add(M(app::Method::get), "/api/pub/conversations/{cid}", &A::pub_conversation);
    add(M(app::Method::post), "/api/pub/feedback", &A::pub_feedback);
    add(M(app::Method::get), "/a/{slug}", &A::hosted_page);
    add(M(app::Method::get), "/embed/{slug}", &A::embed_page);
    add(M(app::Method::get), "/icons/{name}", &A::icon_file);
    add(M(app::Method::get), "/api/publish/{agent_id}", &A::publish_state);
    add(M(app::Method::post), "/api/publish/{agent_id}/publish", &A::publish_now);
    add(M(app::Method::post), "/api/publish/{agent_id}/rollback", &A::publish_rollback);
    add(M(app::Method::post), "/api/publish/{agent_id}/unpublish", &A::publish_unpublish);
    add(M(app::Method::put), "/api/publish/{agent_id}/settings", &A::publish_settings);
    add(M(app::Method::put), "/api/publish/{agent_id}/host-tools", &A::publish_host_tools);
    add(M(app::Method::get), "/api/publish/{agent_id}/keys", &A::keys_list);
    add(M(app::Method::post), "/api/publish/{agent_id}/keys", &A::keys_create);
    add(M(app::Method::put), "/api/publish/{agent_id}/keys/{key_id}", &A::keys_update);
    add(M(app::Method::del), "/api/publish/{agent_id}/keys/{key_id}", &A::keys_delete);
    add(M(app::Method::post), "/api/publish/{agent_id}/keys/{key_id}/rotate", &A::keys_rotate);
    add(M(app::Method::post), "/api/publish/{agent_id}/icon", &A::icon_upload);
    add(M(app::Method::del), "/api/publish/{agent_id}/icon", &A::icon_delete);
    add(M(app::Method::get), "/api/publish/{agent_id}/overview", &A::publish_overview);
    add(M(app::Method::get), "/api/publish/{agent_id}/sessions/{sid}", &A::publish_session);
    add(M(app::Method::del), "/api/publish/{agent_id}/sessions", &A::publish_sessions_clear);
    if (!st) return st;
    // OPTIONS /v1/{rest:path}: the web-key preflight. WP-10 may own /v1/; a clash is not an error for this package.
    (void)routes.add(M(app::Method::options), "/v1/{rest:path}", bind_route(api, &A::preflight));
    return {};
}

// ------------------------------------------------------------------------------------------------ lanserve

struct LanState {
    std::mutex mu;                          // guards everything below
    std::unique_ptr<lan::LanServer> runner;
    std::optional<std::string> error;
    bool from_env = false;
    Json env;
};

bool loopback_host(std::string_view h) { return h == "127.0.0.1" || h == "localhost" || h == "::1"; }

// _unavailable(svc): server mode, or the main listener is already open to the network (--host not loopback; a token
// is generated then). Mode, host and port come from Services::listen_info() (never from request headers). An explicit
// --token with a loopback host is not in ListenInfo; in token mode every request presents the token, so
// request_flags(ctx).token_ok stands in for Python's ARGS.token.
std::optional<std::string> unavailable(app::Services& svc, const app::Context* ctx) {
    const app::ListenInfo li = svc.listen_info();
    if (svc.config().is_server() || li.server_mode)
        return "Server mode: Astrala is already a network service; published agents are reachable at its address.";
    const bool token = ctx != nullptr && app::request_flags(*ctx).token_ok;
    const std::string host = !li.host.empty() ? li.host : (svc.config().server.host.empty() ? std::string("127.0.0.1") : svc.config().server.host);
    if (token || !loopback_host(host)) return "Astrala was started with --host/--token: the whole app is already open to the network.";
    return std::nullopt;
}

// ARGS.port: the main port actually bound (listen_info), else the configured one (not listening yet).
int main_port(app::Services& svc, const app::Context*) {
    const app::ListenInfo li = svc.listen_info();
    return li.port != 0 ? li.port : svc.config().server.port;
}

Json saved(app::Services& svc) {
    auto v = db::kv_get(svc.db(), "lanserve");
    Json o = v && v->is_object() ? *v : Json::object();
    Json extra = Json::array();
    for (const Json& e : o["extra_hosts"].items()) extra.push_back(e);
    const std::int64_t port = o["port"].truthy() ? o["port"].int_or(lan::kDefaultPort) : lan::kDefaultPort;
    return Json::object({{"enabled", o["enabled"].truthy()}, {"port", port},
                         {"interface", o["interface"].truthy() ? detail::py_str(o["interface"]) : std::string("all")},
                         {"extra_hosts", std::move(extra)}});
}

std::optional<Json> env_request() {
    const std::string raw = detail::lower(detail::py_strip(app::path_env("AGENTS_LAN").value_or("")));
    if (raw.empty() || raw == "0" || raw == "off" || raw == "false" || raw == "no") return std::nullopt;
    Json port;
    if (raw == "1" || raw == "on" || raw == "true" || raw == "yes") port = Json(static_cast<std::int64_t>(lan::kDefaultPort));
    else if (std::ranges::all_of(raw, [](char c) { return c >= '0' && c <= '9'; }) && raw.size() <= 9) port = Json(std::stoll(raw));
    const std::string host(detail::py_strip(app::path_env("AGENTS_LAN_HOST").value_or("all")));
    return Json::object({{"enabled", true}, {"port", port}, {"interface", host}, {"extra_hosts", Json::array()}});
}

bool ipv4_ok(std::string_view v) {
#if ASTRALA_WINDOWS
    // inet_pton(AF_INET) without Winsock: exactly four dot-separated decimal parts of 1..3 digits, each <= 255.
    {
        int parts = 0;
        for (std::string_view part : text::split(v, '.')) {
            if (++parts > 4 || part.empty() || part.size() > 3) return false;
            int n = 0;
            for (const char c : part) {
                if (c < '0' || c > '9') return false;
                n = n * 10 + (c - '0');
            }
            if (n > 255) return false;
        }
        if (parts != 4) return false;
    }
#else
    in_addr a{};
    const std::string s(v);
    if (inet_pton(AF_INET, s.c_str(), &a) != 1) return false;
#endif
    for (std::string_view part : text::split(v, '.'))
        if (part.size() > 1 && part[0] == '0') return false;
    return true;
}

std::expected<Json, app::HttpError> validate(const Json& body, const Json& current, int main) {
    Json out = current;
    if (body.contains("enabled")) out.set("enabled", body["enabled"].truthy());
    if (body.contains("port")) {
        const Json& p = body["port"];
        std::optional<std::int64_t> port;
        if (p.is_int() || p.is_bool()) port = p.int_or(0);
        else if (p.is_number()) port = static_cast<std::int64_t>(p.double_or(0));
        else if (p.is_string()) {
            auto n = text::parse_int<std::int64_t>(text::trim(p.str()));
            if (n) port = *n;
        }
        if (!port) return std::unexpected(app::http_error(400, "The port must be a number."));
        if (*port < 1024 || *port > 65535) return std::unexpected(app::http_error(400, "Choose a port between 1024 and 65535."));
        if (*port == main) return std::unexpected(app::http_error(400, std::format("Port {} is Astrala's own port. Choose another one.", *port)));
        out.set("port", *port);
    }
    if (body.contains("interface")) {
        const std::string iface(detail::py_strip(body["interface"].truthy() ? detail::py_str(body["interface"]) : std::string()));
        if (iface != "all") {
            if (!ipv4_ok(iface))
                return std::unexpected(app::http_error(400, "The interface must be \"all\" or one of this computer's IPv4 addresses."));
            bool mine = iface == "127.0.0.1";
            for (const Json& a : lan::lan_addresses().items())
                if (a["ip"].str() == iface) mine = true;
            if (!mine) return std::unexpected(app::http_error(400, std::format("This computer has no address {}.", iface)));
        }
        out.set("interface", iface);
    }
    if (body.contains("extra_hosts")) {
        const Json& raw = body["extra_hosts"];
        if (!raw.is_array() || raw.size() > lan::kMaxExtraHosts)
            return std::unexpected(app::http_error(400, std::format("Up to {} extra host names.", lan::kMaxExtraHosts)));
        Json names = Json::array();
        for (const Json& item : raw.items()) {
            auto n = lan::clean_name(item);
            if (!n) return std::unexpected(app::http_error(400, std::format("Not a valid host name: {}", detail::cp_prefix(detail::py_str(item), 60))));
            if (!std::ranges::any_of(names.items(), [&n](const Json& x) { return x.str() == *n; })) names.push_back(*n);
        }
        out.set("extra_hosts", std::move(names));
    }
    return out;
}

Status apply(app::Services& svc, LanState& s, const Json& conf) {
    if (!conf["enabled"].truthy()) {
        s.runner->stop();
        return {};
    }
    std::vector<std::string> extra;
    for (const Json& e : conf["extra_hosts"].items()) extra.push_back(e.str());
    return s.runner->start(conf["interface"].str(), static_cast<std::uint16_t>(conf["port"].int_or(lan::kDefaultPort)), std::move(extra), svc);
}

Json agents(app::Services& svc, const Json& urls) {
    const std::array<db::Value, 0> none{};
    auto rows = detail::all(svc.db(), "SELECT agent_id, slug FROM agent_publish WHERE enabled=1 AND live_version IS NOT NULL "
                                      "AND slug IS NOT NULL ORDER BY slug LIMIT 200", none);
    auto store = svc.find<PublishStore>();
    Json out = Json::array();
    if (!rows) return out;
    for (const Json& r : rows->items()) {
        auto a = svc.studio().get(r["agent_id"].str());
        bool page = false;
        if (store) {
            auto k = store->first_key(r["agent_id"].str(), "page");
            page = k && k->has_value();
        }
        Json links = Json::array();
        for (const Json& u : urls.items())
            links.push_back(Json::object({{"base", u}, {"page", std::format("{}/a/{}", u.str(), r["slug"].str())},
                                          {"api", u.str() + "/api/pub/chat"}, {"openai", u.str() + "/v1"}}));
        out.push_back(Json::object({{"agent_id", r["agent_id"]}, {"slug", r["slug"]},
                                    {"name", a && (*a)["name"].truthy() ? (*a)["name"] : r["slug"]}, {"page_enabled", page},
                                    {"links", std::move(links)}}));
    }
    return out;
}

Json status(app::Services& svc, LanState& s, const app::Context* ctx) {
    const auto why = unavailable(svc, ctx);
    const Json conf = s.from_env ? s.env : saved(svc);
    const bool running = s.runner && s.runner->running();
    const Json addresses = why ? Json::array() : lan::lan_addresses();
    const std::optional<std::string> hostname = why ? std::nullopt : lan::local_hostname();
    Json out = Json::object({{"available", !why}, {"reason", why ? Json(*why) : Json()}, {"enabled", conf["enabled"].truthy()},
                             {"running", running}, {"error", s.error ? Json(*s.error) : Json()}, {"from_env", s.from_env},
                             {"port", conf["port"]}, {"interface", conf["interface"]}, {"extra_hosts", conf["extra_hosts"]},
                             {"addresses", addresses}, {"hostname", hostname ? Json(*hostname) : Json()},
                             {"default_port", static_cast<std::int64_t>(lan::kDefaultPort)}, {"main_port", main_port(svc, ctx)},
                             {"allow_list", lan::allow_list()}, {"urls", Json::array()}, {"agents", Json::array()}});
    if (why) return out;
    if (running) {
        if (auto b = s.runner->bound()) {
            std::vector<std::string> hosts;
            if (b->first != "0.0.0.0") hosts.push_back(b->first);
            else
                for (const Json& a : addresses.items()) hosts.push_back(a["ip"].str());
            if (hostname && b->first != "127.0.0.1") hosts.push_back(*hostname);
            for (const Json& h : conf["extra_hosts"].items())
                if (std::ranges::find(hosts, h.str()) == hosts.end()) hosts.push_back(h.str());
            Json urls = Json::array();
            for (const auto& h : hosts) urls.push_back(std::format("http://{}:{}", h, b->second));
            out.set("urls", std::move(urls));
        }
    }
    out.set("agents", agents(svc, out["urls"]));
    return out;
}

Status install_lanserve(app::Routes& routes, app::Services& svc) {
    auto api = svc.find<PublishApi>();
    if (!api) return fail("unavailable", "the publish feature is not installed", 503);
    auto state = std::make_shared<LanState>();
    state->runner = std::make_unique<lan::LanServer>(api);
    if (auto st = svc.provide<LanState>(state); !st) return st;
    // The core consults LanGate only for "lan" requests it accepts itself (it binds none); ours refuses until running.
    if (auto st = svc.provide<app::LanGate>(std::make_shared<lan::CoreLanGate>(nullptr)); !st) return st;
    if (svc.config().is_server()) return {};
    app::Services* s = &svc;
    if (auto st = routes.get("/api/lanserve", [state, s](app::Context& ctx) -> HandlerResult {
            std::lock_guard lock(state->mu);
            return app::Reply(app::JsonReply{status(*s, *state, &ctx), 200, {}});
        });
        !st)
        return st;
    return routes.put("/api/lanserve", [state, s](app::Context& ctx) -> HandlerResult {
        auto body = ctx.json_any();
        if (!body) return std::unexpected(body.error());
        if (!body->is_object()) return std::unexpected(app::validation_error("dict_type", detail::arr({"body"}), "Input should be a valid dictionary", *body));
        std::lock_guard lock(state->mu);
        if (auto why = unavailable(*s, &ctx)) return std::unexpected(app::http_error(409, *why));
        if (state->from_env)
            return std::unexpected(app::http_error(409, "The network listener was set from the command line (ASTRALA_AGENTS_LAN); change it there."));
        auto conf = validate(*body, saved(*s), main_port(*s, &ctx));
        if (!conf) return std::unexpected(conf.error());
        if (auto st = apply(*s, *state, *conf); !st) {
            state->error = st.error().message;
            Json off = *conf;
            off.set("enabled", false);
            (void)db::kv_set(s->db(), "lanserve", off);
            return std::unexpected(app::http_error(409, st.error().message));
        }
        state->error.reset();
        (void)db::kv_set(s->db(), "lanserve", *conf);
        return app::Reply(app::JsonReply{status(*s, *state, &ctx), 200, {}});
    });
}

Status startup_lanserve(app::Services& svc) {
    auto state = svc.find<LanState>();
    if (!state || unavailable(svc, nullptr)) return {};
    std::lock_guard lock(state->mu);
    Json conf;
    if (auto env = env_request()) {
        state->from_env = true;
        state->env = *env;
        conf = *env;
        const Json& p = conf["port"];
        if (!p.truthy() || p.int_or(0) < 1024 || p.int_or(0) > 65535) {
            state->error = "ASTRALA_AGENTS_LAN must be 1 or a port between 1024 and 65535.";
            return {};
        }
    } else {
        conf = saved(svc);
    }
    if (!conf["enabled"].truthy()) return {};
    if (auto st = apply(svc, *state, conf); !st) {
        state->error = st.error().message;
        svc.log().write(app::LogLevel::warning, "astrala.lanserve", "Agents on the network: " + st.error().message);
    } else {
        state->error.reset();
        if (auto b = state->runner->bound())
            svc.log().write(app::LogLevel::warning, "astrala.lanserve",
                            std::format("Published agents are served on the local network at http://{}:{}", b->first, b->second));
    }
    return {};
}

Status shutdown_lanserve(app::Services& svc) {
    if (auto state = svc.find<LanState>()) {
        std::lock_guard lock(state->mu);
        if (state->runner) state->runner->stop();
    }
    return {};
}

const Feature kPublish{.name = "publish", .order = 50, .policy = {}, .schema = kPublishSchema, .install = install_publish,
                       .startup = {}, .shutdown = {}, .maintenance = {}};
const Feature kLanserve{.name = "lanserve", .order = 109, .policy = kLanPolicy, .schema = {}, .install = install_lanserve,
                        .startup = startup_lanserve, .shutdown = shutdown_lanserve, .maintenance = {}};
constexpr std::array<const Feature*, 2> kAll = {&kPublish, &kLanserve};

}   // namespace
}   // namespace astrala::feat_publish

// The accessor the generated feature table calls (ASTRALA_FEATURE_SET).
astrala::app::FeatureSet astrala_features_publish();
astrala::app::FeatureSet astrala_features_publish() { return astrala::feat_publish::kAll; }
