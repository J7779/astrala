// The three features of this library (ARCHITECTURE §5 order): engines 107, appx 119, license 127. POLICY and SCHEMA
// are copied verbatim from astrala/features/engines.py, appx.py, license.py (plus astrala/rules.py's SCHEMA, which
// features/engines.py applies through permrules.ensure_schema before writing audit rows).
#include <cstdlib>

#include "appx.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "engines.hpp"
#include "features.hpp"
#include "license_feature.hpp"

namespace {

using astrala::app::kAnyMethod;
using astrala::app::kReadMethods;
using astrala::app::Method;
using astrala::app::methods;
using astrala::app::PolicyRule;
using astrala::app::Role;
using astrala::app::SchemaStep;

constexpr PolicyRule kEnginesPolicy[] = {
    {kAnyMethod, R"(^/api/engines(/|$))", Role::admin},
};
constexpr SchemaStep kEnginesSchema[] = {
    {R"(
CREATE TABLE IF NOT EXISTS engine_history (
    id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, user_id TEXT, component TEXT NOT NULL,
    from_version TEXT, to_version TEXT, result TEXT, detail TEXT);
CREATE INDEX IF NOT EXISTS engine_history_ts ON engine_history(ts);
)", {}, {}, {}},
    {R"(
CREATE TABLE IF NOT EXISTS permission_rules (
    id INTEGER PRIMARY KEY AUTOINCREMENT, user_id TEXT NOT NULL, effect TEXT NOT NULL, tool TEXT NOT NULL,
    pattern TEXT NOT NULL, created REAL NOT NULL);
CREATE INDEX IF NOT EXISTS permission_rules_user ON permission_rules(user_id);
CREATE TABLE IF NOT EXISTS audit_log (
    id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, user_id TEXT, session_id TEXT, agent_id TEXT, tool TEXT,
    source TEXT, arguments TEXT, decision TEXT, how TEXT, ok INTEGER, duration REAL, result_size INTEGER, cwd TEXT);
CREATE INDEX IF NOT EXISTS audit_log_user_ts ON audit_log(user_id, ts);
)", {}, {}, {}},
};

constexpr PolicyRule kAppxPolicy[] = {
    {kReadMethods, R"(^/sw\.js$)", Role::public_},
    {kReadMethods, R"(^/lock$)", Role::public_},
    {methods(Method::put), R"(^/api/appx/lock$)", Role::admin},
    {kAnyMethod, R"(^/api/appx/lock(/(unlock|lock|activity))?$)", Role::user},
    {kAnyMethod, R"(^/api/appx/launcher$)", Role::admin},
    {kAnyMethod, R"(^/api/appx/(prefs|nav|badges|palette)$)", Role::user},
};
constexpr SchemaStep kAppxSchema[] = {
    {R"(
CREATE TABLE IF NOT EXISTS appx_prefs (
    user_id TEXT PRIMARY KEY,
    data    TEXT NOT NULL,
    updated REAL NOT NULL
);
)", {}, {}, {}},
};

constexpr PolicyRule kLicensePolicy[] = {
    {kReadMethods, R"(^/api/license$)", Role::user},
    {static_cast<astrala::app::MethodSet>(methods(Method::post) | methods(Method::del)), R"(^/api/license$)", Role::admin},
    {kReadMethods, R"(^/api/license/machine$)", Role::admin},
};

std::optional<std::string> getenv_string(std::string_view n) {
    const std::string name(n);
    const char* v = std::getenv(name.c_str());   // NOLINT(concurrency-mt-unsafe): read-only after start
    return v ? std::optional<std::string>(v) : std::nullopt;
}

astrala::Status install_engines(astrala::app::Routes& routes, astrala::app::Services& svc) {
    auto eng = std::make_shared<astrala::appmgmt::Engines>(svc, getenv_string);
    if (auto st = svc.provide<astrala::appmgmt::Engines>(eng); !st) return st;
    eng->publish_runtime_status();
    return astrala::appmgmt::install_engines_routes(routes, svc, eng);
}

astrala::Status install_appx(astrala::app::Routes& routes, astrala::app::Services& svc) {
    auto lock = std::make_shared<astrala::appmgmt::AppLock>(svc);
    if (auto st = svc.provide<astrala::appmgmt::AppLock>(lock); !st) return st;
    std::shared_ptr<astrala::appmgmt::AppxOptions> options = svc.find<astrala::appmgmt::AppxOptions>();
    if (!options) options = std::make_shared<astrala::appmgmt::AppxOptions>(astrala::appmgmt::default_appx_options());
    return astrala::appmgmt::install_appx_routes(routes, svc, lock, options);
}

astrala::Status install_license(astrala::app::Routes& routes, astrala::app::Services& svc) {
    auto cfg = astrala::appmgmt::build_key_config(svc.paths().root, astrala::appmgmt::process_env());
    for (const auto& e : cfg.errors) svc.log().write(astrala::app::LogLevel::warning, "astrala.license", "licence keys: " + e);
    auto service = std::make_shared<astrala::appmgmt::LicenseService>(svc, std::move(cfg), astrala::appmgmt::process_env());
    if (auto st = svc.provide<astrala::appmgmt::LicenseService>(service); !st) return st;
    // One gate slot: the app lock first (Python's LockGate is the outer middleware), then the licence gate.
    std::shared_ptr<astrala::appmgmt::AppLock> lock = svc.find<astrala::appmgmt::AppLock>();
    if (auto st = svc.set_request_gate([lock, service](const astrala::app::Context& ctx) -> std::optional<astrala::app::JsonReply> {
            if (lock)
                if (auto r = lock->gate(ctx)) return r;
            return service->gate(ctx);
        }); !st) return st;
    if (lock)
        if (auto st = svc.set_response_gate([lock](const astrala::app::Context& ctx) { return lock->page_gate(ctx); }); !st) return st;
    // _wrap_users: every account creation / re-enable takes a seat (server mode; feat_auth's Users consults this).
    std::weak_ptr<astrala::appmgmt::LicenseService> weak = service;
    astrala::app::Services* s = &svc;
    svc.add_before_seat([weak, s](const astrala::Json&) -> std::optional<astrala::app::Refusal> {
        auto l = weak.lock();
        if (!l) return std::nullopt;
        std::int64_t admins = 0;
        if (auto row = s->db().one("SELECT COUNT(*) AS n FROM users WHERE role='admin' AND disabled=0 AND email IS NOT NULL", {});
            row && *row)
            admins = (**row)["n"].as_int().value_or(0);
        auto st = l->check_new_seat(admins);
        l->invalidate();   // seats in use change (Python invalidates after create / update)
        if (st) return std::nullopt;
        return astrala::app::Refusal{st.error().status, st.error().message};
    });
    // _wrap_manager / _wrap_generators: a model load or a generation is refused (402 LicenseRequired) while the
    // licence blocks. Python checks only blocked(); features are not gated yet (LicenseService.has is unused).
    svc.add_before_start([weak](std::string_view, const astrala::Json&) -> std::optional<astrala::app::Refusal> {
        auto l = weak.lock();
        if (l && l->blocked()) return astrala::app::Refusal{402, l->refusal()};
        return std::nullopt;
    });
    return astrala::appmgmt::install_license_routes(routes, service);
}

astrala::Status startup_license(astrala::app::Services& svc) {
    auto service = svc.find<astrala::appmgmt::LicenseService>();
    if (!service) return {};
    std::weak_ptr<astrala::appmgmt::LicenseService> weak = service;
    svc.agent().add_before_run([weak](const astrala::Json&) -> astrala::Status {
        auto s = weak.lock();
        if (s && s->blocked()) return astrala::fail("license_required", s->refusal(), 402);
        return {};
    });
    (void)service->state(true);   // records the first run
    return {};
}

}   // namespace

