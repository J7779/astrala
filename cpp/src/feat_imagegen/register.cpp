// Features "imagegen" (order 108) and "videogen" (order 120): policy, schema, routes, lifecycle.
// Python reference: astrala/features/imagegen.py (POLICY, SCHEMA, startup, shutdown, maintenance),
// astrala/features/videogen.py (POLICY, SCHEMA, startup: the audio columns, shutdown, maintenance).
#include <cmath>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "common.hpp"
#include "routes.hpp"

namespace {
namespace IG = astrala::feat_imagegen;
using astrala::app::Feature;
using astrala::app::PolicyRule;
using astrala::app::Role;
using astrala::app::SchemaStep;
using astrala::app::Services;

constexpr PolicyRule kImagegenPolicy[] = {   // features/imagegen.py POLICY, verbatim and in order
    {astrala::app::methods(astrala::app::Method::post), R"(^/api/imagegen/setup$)", Role::admin},
    {astrala::app::kAnyMethod, R"(^/api/admin/generation/)", Role::admin},
    {astrala::app::kAnyMethod, R"(^/api/imagegen/(status|jobs|images)(/[A-Za-z0-9_-]+)?(/(cancel|preview))?$)", Role::user},
};
constexpr PolicyRule kVideogenPolicy[] = {   // features/videogen.py POLICY
    {astrala::app::methods(astrala::app::Method::post), R"(^/api/videogen/setup$)", Role::admin},
    {astrala::app::kAnyMethod, R"(^/api/videogen/(status|jobs|videos)(/[A-Za-z0-9_-]+)?(/cancel)?$)", Role::user},
};
constexpr SchemaStep kImagegenSchema[] = {{
#include "schema_imagegen.sql.inc"
    , {}, {}, {}}};
constexpr SchemaStep kVideogenSchema[] = {
    {
#include "schema_videogen.sql.inc"
        , {}, {}, {}},
    // features/videogen.py startup: tables made before the sound column existed
    {{}, "videogen_videos", "audio", "INTEGER DEFAULT 0"},
    {{}, "videogen_videos", "audio_id", "TEXT"},
};

double retention_days(Services& svc) {
    const astrala::Json s = IG::settings_of(svc);
    const astrala::Json* v = s.find("retention_days");
    if (v == nullptr) return 28.0;
    if (!v->truthy()) return 0.0;
    auto d = IG::py_float(*v);
    return d && std::isfinite(*d) ? *d : 28.0;
}

astrala::Status stop_all(Services& svc) {
    if (auto s = svc.find<IG::State>()) {
        s->image->shutdown();
        s->video->shutdown();
    }
    return {};
}
}   // namespace

const Feature& astrala_feature_imagegen();
const Feature& astrala_feature_imagegen() {
    static const Feature f{
        .name = "imagegen", .order = 108, .policy = kImagegenPolicy, .schema = kImagegenSchema,
        .install = IG::install_imagegen,
        .startup = [](Services& svc) -> astrala::Status {
            IG::register_classifiers();
            (void)IG::reap_strays(svc.paths().data, &svc.log());   // G10: engine processes a killed server left running
            return {};
        },
        .shutdown = stop_all,
        .maintenance = [](Services& svc) -> astrala::Json {
            auto s = IG::state(svc);
            return astrala::Json::object(
                {{"images_deleted", astrala::Json(static_cast<long long>(s ? (*s)->image->purge(retention_days(svc)) : 0))}});
        },
    };
    return f;
}

const Feature& astrala_feature_videogen();
const Feature& astrala_feature_videogen() {
    static const Feature f{
        .name = "videogen", .order = 120, .policy = kVideogenPolicy, .schema = kVideogenSchema,
        .install = IG::install_videogen,
        .startup = {},
        .shutdown = stop_all,
        .maintenance = [](Services& svc) -> astrala::Json {
            auto s = IG::state(svc);
            return astrala::Json::object(
                {{"videos_deleted", astrala::Json(static_cast<long long>(s ? (*s)->video->purge(retention_days(svc)) : 0))}});
        },
    };
    return f;
}

astrala::app::FeatureSet astrala_features_imagegen();
astrala::app::FeatureSet astrala_features_imagegen() {
    static const Feature* const all[] = {&astrala_feature_imagegen(), &astrala_feature_videogen()};
    return all;
}
