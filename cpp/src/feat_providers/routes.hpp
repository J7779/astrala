// The HTTP routes of feature "providers" (server.py: models and providers). Private to feat_providers.
#pragma once

#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/feat_providers/manager.hpp"

namespace astrala::feat_providers {

// server._no_locations: a copy without file-system paths, addresses or process details.
[[nodiscard]] Json no_locations(const Json& value);

// Adds the 12 routes; `mgr` and `meta` stay alive as long as the routes (captured).
[[nodiscard]] Status install_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<ProviderManager> mgr,
                                    std::shared_ptr<ModelMeta> meta);

}   // namespace astrala::feat_providers
