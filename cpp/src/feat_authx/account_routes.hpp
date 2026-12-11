// The routes of WP-18 (port of the single sign-on, invitation, registration, TOTP enrolment, API-key and invitation
// administration handlers of astrala/auth/routes.py). Built on the helpers the sign-in package shares through its
// routes.hpp (body reading, JSON errors, cookies, form tokens, pages, require).
#pragma once

#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "oidc.hpp"

namespace astrala::feat_authx {

// Adds the 17 account routes. `core` and `oidc` must outlive the router.
[[nodiscard]] Status install_routes(app::Routes& routes, feat_auth::AuthCore& core, OIDC& oidc);

// invite.html (routes.account_form's variables) through the sign-in package's templates.
struct AccountForm {
    std::string mode, action, email;
    bool email_fixed = false;
    std::string name;
    std::optional<std::string> error;
};

}   // namespace astrala::feat_authx
