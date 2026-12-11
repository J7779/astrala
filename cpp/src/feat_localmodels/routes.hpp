// The HTTP routes of the package (server.py preset and hub routes).
#pragma once

#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"

namespace astrala::feat_localmodels {

[[nodiscard]] Status install_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<LocalModels> lm);

}   // namespace astrala::feat_localmodels
