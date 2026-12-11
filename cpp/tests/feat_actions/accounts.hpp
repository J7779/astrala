// Test accounts for feat_actions: a real feat_auth AuthCore (low scrypt cost) on the test app's database, provided as
// svc.find<feat_auth::AuthCore>() exactly as feat_auth's install does. The package reads accounts only through it.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "astrala/app/services.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "test.hpp"

namespace astrala::actions_test {

struct Account {
    std::string id, role;
};

// Creates the AuthCore, adds the accounts (email <id>@example.test) and provides it. Call from a feature's install.
inline Result<std::shared_ptr<feat_auth::AuthCore>> provide_accounts(app::Services& svc, const std::vector<Account>& accounts) {
    feat_auth::AuthCore::Options o;
    o.scrypt = crypto::ScryptParams{1U << 4, 8, 1};
    auto made = feat_auth::AuthCore::create(svc.config(), svc.db(), o);
    if (!made) return std::unexpected(made.error());
    std::shared_ptr<feat_auth::AuthCore> core = std::move(*made);
    for (const auto& a : accounts) {
        feat_auth::Users::CreateOptions co;
        co.name = a.id;
        co.role = Json(a.role);
        co.user_id = a.id;
        auto u = core->users().create(Json(a.id + "@example.test"), co);
        if (!u) return fail("auth", "account " + a.id + ": " + u.error().message);
    }
    if (auto st = svc.provide<feat_auth::AuthCore>(core); !st) return std::unexpected(st.error());
    return core;
}

}   // namespace astrala::actions_test
