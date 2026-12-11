// Feature "authx" (order 11): single sign-on, invitations, registration, TOTP enrolment, API-key management
// (astrala/auth/routes.py, astrala/auth/oidc.py) and the Llama-app import (/api/migrate/llama of server.py,
// astrala/migrate.py; the startup import of server.py's lifespan).
//
// Policy: astrala/auth/routes.py has no POLICY list; access.POLICY (the core's base table) already classifies these
// paths (^/auth/ public, ^/api/me(/|$) user, ^/api/admin/ admin, ^/api/migrate/ admin), so kPolicy is empty.
// Schema: identities, invitations and oidc_states are tables of astrala/auth/schema.py, applied by the sign-in
// package (feature "auth", order 10) before this feature; no schema step of its own (no duplicate DDL).
#include <array>
#include <cstdlib>
#include <ctime>
#include <format>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>

#include "account_routes.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "astrala/app/pipeline.hpp"
#include "migrate.hpp"
#include "oidc.hpp"
#if ASTRALA_AX_HAVE_LOCALMODELS
#include "astrala/feat_localmodels/presets.hpp"
#include "astrala/feat_providers/manager.hpp"
#endif

namespace {

using astrala::Json;
using astrala::app::Context;
using astrala::app::HandlerResult;
using astrala::app::Services;

std::string home_dir() {
    const char* h = std::getenv("HOME");
    return h != nullptr ? std::string(h) : std::string();
}

astrala::feat_authx::llama::Locations locations(const Services& svc) { return {home_dir(), svc.paths().lora}; }

// The local-models package's Presets (the only models.ini writer), looked up when the import runs. Without that
// package there is no presets store and the import cannot run (error "unavailable").
astrala::feat_authx::llama::PresetSink preset_sink(const Services& svc) {
    astrala::feat_authx::llama::PresetSink sink;
#if ASTRALA_AX_HAVE_LOCALMODELS
    auto presets = svc.find<astrala::feat_localmodels::Presets>();
    if (!presets) return sink;
    sink.has = [presets](std::string_view section) { return presets->has(section); };
    sink.ensure = [presets](std::string_view section, const astrala::ini::Pairs& values, std::string_view comment) {
        return presets->ensure(section, values, comment);
    };
    sink.update = [presets](std::string_view section, const astrala::ini::Pairs& values) {
        Json patch = Json::object();
        for (const auto& [k, v] : values) patch.set(k, Json(v));
        return presets->update(section, patch);
    };
#else
    (void)svc;
#endif
    return sink;
}

// server.py: manager._models_at = 0 (the model list is rebuilt on its next read).
void refresh_models(const Services& svc) {
#if ASTRALA_AX_HAVE_LOCALMODELS
    if (auto manager = svc.find<astrala::feat_providers::ProviderManager>()) manager->invalidate_models();
#else
    (void)svc;
#endif
}

std::mutex g_import_mutex;   // one Llama import at a time (route and startup)

std::string today() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#if ASTRALA_WINDOWS
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::array<char, 16> buf{};
    return std::string(buf.data(), std::strftime(buf.data(), buf.size(), "%Y-%m-%d", &tm));
}

// server.py migrate_run's body: run, remember the date, publish the summary. Errors are values.
astrala::Result<Json> import_llama(Services& svc) {
    std::scoped_lock lock(g_import_mutex);
    auto r = astrala::feat_authx::llama::run(locations(svc), preset_sink(svc));
    if (!r) return r;
    if (auto st = svc.settings().set_config("llama_app_imported", Json(today())); !st) return std::unexpected(st.error());
    Json summary = Json::object({{"added", (*r)["added"]}, {"updated", (*r)["updated"]}, {"copied", (*r)["copied"]},
                                 {"unresolved", (*r)["unresolved"]}});
    svc.status().set("migration", summary);
    refresh_models(svc);
    return summary;
}

astrala::Status install(astrala::app::Routes& routes, Services& svc) {
    using namespace astrala;
    // The sign-in package (order 10) provides its concrete AuthCore; this package builds on it.
    auto core = svc.find<feat_auth::AuthCore>();
    if (!core) return fail("unavailable", "authx needs the sign-in package (feature \"auth\") in this build");
    auto oidc = std::make_shared<feat_authx::OIDC>(svc.config(), svc.db(), core->users(), feat_authx::OIDC::Options{});
    app::Log* log = &svc.log();
    oidc->set_logger([log](app::LogLevel level, std::string_view message) { log->write(level, "astrala.auth", message); });
    if (auto st = svc.provide<feat_authx::OIDC>(oidc); !st) return st;   // Services keeps it alive for the server's life
    if (auto st = feat_authx::install_routes(routes, *core, *oidc); !st) return st;

    Services* s = &svc;
    if (auto st = routes.get("/api/migrate/llama", [s](Context&) -> HandlerResult {
            const Json imported = s->settings().config()["llama_app_imported"];
            return app::Reply(app::JsonReply{Json::object({{"available", Json(feat_authx::llama::available(home_dir()))},
                                                           {"imported", imported},
                                                           {"last", s->status().get("migration")}}),
                                             200, {}});
        }); !st) return st;
    return routes.post("/api/migrate/llama", [s](Context&) -> HandlerResult {
        if (!feat_authx::llama::available(home_dir())) {
            return std::unexpected(app::http_error(404, "No Llama app configuration was found on this Mac."));
        }
        auto r = import_llama(*s);
        // Python: an exception out of migrate.run (no presets store, an ini file that is not UTF-8, a write
        // error) is an unhandled 500 "Internal Server Error"; the reason goes to the log only.
        if (!r) {
            s->log().write(app::LogLevel::error, "astrala.migrate", std::format("Llama import failed: {}", r.error().message));
            return app::Reply(app::RawReply{500, "text/plain; charset=utf-8", {}, std::string("Internal Server Error")});
        }
        return app::Reply(app::JsonReply{std::move(*r), 200, {}});
    });
}

// server.py lifespan: the one-time import when the Llama app's configuration exists and was never imported.
astrala::Status startup(Services& svc) {
    if (svc.settings().config()["llama_app_imported"].truthy() || !astrala::feat_authx::llama::available(home_dir())) return {};
    if (auto r = import_llama(svc); !r) {
        svc.status().set("migration", Json::object({{"error", Json(r.error().code + ": " + r.error().message)}}));
    }
    return {};
}

}   // namespace

// The accessor the generated feature table calls (ARCHITECTURE §5).
const astrala::app::Feature& astrala_feature_authx();
const astrala::app::Feature& astrala_feature_authx() {
    // server.py line 71: datamigrate.run() before the store and the database are opened (Orrery 2.x folder).
    static const bool registered = [] {
        astrala::app::add_before_database("authx", 11, [](const astrala::app::Paths& p) -> astrala::Status {
            auto r = astrala::feat_authx::orrery::run(p.data);
            if (!r) return astrala::fail("io", std::format("could not upgrade the Orrery 2 data folder {}: {}", p.data, r.error().message));
            return {};
        });
        return true;
    }();
    (void)registered;
    static constexpr std::string_view kNeeds[] = {"auth"};
    static const astrala::app::Feature feature{
        .name = "authx",
        .order = 11,
        .policy = {},
        .schema = {},
        .install = install,
        .startup = startup,
        .shutdown = {},
        .maintenance = {},
        .critical = true,   // single sign-on, TOTP, seats: required when built (core.md "Item 33")
        .needs = kNeeds,
    };
    return feature;
}
