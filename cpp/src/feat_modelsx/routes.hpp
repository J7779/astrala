// WP-19 modelsx: route installation (routes.cpp).
#pragma once

#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_modelsx/tools.hpp"

namespace astrala::feat_modelsx {

// Adds the 32 /api/modelsx routes. The objects live as long as the routes.
[[nodiscard]] Status install_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<Tools> tools, std::shared_ptr<Bench> bench,
                                    ModelsxOptions opts);

}   // namespace astrala::feat_modelsx
