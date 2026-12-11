// /v1 requests carrying a published agent's web key (wk_ / ws_) go to the publish package, as server.py's /v1 handlers
// call PUBLISHED_V1["chat"] / ["models"] first. Python matched: server.py (v1_models, v1_chat), astrala/publish.py
// (hook_chat, hook_models). Compiled against feat_publish only when that library is in the build
// (ASTRALA_APICOMPAT_PUBLISH, set by CMakeLists.txt at the end of configure); otherwise there are no web keys to serve.
#include "apicompat_internal.hpp"

#if defined(ASTRALA_APICOMPAT_PUBLISH)
#include "astrala/feat_publish/publish.hpp"
#endif

namespace astrala::feat_apicompat {

#if defined(ASTRALA_APICOMPAT_PUBLISH)
std::optional<app::HandlerResult> published_v1_chat(app::Context& ctx, const Json& body) {
    auto api = ctx.services().find<feat_publish::PublishApi>();
    return api ? api->v1_chat(ctx, body) : std::nullopt;
}
std::optional<app::HandlerResult> published_v1_models(app::Context& ctx) {
    auto api = ctx.services().find<feat_publish::PublishApi>();
    return api ? api->v1_models(ctx) : std::nullopt;
}
#else
std::optional<app::HandlerResult> published_v1_chat(app::Context&, const Json&) { return std::nullopt; }
std::optional<app::HandlerResult> published_v1_models(app::Context&) { return std::nullopt; }
#endif

}   // namespace astrala::feat_apicompat
