// The one authorization table. CONTRACT header (lead): ports astrala/access.py (POLICY, register, explicit_role,
// required_role, allowed, tool_policy, shared_policy, can_view_agent, can_edit_agent). WP-01 implements it.
#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/principal.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::app {

struct Config;

// HTTP methods as a bit set (the Python tuples _ANY / _READ / ("POST",) ...).
enum class Method : std::uint16_t {
    get = 1U << 0, head = 1U << 1, post = 1U << 2, put = 1U << 3, del = 1U << 4, patch = 1U << 5, options = 1U << 6,
};
using MethodSet = std::uint16_t;
inline constexpr MethodSet kAnyMethod = 0x7F;                                  // access._ANY
inline constexpr MethodSet kReadMethods = (1U << 0) | (1U << 1) | (1U << 6);   // access._READ: GET HEAD OPTIONS
[[nodiscard]] constexpr MethodSet methods(Method m) noexcept { return static_cast<MethodSet>(m); }
// "GET" -> Method::get, ...; nullopt for anything else (such a request never matches a rule: admin-only).
[[nodiscard]] std::optional<Method> parse_method(std::string_view text) noexcept;

// One rule: methods, a Python-`re` style pattern matched with search() semantics against the path (the patterns are
// anchored with ^ themselves), and the minimum role. Feature packages declare theirs as static arrays.
struct PolicyRule {
    MethodSet methods;
    std::string_view pattern;
    Role role;
};

// The table. First match wins; a request no rule matches needs admin (fails closed). Thread-safe for concurrent
// reads after startup; append() is called only during startup (feature install).
class PolicyTable {
public:
    PolicyTable() = default;
    PolicyTable(const PolicyTable&) = delete;
    PolicyTable& operator=(const PolicyTable&) = delete;
    virtual ~PolicyTable() = default;

    // Appends a rule after the existing ones (access.register). A rule with the same pattern and methods is ignored.
    // Fails ("invalid") when the pattern does not compile with the textlib regex.
    [[nodiscard]] virtual Status append(const PolicyRule& rule) = 0;
    // The role the first matching rule names, or nullopt (access.explicit_role).
    [[nodiscard]] virtual std::optional<Role> explicit_role(std::string_view method, std::string_view path) const = 0;
    // explicit_role() or admin (access.required_role).
    [[nodiscard]] virtual Role required_role(std::string_view method, std::string_view path) const = 0;
    // All rules in order (for --routes and the route-policy check).
    [[nodiscard]] virtual std::vector<PolicyRule> rules() const = 0;
};

// access.allowed: public needs nothing; otherwise the principal's role must rank at least `need`.
[[nodiscard]] bool allowed(const Principal* principal, Role need) noexcept;

// access.HOST_TOOLS / SAFE_TOOLS / PUBLISHED_SAFE / PERSONAL_SETTINGS (exact sets of the Python module).
[[nodiscard]] std::span<const std::string_view> host_tools() noexcept;
[[nodiscard]] std::span<const std::string_view> safe_tools() noexcept;
[[nodiscard]] std::span<const std::string_view> published_safe_tools() noexcept;
[[nodiscard]] std::span<const std::string_view> personal_settings() noexcept;

// What tools a principal's runs may use (access.tool_policy). In local mode (or principal == nullptr) everything.
struct ToolPolicy {
    bool all = true;                   // every tool (role list contains "*")
    std::set<std::string> names;       // granted tool names when !all ("knowledge" also grants knowledge_search)
    bool mcp = true;
    bool auto_mode = true;
    bool author_code = true;
    bool custom = false;               // custom tools granted by name list or by a published-agent grant
    bool ssrf_guard = false;           // web_fetch goes through netguard (non-admins)
    bool no_approval = false;          // published agents: only what an admin listed, never an approval card
};
[[nodiscard]] ToolPolicy tool_policy(const Config& config, const Principal* principal);
// The intersection for running an agent somebody else owns (access.shared_policy).
[[nodiscard]] ToolPolicy shared_policy(const Config& config, const ToolPolicy& mine, Role owner_role);

// Agent visibility / editing (access.can_view_agent / can_edit_agent). `agent` is the stored agent object
// (owner_id defaults to "owner", visibility "private" | "org"). A null JSON agent is never visible.
[[nodiscard]] bool can_view_agent(const Json& agent, const Principal& principal) noexcept;
[[nodiscard]] bool can_edit_agent(const Json& agent, const Principal& principal) noexcept;

}   // namespace astrala::app
