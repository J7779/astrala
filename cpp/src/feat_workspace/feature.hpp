// Private: the state shared by the workspace routes, the agent seams and the registration.
#pragma once

#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"

namespace astrala::feat_workspace {

// features/workspace.SEAMS plus the per-run project cache (ctx._ws_project).
struct WorkspaceState {
    std::atomic<bool> tools{false}, prompt{false}, hooks{false}, approval_fn{false};
    std::filesystem::path data_dir;
    std::once_flag rules_schema_once;

    // The project a run belongs to, keyed by the run's RunContext address. Set by the prompt part (which sees the
    // request) and read by the tools; erased at session start and stop. Invariant: an entry never outlives its run
    // by more than one session_stop (bounded additionally by kMaxRunCache).
    std::mutex runs_mutex;   // guards runs
    std::map<const void*, Json> runs;

    [[nodiscard]] Json seams() const {
        return Json::object({{"tools", tools.load()}, {"prompt", prompt.load()}, {"hooks", hooks.load()},
                             {"approval_fn", approval_fn.load()}});
    }
};
inline constexpr std::size_t kMaxRunCache = 4096;


// The pieces (routes_workspace.cpp, routes_codeenv.cpp, agent.cpp).
[[nodiscard]] Status install_workspace_routes(app::Routes& routes, app::Services& svc, const std::shared_ptr<WorkspaceState>& state);
[[nodiscard]] Status install_codeenv_routes(app::Routes& routes, app::Services& svc);
[[nodiscard]] Status workspace_startup(app::Services& svc, const std::shared_ptr<WorkspaceState>& state);
// prompt_part(svc, ctx, req) of features/workspace.py ("" when nothing applies; nullopt for other runs).
[[nodiscard]] std::optional<std::string> workspace_prompt_part(app::Services& svc, WorkspaceState& st, const app::RunContext& run,
                                                               const Json& req);
// Writes one audit_log row (the rules schema is created first, as rules.ensure_schema).
void audit_row(app::Services& svc, WorkspaceState& state, const Json& row);

}   // namespace astrala::feat_workspace