namespace astrala::appmgmt {

const app::Feature& engines_feature() {
    static const app::Feature f{.name = "engines", .order = 107, .policy = kEnginesPolicy, .schema = kEnginesSchema,
                                .install = install_engines, .startup = {}, .shutdown = {}, .maintenance = {}};
    return f;
}

const app::Feature& appx_feature() {
    static const app::Feature f{.name = "appx", .order = 119, .policy = kAppxPolicy, .schema = kAppxSchema,
                                .install = install_appx, .startup = {}, .shutdown = {}, .maintenance = {},
                                .critical = true};   // provides the app lock the licence gate looks up
    return f;
}

const app::Feature& license_feature() {
    static const app::Feature f{.name = "license", .order = 127, .policy = kLicensePolicy, .schema = {},
                                .install = install_license, .startup = startup_license, .shutdown = {}, .maintenance = {},
                                .critical = true};   // the licence gate
    return f;
}

}   // namespace astrala::appmgmt

astrala::app::FeatureSet astrala_features_appmgmt();
astrala::app::FeatureSet astrala_features_appmgmt() {
    static const astrala::app::Feature* const all[] = {&astrala::appmgmt::engines_feature(), &astrala::appmgmt::appx_feature(),
                                                       &astrala::appmgmt::license_feature()};
    return all;
}
