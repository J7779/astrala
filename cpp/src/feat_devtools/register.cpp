// WP-16 feat_devtools: the feature table entry. Python reference: astrala/features/devtools.py (NAME "devtools",
// POLICY, SCHEMA) and features.MODULES (order 114).
#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_devtools/devtools.hpp"
#include "astrala/feat_devtools/interpreter.hpp"
#include "routes.hpp"
#if ASTRALA_HAVE_MCP
#include "tools.hpp"
#endif

namespace {

using namespace astrala;

// POLICY = [(access.ANY, r"^/api/devtools(/|$)", "admin")]
constexpr app::PolicyRule kPolicy[] = {
    {app::kAnyMethod, R"(^/api/devtools(/|$))", app::Role::admin},
};

const app::SchemaStep kSchema[] = {
    {feat_devtools::schema_sql(), {}, {}, {}},
};

Status install(app::Routes& routes, app::Services& svc) {
    // The interpreter's job registry, for the tool that runs code (mcpx); stopped with the server.
    auto interp = svc.find<feat_devtools::interpreter::Interpreter>();
    if (!interp) {
        interp = std::make_shared<feat_devtools::interpreter::Interpreter>();
        if (auto st = svc.provide<feat_devtools::interpreter::Interpreter>(interp); !st) return st;
    }
#if ASTRALA_HAVE_MCP
    // Without the agent package there is no tool registry: the workbench still installs, the tools do not.
    if (auto st = feat_devtools::register_tools(svc, interp); !st && st.error().code != "unavailable") return st;
#endif
    return feat_devtools::install_routes(routes, svc, std::make_shared<feat_devtools::RouteState>());
}

Status shutdown(app::Services& svc) {
    if (auto in = svc.find<feat_devtools::interpreter::Interpreter>()) in->shutdown();
    return {};
}

}   // namespace

const astrala::app::Feature& astrala_feature_devtools() {
    static const astrala::app::Feature f{"devtools", 114, kPolicy, kSchema, install, {}, shutdown, {}};
    return f;
}
