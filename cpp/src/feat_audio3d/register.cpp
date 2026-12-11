// Feature registration of audiogen and audioin (astrala/features/{audiogen,audioin}.py; threed removed 2026-12-10: POLICY,
// SCHEMA, install, startup, shutdown, maintenance), as one FeatureSet of this library.
#include <cmath>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "routes.hpp"

namespace {
namespace A3 = astrala::feat_audio3d;
using astrala::app::Feature;
using astrala::app::PolicyRule;
using astrala::app::Role;
using astrala::app::SchemaStep;
using astrala::app::Services;

constexpr PolicyRule kAudiogenPolicy[] = {   // audiogen.POLICY
    {astrala::app::methods(astrala::app::Method::post), R"(^/api/audiogen/setup$)", Role::admin},
    {astrala::app::kAnyMethod, R"(^/api/audiogen/(status|jobs|items|voices)(/[A-Za-z0-9_-]+)?(/(cancel|audio))?$)", Role::user},
};
constexpr PolicyRule kAudioinPolicy[] = {   // audioin.POLICY
    {astrala::app::kAnyMethod, R"(^/api/audioin(/|$))", Role::user},
};
// 3-D generation was removed (2026-12-10); its tables are still created (IF NOT EXISTS) so a data folder keeps one
// shape whichever version opened it. Nothing reads or writes them any more.
constexpr SchemaStep kAudiogenSchema[] = {{
#include "schema_audiogen.sql.inc"
    , {}, {}, {}}, {
#include "schema_threed.sql.inc"
    , {}, {}, {}}};
constexpr SchemaStep kAudioinSchema[] = {{
#include "schema_audioin.sql.inc"
    , {}, {}, {}}};

// retention_days as maintenance reads it: float(x or 0), 28 when it does not parse.
double retention_days(Services& svc) {
    const astrala::Json s = A3::settings_of(svc);
    const astrala::Json* v = s.find("retention_days");
    if (v == nullptr) return 28.0;
    if (!v->truthy()) return 0.0;
    auto d = A3::py_float(*v);
    return d && std::isfinite(*d) ? *d : 28.0;
}

astrala::Status stop_all(Services& svc) {
    if (auto s = svc.find<A3::State>()) {
        s->audio->shutdown();
        s->setups->shutdown();
    }
    return {};
}

// audioin's background sweep every 15 minutes runs on the maintenance thread here (daily) and after uploads
// (at most every 10 minutes per account), see the report.
}   // namespace

const Feature& astrala_feature_audiogen();
const Feature& astrala_feature_audiogen() {
    static const Feature f{
        .name = "audiogen", .order = 122, .policy = kAudiogenPolicy, .schema = kAudiogenSchema,
        .install = A3::install_audiogen,
        .startup = [](Services& svc) -> astrala::Status { return A3::state(svc).transform([](auto&&) {}); },
        .shutdown = stop_all,
        .maintenance = [](Services& svc) -> astrala::Json {
            auto s = A3::state(svc);
            return astrala::Json::object({{"audio_deleted",
                                           astrala::Json(static_cast<long long>(s ? (*s)->audio->purge(retention_days(svc)) : 0))}});
        },
    };
    return f;
}

const Feature& astrala_feature_audioin();
const Feature& astrala_feature_audioin() {
    static const Feature f{
        .name = "audioin", .order = 123, .policy = kAudioinPolicy, .schema = kAudioinSchema,
        .install = A3::install_audioin,
        .startup = {}, .shutdown = {},
        .maintenance = [](Services& svc) -> astrala::Json {
            auto s = A3::state(svc);
            return astrala::Json::object({{"audio_clips_deleted",
                                           astrala::Json(static_cast<long long>(s ? (*s)->clips->sweep() : 0))}});
        },
    };
    return f;
}

astrala::app::FeatureSet astrala_features_audio3d();
astrala::app::FeatureSet astrala_features_audio3d() {
    static const Feature* const all[] = {&astrala_feature_audiogen(), &astrala_feature_audioin()};
    return all;
}
