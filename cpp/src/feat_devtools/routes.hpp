// WP-16 feat_devtools: route installation (private).
#pragma once

#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_devtools {

struct RouteState {};

[[nodiscard]] Status install_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<RouteState> state);

}   // namespace astrala::feat_devtools
