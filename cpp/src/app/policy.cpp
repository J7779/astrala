// Python matched: astrala/access.py (POLICY, register, explicit_role, required_role, allowed, HOST_TOOLS,
// SAFE_TOOLS, PUBLISHED_SAFE, PERSONAL_SETTINGS, tool_policy, shared_policy, can_view_agent, can_edit_agent),
// astrala/auth/principal.py (roles, LOCAL_OWNER).
#include "astrala/app/policy.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <shared_mutex>

#include "astrala/app/config.hpp"
#include "internal.hpp"

namespace astrala::app {

// ---------------------------------------------------------------- principal.hpp

std::optional<Role> parse_role(std::string_view text) noexcept {
    if (text == "public") return Role::public_;
    if (text == "user") return Role::user;
    if (text == "builder") return Role::builder;
    if (text == "admin") return Role::admin;
    return std::nullopt;
}

std::string_view role_name(Role role) noexcept {
    switch (role) {
        case Role::public_: return "public";
        case Role::user: return "user";
        case Role::builder: return "builder";
        case Role::admin: return "admin";
    }
    return "user";
}

const Principal& local_owner() noexcept {
    static const Principal owner = [] {
        Principal p;
        p.id = "owner";
        p.name = "Owner";
        p.role = Role::admin;
        p.via = Via::local;
        return p;
    }();
    return owner;
}

// ---------------------------------------------------------------- methods

std::optional<Method> parse_method(std::string_view text) noexcept {
    if (text == "GET") return Method::get;
    if (text == "HEAD") return Method::head;
    if (text == "POST") return Method::post;
    if (text == "PUT") return Method::put;
    if (text == "DELETE") return Method::del;
    if (text == "PATCH") return Method::patch;
    if (text == "OPTIONS") return Method::options;
    return std::nullopt;
}

namespace {

constexpr MethodSet kPost = static_cast<MethodSet>(Method::post);
constexpr MethodSet kPut = static_cast<MethodSet>(Method::put);

// access.POLICY, verbatim and in order.
constexpr std::array kBasePolicy = {
    // ---- no account needed
    PolicyRule{kReadMethods, R"(^/(healthz|readyz|favicon\.ico|robots\.txt)$)", Role::public_},
    PolicyRule{kReadMethods, R"(^/static/)", Role::public_},
    PolicyRule{kAnyMethod, R"(^/login$)", Role::public_},
    PolicyRule{kAnyMethod, R"(^/auth/)", Role::public_},
    PolicyRule{kAnyMethod, R"(^/a/)", Role::public_},
    PolicyRule{kAnyMethod, R"(^/embed/)", Role::public_},
    PolicyRule{kAnyMethod, R"(^/api/pub/)", Role::public_},
    PolicyRule{kAnyMethod, R"(^/v1/)", Role::public_},
    PolicyRule{kReadMethods, R"(^/icons/)", Role::public_},
    // ---- any signed-in user
    PolicyRule{kReadMethods, R"(^/$)", Role::user},
    PolicyRule{kAnyMethod, R"(^/api/me(/|$))", Role::user},
    PolicyRule{kReadMethods, R"(^/api/status$)", Role::user},
    PolicyRule{kReadMethods, R"(^/api/models$)", Role::user},
    PolicyRule{kReadMethods, R"(^/api/models/info$)", Role::user},
    PolicyRule{kPost, R"(^/api/models/load$)", Role::user},
    PolicyRule{kAnyMethod, R"(^/api/chats(/|$))", Role::user},
    PolicyRule{kAnyMethod, R"(^/api/sessions(/|$))", Role::user},
    PolicyRule{kPost, R"(^/api/(chat|compact|stop|permission)$)", Role::user},
    PolicyRule{kAnyMethod, R"(^/api/settings$)", Role::user},
    PolicyRule{kReadMethods, R"(^/api/tools$)", Role::user},
    PolicyRule{kReadMethods, R"(^/api/agents$)", Role::user},
    PolicyRule{kReadMethods, R"(^/api/agents/[^/]+$)", Role::user},
    PolicyRule{kReadMethods, R"(^/api/agents/[^/]+/public$)", Role::user},
    PolicyRule{kReadMethods, R"(^/api/analytics$)", Role::user},
    PolicyRule{kReadMethods, R"(^/api/export/)", Role::user},
    PolicyRule{kPost, R"(^/api/data/clear$)", Role::user},
    PolicyRule{kPost, R"(^/api/feedback$)", Role::user},
    PolicyRule{kReadMethods, R"(^/api/subagents$)", Role::user},
    // ---- builders
    PolicyRule{kAnyMethod, R"(^/api/agents(/|$))", Role::builder},
    PolicyRule{kAnyMethod, R"(^/api/kb/)", Role::builder},
    PolicyRule{kPost, R"(^/api/topics/match$)", Role::builder},
    PolicyRule{kReadMethods, R"(^/api/embeddings$)", Role::builder},
    PolicyRule{kAnyMethod, R"(^/api/publish/)", Role::builder},
    // ---- admin
    PolicyRule{kAnyMethod, R"(^/api/admin/)", Role::admin},
    PolicyRule{kAnyMethod, R"(^/api/models/(unload|sleep|loaded|context|delete)$)", Role::admin},
    PolicyRule{kAnyMethod, R"(^/api/providers(/|$))", Role::admin},
    PolicyRule{kAnyMethod, R"(^/api/presets?$)", Role::admin},
    PolicyRule{kAnyMethod, R"(^/api/migrate/)", Role::admin},
    PolicyRule{kAnyMethod, R"(^/api/mcp(/|$))", Role::admin},
    PolicyRule{kAnyMethod, R"(^/api/hub/)", Role::admin},
    PolicyRule{kReadMethods, R"(^/api/files$)", Role::admin},
    PolicyRule{kPost, R"(^/api/checkpoints/[^/]+/undo$)", Role::admin},
    PolicyRule{kPut, R"(^/api/subagents$)", Role::admin},
    PolicyRule{kPost, R"(^/api/tools/test$)", Role::admin},
};

constexpr std::array<std::string_view, 7> kHostTools = {"read_file", "write_file", "edit_file", "list_directory", "glob",
                                                        "grep", "run_command"};
constexpr std::array<std::string_view, 5> kSafeTools = {"web_search", "web_fetch", "todo_write", "knowledge_search",
                                                        "knowledge"};
constexpr std::array<std::string_view, 4> kPublishedSafe = {"web_search", "web_fetch", "todo_write", "knowledge_search"};
constexpr std::array<std::string_view, 12> kPersonalSettings = {
    "theme", "accent", "system_prompt", "temperature", "top_p", "top_k", "max_tokens", "reasoning",
    "default_model", "auto_compact", "compact_threshold", "preload_on_open"};

}   // namespace

std::span<const PolicyRule> base_policy() noexcept { return kBasePolicy; }

// ---------------------------------------------------------------- the table

struct PolicyTableImpl::Entry {
    PolicyRule rule;
    std::string pattern;            // owned copy (rule.pattern points at it)
    PathPattern compiled;
};

PolicyTableImpl::PolicyTableImpl() = default;
PolicyTableImpl::~PolicyTableImpl() = default;

Status PolicyTableImpl::append(const PolicyRule& rule) {
    std::unique_lock lock(mutex_);
    for (const auto& e : entries_) {
        if (e->pattern == rule.pattern && e->rule.methods == rule.methods) return {};   // registered twice: ignored
    }
    auto compiled = PathPattern::compile(rule.pattern);
    if (!compiled) return fail("invalid", std::format("policy pattern {} does not compile: {}", rule.pattern, compiled.error().message));
    auto entry = std::make_unique<Entry>(Entry{rule, std::string(rule.pattern), std::move(*compiled)});
    entry->rule.pattern = entry->pattern;
    entries_.push_back(std::move(entry));
    return {};
}

std::optional<Role> PolicyTableImpl::explicit_role(std::string_view method, std::string_view path) const {
    const auto m = parse_method(method);
    if (!m) return std::nullopt;
    const auto bit = static_cast<MethodSet>(*m);
    std::shared_lock lock(mutex_);
    for (const auto& e : entries_) {
        if ((e->rule.methods & bit) != 0 && e->compiled.search(path)) return e->rule.role;
    }
    return std::nullopt;
}

Role PolicyTableImpl::required_role(std::string_view method, std::string_view path) const {
    return explicit_role(method, path).value_or(Role::admin);
}

std::vector<PolicyRule> PolicyTableImpl::rules() const {
    std::shared_lock lock(mutex_);
    std::vector<PolicyRule> out;
    out.reserve(entries_.size());
    for (const auto& e : entries_) out.push_back(e->rule);
    return out;
}

// ---------------------------------------------------------------- free functions

bool allowed(const Principal* principal, Role need) noexcept {
    if (need == Role::public_) return true;
    return principal != nullptr && principal->role != Role::public_ && principal->at_least(need);
}

std::span<const std::string_view> host_tools() noexcept { return kHostTools; }
std::span<const std::string_view> safe_tools() noexcept { return kSafeTools; }
std::span<const std::string_view> published_safe_tools() noexcept { return kPublishedSafe; }
std::span<const std::string_view> personal_settings() noexcept { return kPersonalSettings; }

namespace {
bool contains(const std::vector<std::string>& list, std::string_view v) {
    return std::ranges::find(list, v) != list.end();
}
}   // namespace

ToolPolicy tool_policy(const Config& config, const Principal* principal) {
    ToolPolicy out;
    if (!config.is_server() || principal == nullptr) return out;   // everything (local mode)
    const std::string_view role = role_name(principal->role);
    const auto& names = config.tools_for(role);
    out.names = std::set<std::string>(names.begin(), names.end());
    out.all = out.names.contains("*");
    out.mcp = contains(config.tools.allow_mcp, role);
    out.auto_mode = contains(config.tools.allow_auto_mode, role);
    out.author_code = principal->role == Role::admin || (principal->role == Role::builder && config.tools.builders_can_author_code);
    out.ssrf_guard = principal->role != Role::admin;
    out.custom = false;
    out.no_approval = false;
    return out;
}

ToolPolicy shared_policy(const Config& config, const ToolPolicy& mine, Role owner_role) {
    Principal owner;
    owner.role = owner_role == Role::public_ ? Role::user : owner_role;
    const ToolPolicy theirs = tool_policy(config, &owner);
    ToolPolicy out = mine;
    if (!theirs.all) {
        if (mine.all) {
            out.names = theirs.names;
        } else {
            std::set<std::string> both;
            for (const auto& n : mine.names) {
                if (theirs.names.contains(n)) both.insert(n);
            }
            out.names = std::move(both);
        }
        out.all = false;
    }
    out.mcp = mine.mcp && theirs.mcp;
    out.auto_mode = mine.auto_mode && theirs.auto_mode;
    return out;
}

namespace {
std::string_view owner_of(const Json& agent) noexcept {
    const Json* o = agent.find("owner_id");
    return o != nullptr && o->is_string() ? std::string_view(o->str()) : std::string_view("owner");
}
}   // namespace

bool can_view_agent(const Json& agent, const Principal& principal) noexcept {
    if (!agent.truthy()) return false;
    const Json* vis = agent.find("visibility");
    return principal.role == Role::admin || owner_of(agent) == principal.id ||
           (vis != nullptr && vis->is_string() && vis->str() == "org");
}

bool can_edit_agent(const Json& agent, const Principal& principal) noexcept {
    if (!agent.truthy()) return false;
    return principal.role == Role::admin ||
           (owner_of(agent) == principal.id && (principal.role == Role::builder || principal.role == Role::admin));
}

}   // namespace astrala::app
