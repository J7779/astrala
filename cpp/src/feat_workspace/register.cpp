// Features of the workspace package (ARCHITECTURE §5): "workspace" (order 105, astrala/features/workspace.py) and
// "codeenv" (order 124, astrala/features/codeenv.py). POLICY lists are the modules' lists verbatim; SCHEMA is
// astrala/workspace.py SCHEMA verbatim. The workspace install also provides the command runner (astrala/terminal.py)
// for the devtools routes and stops its jobs on shutdown and when an account is switched off.
#include <array>
#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_workspace/terminal.hpp"
#include "feature.hpp"

namespace {

using astrala::app::Feature;
using astrala::app::PolicyRule;
using astrala::app::Role;
using astrala::app::SchemaStep;

constexpr PolicyRule kWorkspacePolicy[] = {
    {astrala::app::kAnyMethod, R"(^/api/workspace/hooks(/|$))", Role::admin},   // hooks run commands on the server
    {astrala::app::kAnyMethod, R"(^/api/workspace(/|$))", Role::user},
};
constexpr PolicyRule kCodeenvPolicy[] = {
    {astrala::app::kAnyMethod, R"(^/api/codeenv(/|$))", Role::admin},
};

constexpr std::string_view kWorkspaceSchema = R"(
CREATE TABLE IF NOT EXISTS ws_projects (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, name TEXT NOT NULL, description TEXT NOT NULL DEFAULT '',
    icon TEXT NOT NULL DEFAULT 'folder', color TEXT NOT NULL DEFAULT '', cwd TEXT NOT NULL DEFAULT '',
    instructions TEXT NOT NULL DEFAULT '', default_model TEXT NOT NULL DEFAULT '', default_agent TEXT NOT NULL DEFAULT '',
    default_mode TEXT NOT NULL DEFAULT '', knowledge TEXT NOT NULL DEFAULT '[]', created REAL NOT NULL, updated REAL NOT NULL);
CREATE INDEX IF NOT EXISTS ws_projects_user ON ws_projects(user_id);
CREATE TABLE IF NOT EXISTS ws_project_chats (
    session_id TEXT PRIMARY KEY, user_id TEXT NOT NULL, project_id TEXT NOT NULL, added REAL NOT NULL);
CREATE INDEX IF NOT EXISTS ws_project_chats_p ON ws_project_chats(user_id, project_id);
CREATE TABLE IF NOT EXISTS ws_memory (
    id INTEGER PRIMARY KEY AUTOINCREMENT, user_id TEXT NOT NULL, project_id TEXT, text TEXT NOT NULL,
    source TEXT NOT NULL DEFAULT 'user', created REAL NOT NULL, updated REAL NOT NULL);
CREATE INDEX IF NOT EXISTS ws_memory_user ON ws_memory(user_id, project_id);
CREATE TABLE IF NOT EXISTS ws_skills (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, project_id TEXT, name TEXT NOT NULL, description TEXT NOT NULL DEFAULT '',
    allowed_tools TEXT NOT NULL DEFAULT '[]', body TEXT NOT NULL DEFAULT '', enabled INTEGER NOT NULL DEFAULT 1,
    created REAL NOT NULL, updated REAL NOT NULL);
CREATE INDEX IF NOT EXISTS ws_skills_user ON ws_skills(user_id, project_id);
CREATE TABLE IF NOT EXISTS ws_commands (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, project_id TEXT, name TEXT NOT NULL, description TEXT NOT NULL DEFAULT '',
    body TEXT NOT NULL DEFAULT '', created REAL NOT NULL, updated REAL NOT NULL);
CREATE INDEX IF NOT EXISTS ws_commands_user ON ws_commands(user_id, project_id);
)";
constexpr SchemaStep kSchema[] = {{kWorkspaceSchema, {}, {}, {}}};

astrala::Status install_workspace(astrala::app::Routes& routes, astrala::app::Services& svc) {
    auto state = std::make_shared<astrala::feat_workspace::WorkspaceState>();
    state->data_dir = svc.paths().data;
    if (auto st = svc.provide<astrala::feat_workspace::WorkspaceState>(state); !st) return st;
    auto runner = std::make_shared<astrala::feat_workspace::Runner>(svc.paths().data);
    if (auto st = svc.provide<astrala::feat_workspace::Runner>(runner); !st) return st;
    std::weak_ptr<astrala::feat_workspace::Runner> weak = runner;
    // An account switched off (disabled, set aside, deleted) loses its running commands at once.
    svc.auth().on_account_off([weak](std::string_view account) {
        if (auto r = weak.lock()) r->stop_user(account);
    });
    return astrala::feat_workspace::install_workspace_routes(routes, svc, state);
}

astrala::Status startup_workspace(astrala::app::Services& svc) {
    auto state = svc.find<astrala::feat_workspace::WorkspaceState>();
    if (!state) return {};
    return astrala::feat_workspace::workspace_startup(svc, state);
}

astrala::Status shutdown_workspace(astrala::app::Services& svc) {
    if (auto runner = svc.find<astrala::feat_workspace::Runner>()) runner->shutdown();
    return {};
}

astrala::Status install_codeenv(astrala::app::Routes& routes, astrala::app::Services& svc) {
    return astrala::feat_workspace::install_codeenv_routes(routes, svc);
}

const Feature kWorkspace{.name = "workspace", .order = 105, .policy = kWorkspacePolicy, .schema = kSchema,
                         .install = install_workspace, .startup = startup_workspace, .shutdown = shutdown_workspace,
                         .maintenance = {}};
const Feature kCodeenv{.name = "codeenv", .order = 124, .policy = kCodeenvPolicy, .schema = {}, .install = install_codeenv,
                       .startup = {}, .shutdown = {}, .maintenance = {}};
constexpr std::array<const Feature*, 2> kAll = {&kWorkspace, &kCodeenv};

}   // namespace

// The accessor the generated feature table calls (ASTRALA_FEATURE_SET).
astrala::app::FeatureSet astrala_features_workspace();
astrala::app::FeatureSet astrala_features_workspace() { return kAll; }
