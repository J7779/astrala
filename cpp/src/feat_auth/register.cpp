// Feature "auth" (order 10): the routes of astrala/auth/routes.py this package serves, the auth schema
// (astrala/auth/schema.py, run before the feature modules as AuthService.__init__ does) and the daily maintenance.
// The policy rules for these paths are in access.POLICY (WP-01's base list: ^/login$ public, ^/auth/ public,
// ^/api/me(/|$) user; /api/admin/users is unclassified = admin); astrala/auth has no POLICY list of its own.
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "pages.hpp"
#include "routes.hpp"

namespace {

using astrala::app::Feature;
using astrala::app::SchemaStep;

const std::vector<SchemaStep>& schema_steps() {
    static const std::vector<SchemaStep> steps = [] {
        std::vector<SchemaStep> s;
        for (std::string_view sql : astrala::feat_auth::schema_statements()) s.push_back(SchemaStep{sql, {}, {}, {}});
        for (const auto& c : astrala::feat_auth::added_columns()) s.push_back(SchemaStep{{}, c.table, c.column, c.type});
        return s;
    }();
    return steps;
}

// cpp/docs/status/core.md "Getting Services": the auth schema has been applied by now; create the AuthCore on the
// server's database, plug it in as the AuthService (svc.auth() returns it from then on), then add the routes.
// users.settings for GET/PUT /api/settings in server mode (Python: auth.users.get_settings / put_settings(merge=True)).
class PersonalSettingsImpl final : public astrala::app::PersonalSettings {
public:
    explicit PersonalSettingsImpl(std::shared_ptr<astrala::feat_auth::AuthCore> core) : core_(std::move(core)) {}
    [[nodiscard]] astrala::Json get(std::string_view account_id) const override {
        auto s = core_->users().get_settings(account_id);
        return s ? std::move(*s) : astrala::Json::object();
    }
    [[nodiscard]] astrala::Status put(std::string_view account_id, const astrala::Json& patch) override {
        auto r = core_->users().put_settings(account_id, patch, true);
        if (!r) return astrala::fail(r.error().code, r.error().message, r.error().status);
        return {};
    }

private:
    std::shared_ptr<astrala::feat_auth::AuthCore> core_;
};

astrala::Status install(astrala::app::Routes& routes, astrala::app::Services& services) {
    auto templates = astrala::feat_auth::pages::load(services.paths().root);
    if (!templates) return std::unexpected(templates.error());
    auto made = astrala::feat_auth::AuthCore::create(services.config(), services.db(), {});
    if (!made) return std::unexpected(made.error());
    std::shared_ptr<astrala::feat_auth::AuthCore> core = std::move(*made);
    astrala::app::Log* log = &services.log();
    core->set_logger([log](astrala::app::LogLevel level, std::string_view message) { log->write(level, "astrala.auth", message); });
    core->set_templates(std::make_shared<const astrala::textlib::Templates>(std::move(*templates)));
    // WP-01 seat hooks (licence): every account creation and re-enable consults Services::check_before_seat.
    core->users().set_seat_check([svc = &services](const astrala::Json& account) -> std::optional<astrala::feat_auth::AuthError> {
        if (auto r = svc->check_before_seat(account)) return astrala::feat_auth::AuthError{"license_seats", r->message, r->status, 0};
        return std::nullopt;
    });
    if (auto st = services.provide<astrala::app::AuthService>(core); !st) return st;
    // Since 2026-12-09: the concrete AuthCore too, so other packages need no dynamic_cast.
    if (auto st = services.provide<astrala::feat_auth::AuthCore>(core); !st) return st;
    if (auto st = services.provide<astrala::app::PersonalSettings>(std::make_shared<PersonalSettingsImpl>(core)); !st) return st;
    return astrala::feat_auth::routes::install(routes, *core);   // Services keeps the core alive for the server's life
}

astrala::Json maintenance(astrala::app::Services& services) { return services.auth().maintenance(); }

}   // namespace

// The accessor the generated feature table calls (ARCHITECTURE §5).
const astrala::app::Feature& astrala_feature_auth();
const astrala::app::Feature& astrala_feature_auth() {
    static const Feature feature{
        .name = "auth",
        .order = 10,
        .policy = {},
        .schema = std::span<const SchemaStep>(schema_steps()),
        .install = install,
        .startup = {},
        .shutdown = {},
        .maintenance = maintenance,
        .critical = true,   // sign-in: the server must not serve without it (core.md "Item 33")
    };
    return feature;
}
