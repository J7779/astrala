// Features of this library: "helpers" (order 5: plugs the HelperHost; the MLX provider was removed with MLX) and "appupdate"
// (order 126: the routes of astrala/features/appupdate.py and its automatic daily check).
#include <cstdlib>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <string>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_helpers/appupdate.hpp"
#include "astrala/feat_helpers/host.hpp"
#include "astrala/proc/sysinfo.hpp"

namespace {

using namespace astrala;
using app::Context;
using app::HandlerResult;
using app::JsonReply;
using app::Method;
using app::PolicyRule;
using app::Reply;
using app::Role;
namespace au = feat_helpers::appupdate;

// ------------------------------------------------------------------------------------------------- helpers

Status helpers_install(app::Routes&, app::Services& svc) {
    feat_helpers::HostOptions o;
    o.root = svc.paths().root;
    o.logs = svc.paths().logs;
    o.work = std::filesystem::path(svc.paths().runtime) / "helpers";
    auto host = std::make_shared<feat_helpers::ProcessHelperHost>(std::move(o));
    if (auto st = svc.set_helpers(host); !st) return st;
    return svc.provide<feat_helpers::ProcessHelperHost>(host);
}

Status helpers_shutdown(app::Services& svc) {
    svc.helpers().stop_all();
    return {};
}

// ----------------------------------------------------------------------------------------------- appupdate

constexpr PolicyRule kAppUpdatePolicy[] = {
    {app::kReadMethods, R"re(^/api/appupdate$)re", Role::user},
    {app::kAnyMethod, R"re(^/api/appupdate(/|$))re", Role::admin},
};

std::optional<std::string> env(const char* name) {
    const char* v = std::getenv(name);
    if (v == nullptr) return std::nullopt;
    return std::string(v);
}

bool bundled() { return env("ASTRALA_BUNDLED").value_or("") == "1"; }

std::shared_ptr<au::Updater> make_updater(app::Services& svc) {
    au::UpdaterOptions o;
    o.db = &svc.db();
    const std::filesystem::path build_file = std::filesystem::path(svc.paths().root) / "resources" / "update_feed.json";
    const app::Config* cfg = &svc.config();
    o.config = [build_file, cfg] {
        au::ConfigSources s;
        if (auto text = fs::read_file(build_file, 1024 * 1024)) {
            if (auto j = Json::parse(*text); j && j->is_object()) s.build = *j;
        }
        s.toml_url = cfg->updates.feed_url;
        s.toml_key = cfg->updates.feed_public_key;
        s.toml_hosts = cfg->updates.feed_download_hosts;
        s.env_url = env("ASTRALA_UPDATE_URL");
        s.env_key = env("ASTRALA_UPDATE_PUBKEY");
        s.env_hosts = env("ASTRALA_UPDATE_DOWNLOAD_HOSTS");
        return au::resolve_config(s);
    };
    const std::string version(svc.version());
    o.fetch = [version](const std::string& url, const std::string& source) {
        return au::fetch_feed(url, source, version, bundled());
    };
    const app::Clock* clock = &svc.clock();
    o.now = [clock] { return clock->now(); };
    o.version = version;
    o.platform = au::platform_key();
    o.os_version = proc::os_version();
    app::Log* log = &svc.log();
    o.log_error = [log](std::string_view m) { log->write(app::LogLevel::error, "astrala.appupdate", m); };
    return std::make_shared<au::Updater>(std::move(o));
}

// features/appupdate.py _body: at most 2048 bytes, a JSON object.
std::expected<Json, app::HttpError> small_body(Context& ctx) {
    auto raw = ctx.bytes(std::size_t{1} << 20);
    if (!raw) return std::unexpected(raw.error());
    if (raw->size() > au::kMaxBody) return std::unexpected(app::http_error(413, "Request too large."));
    auto data = Json::parse(raw->empty() ? std::string_view("{}") : std::string_view(*raw));
    if (!data || !data->is_object()) return std::unexpected(app::http_error(400, "Expected a JSON object."));
    return *data;
}

Reply ok(Json body) { return Reply(JsonReply{std::move(body), 200, {}}); }

Status appupdate_install(app::Routes& routes, app::Services& svc) {
    auto up = make_updater(svc);
    if (auto st = svc.provide<au::Updater>(up); !st) return st;
    au::Updater* u = up.get();
    if (auto st = routes.get("/api/appupdate", [u](Context& ctx) -> HandlerResult {
            return ok(u->status(ctx.me().is_admin()));
        }); !st) return st;
    if (auto st = routes.post("/api/appupdate/check", [u](Context&) -> HandlerResult { return ok(u->check()); }); !st)
        return st;
    if (auto st = routes.post("/api/appupdate/skip", [u](Context& ctx) -> HandlerResult {
            auto data = small_body(ctx);
            if (!data) return std::unexpected(data.error());
            auto r = u->skip((*data)["version"]);
            if (!r) return std::unexpected(app::http_error(r.error().code == "conflict" ? 409 : 400, r.error().message));
            return ok(std::move(*r));
        }); !st) return st;
    if (auto st = routes.post("/api/appupdate/remind", [u](Context&) -> HandlerResult { return ok(u->remind()); }); !st)
        return st;
    return routes.post("/api/appupdate/settings", [u](Context& ctx) -> HandlerResult {
        auto data = small_body(ctx);
        if (!data) return std::unexpected(data.error());
        if (data->size() != 1 || !data->contains("auto") || !(*data)["auto"].is_bool())
            return std::unexpected(app::http_error(400, "The only update setting is 'auto' (true or false)."));
        return ok(u->set_auto((*data)["auto"].bool_or(true)));
    });
}

// features/appupdate.py _start_delay: ASTRALA_UPDATE_AUTO_DELAY seconds, 0..3600, default 120.
std::chrono::milliseconds start_delay() {
    auto v = env("ASTRALA_UPDATE_AUTO_DELAY");
    double d = 120.0;
    if (v) {
        if (auto p = text::parse_double(text::trim(*v))) d = std::min(3600.0, std::max(0.0, *p));
    }
    return std::chrono::milliseconds{static_cast<long long>(d * 1000.0)};
}

Status appupdate_startup(app::Services& svc) {
    auto up = svc.find<au::Updater>();
    if (!up) return {};
    app::Log* log = &svc.log();
    svc.background().every("appupdate", std::chrono::milliseconds{static_cast<long long>(au::kCheckEvery * 1000)},
                           start_delay(), [up, log](std::stop_token) {
                               if (up->due()) (void)up->check(true);
                               (void)log;
                           });
    return {};
}

}   // namespace

const app::Feature& astrala_feature_helpers_core();
const app::Feature& astrala_feature_helpers_core() {
    static const app::Feature f{.name = "helpers", .order = 5, .policy = {}, .schema = {}, .install = helpers_install,
                                .startup = {}, .shutdown = helpers_shutdown, .maintenance = {}};
    return f;
}

const app::Feature& astrala_feature_appupdate();
const app::Feature& astrala_feature_appupdate() {
    static const app::Feature f{.name = "appupdate", .order = 126, .policy = kAppUpdatePolicy, .schema = {},
                                .install = appupdate_install, .startup = appupdate_startup, .shutdown = {},
                                .maintenance = {}};
    return f;
}

app::FeatureSet astrala_features_helpers();
app::FeatureSet astrala_features_helpers() {
    static const app::Feature* const all[] = {&astrala_feature_helpers_core(), &astrala_feature_appupdate()};
    return all;
}
