// Features "apicompat_v1" (48: server.py's OpenAI-compatible section), "media" (100: astrala/features/media.py) and
// "apicompat" (101: astrala/features/apicompat.py) with their POLICY lists verbatim.
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "apicompat_internal.hpp"

namespace {

namespace app = astrala::app;
namespace fa = astrala::feat_apicompat;

constexpr app::PolicyRule kMediaPolicy[] = {
    {app::methods(app::Method::get), R"(^/api/media/(status|files/[A-Za-z0-9_-]+)$)", app::Role::user},
};
constexpr app::PolicyRule kApicompatPolicy[] = {
    {app::kAnyMethod, R"(^/ollama(/|$))", app::Role::public_},     // Ollama-compatible API: each handler authenticates
    {app::kAnyMethod, R"(^/api/apikeys(/|$))", app::Role::user},   // own keys; aliases PUT checks admin itself
    {app::kAnyMethod, R"(^/api/apilog(/|$))", app::Role::user},    // own log and usage; scope=all checks admin itself
};
constexpr app::SchemaStep kSchema[] = {
    {
#include "schema.sql.inc"
        , {}, {}, {}},
};

const app::Feature kV1{
    .name = "apicompat_v1", .order = 48, .policy = {}, .schema = {},
    .install = [](app::Routes& r, app::Services& s) { return fa::install_v1(r, s); },
    .startup = {}, .shutdown = {}, .maintenance = {},
};
const app::Feature kMedia{
    .name = "media", .order = 100, .policy = kMediaPolicy, .schema = {},
    .install = [](app::Routes& r, app::Services& s) { return fa::install_media(r, s); },
    .startup = {}, .shutdown = {},
    .maintenance = [](app::Services& s) { return fa::maintenance_media(s); },
};
const app::Feature kApicompat{
    .name = "apicompat", .order = 101, .policy = kApicompatPolicy, .schema = kSchema,
    .install = [](app::Routes& r, app::Services& s) { return fa::install_compat(r, s); },
    .startup = {}, .shutdown = {},
    .maintenance = [](app::Services& s) { return fa::maintenance_log(s); },
};
const app::Feature* const kAll[] = {&kV1, &kMedia, &kApicompat};

}   // namespace

app::FeatureSet astrala_features_apicompat();
app::FeatureSet astrala_features_apicompat() { return kAll; }
