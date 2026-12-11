// Features of the chats package (ARCHITECTURE §5): "chats" (order 35, server.py's chats/sessions/analytics routes),
// "chatcore" (102, astrala/features/chatcore.py) and "chatx" (103, astrala/features/chatx.py). POLICY lists are the
// modules' lists verbatim; the server.py routes are covered by access.POLICY (core). Tables: the sessions/replies/...
// tables are the core schema (astrala/db.py); chatx's SCHEMA is copied verbatim (assets.inc, generated).
#include <array>
#include <span>

#include "assets.inc"
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "routes.hpp"

namespace {

using astrala::app::Feature;
using astrala::app::Method;
using astrala::app::methods;
using astrala::app::PolicyRule;
using astrala::app::Role;
using astrala::app::SchemaStep;

constexpr astrala::app::MethodSet kGetHead = static_cast<astrala::app::MethodSet>(
    static_cast<unsigned>(Method::get) | static_cast<unsigned>(Method::head));

constexpr PolicyRule kChatcorePolicy[] = {
    {astrala::app::kReadMethods, R"(^/api/chatlist(/|$))", Role::user},
    {astrala::app::kReadMethods, R"(^/api/retention$)", Role::user},
};
constexpr PolicyRule kChatxPolicy[] = {
    {astrala::app::kAnyMethod, R"(^/api/attachments/(extract|pictures)$)", Role::user},
    {astrala::app::kAnyMethod, R"(^/api/prompts(/|$))", Role::user},
    {astrala::app::kAnyMethod, R"(^/api/compare(/|$))", Role::user},
    {kGetHead, R"(^/canvas/frame$)", Role::user},
    {kGetHead, R"(^/canvas/katex\.css$)", Role::public_},
};
constexpr SchemaStep kChatxSchema[] = {{astrala::feat_chats::assets::kChatxSchema, {}, {}, {}}};

const Feature kChats{.name = "chats", .order = 35, .policy = {}, .schema = {},
                     .install = astrala::feat_chats::install_chats_routes, .startup = {}, .shutdown = {}, .maintenance = {}};
const Feature kChatcore{.name = "chatcore", .order = 102, .policy = kChatcorePolicy, .schema = {},
                        .install = astrala::feat_chats::install_chatcore_routes, .startup = {}, .shutdown = {}, .maintenance = {}};
const Feature kChatx{.name = "chatx", .order = 103, .policy = kChatxPolicy, .schema = kChatxSchema,
                     .install = astrala::feat_chats::install_chatx_routes, .startup = {}, .shutdown = {},
                     .maintenance = astrala::feat_chats::chatx_maintenance};
constexpr std::array<const Feature*, 3> kAll = {&kChats, &kChatcore, &kChatx};

}   // namespace

// The accessor the generated feature table calls (ASTRALA_FEATURE_SET).
astrala::app::FeatureSet astrala_features_chats();
astrala::app::FeatureSet astrala_features_chats() { return kAll; }
