// WP-14 feat_studiotest (private): the permission-rule and audit-log routes and their maintenance.
#pragma once

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"

namespace astrala::feat_studiotest {

// GET /api/audit, GET /api/audit/export, GET/POST /api/rules, DELETE /api/rules/{rule_id}.
[[nodiscard]] Status install_rules_routes(app::Routes& routes, app::Services& svc);
// features/rules.maintenance: audit rows older than retention_days (default 28; 0 keeps everything).
[[nodiscard]] Json rules_maintenance(app::Services& svc);

}   // namespace astrala::feat_studiotest
