// Internal: route installers of the three features of this library and the feature table (register.cpp).
#pragma once

#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"

namespace astrala::appmgmt {

class LicenseService;
class Engines;

[[nodiscard]] Status install_license_routes(app::Routes& routes, std::shared_ptr<LicenseService> service);
[[nodiscard]] Status install_engines_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<Engines> engines);

// The features, for tests that build a TestApp with only some of them.
[[nodiscard]] const app::Feature& engines_feature();
[[nodiscard]] const app::Feature& appx_feature();
[[nodiscard]] const app::Feature& license_feature();

}   // namespace astrala::appmgmt
