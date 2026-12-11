// Route installation of the three features of this package (register.cpp calls these).
#pragma once

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"

namespace astrala::feat_chats {
// server.py chats/sessions/analytics/exports/clear; provides ChatStore.
[[nodiscard]] Status install_chats_routes(app::Routes& routes, app::Services& svc);
// features/chatcore.py; provides app::RetentionPlan.
[[nodiscard]] Status install_chatcore_routes(app::Routes& routes, app::Services& svc);
// features/chatx.py.
[[nodiscard]] Status install_chatx_routes(app::Routes& routes, app::Services& svc);
// chatx.maintenance: compare runs older than 28 days.
[[nodiscard]] Json chatx_maintenance(app::Services& svc);
}   // namespace astrala::feat_chats
