// Feature registration of dataops (astrala/features/dataops.py: POLICY, SCHEMA, install, maintenance).
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "routes.hpp"

namespace {
constexpr astrala::app::PolicyRule kPolicy[] = {   // dataops.POLICY, verbatim and in order
    {astrala::app::kAnyMethod, R"(^/api/dataops/me(/|$))", astrala::app::Role::user},
    {astrala::app::kAnyMethod, R"(^/api/dataops(/|$))", astrala::app::Role::admin},
};
constexpr astrala::app::SchemaStep kSchema[] = {
    {
#include "schema.sql.inc"
        , {}, {}, {}},
};
}   // namespace

const astrala::app::Feature& astrala_feature_dataops();
const astrala::app::Feature& astrala_feature_dataops() {
    static const astrala::app::Feature f{
        .name = "dataops", .order = 106,
        .policy = kPolicy, .schema = kSchema,
        .install = astrala::feat_dataops::install,
        .startup = {}, .shutdown = {},
        .maintenance = astrala::feat_dataops::maintenance,
    };
    return f;
}
