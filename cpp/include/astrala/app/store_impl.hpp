// Paths, the data/config.json store, and the small optional services other packages plug in through
// Services::provide<T>(). Python sources: astrala/paths.py, astrala/store.py, server.py (_settings_for,
// _retention_plan).
#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/http/request.hpp"

namespace astrala::app {

// ---- paths.py
// The program root: `explicit_root` (--root), else $ASTRALA_ROOT, else the first ancestor of the executable's folder
// that holds static/index.html. "not_found" when none qualifies.
[[nodiscard]] Result<std::string> find_root(std::string_view explicit_root);
// Every path of paths.py for this root and the current environment (ASTRALA_DATA / ORRERY_DATA, ...).
[[nodiscard]] Paths resolve_paths(std::string_view root);
// paths.ensure_dirs(): data, uploads, agents, runtime, logs, lora, kb, icons, workspace, models (new ones 0700).
[[nodiscard]] Status ensure_dirs(const Paths& paths);

// ---- store.py
// store.DEFAULT_SETTINGS in Python order ("cwd" = the workspace folder).
[[nodiscard]] Json default_settings(std::string_view workspace);
// store.DEFAULT_SUBAGENTS.
[[nodiscard]] Json default_subagents();
// store.SECRET_SETTINGS ("hf_token").
[[nodiscard]] std::span<const std::string_view> secret_settings() noexcept;

// data/config.json. Loaded once (an unreadable or invalid file counts as {} as in Python); saved as
// json.dumps(ensure_ascii=False, indent=1) atomically with mode 0600. Thread-safe: one mutex, readers get copies.
class FileSettingsStore final : public SettingsStore {
public:
    // `path` empty = in memory only (nothing is ever written; used by --routes and tests).
    [[nodiscard]] static std::unique_ptr<FileSettingsStore> open(std::string path, std::string workspace);

    [[nodiscard]] Json settings() const override;
    [[nodiscard]] Json config() const override;
    [[nodiscard]] Result<Json> update_settings(const Json& patch) override;
    [[nodiscard]] Status set_config(std::string_view key, Json value) override;
    [[nodiscard]] Json public_settings() const override;
    [[nodiscard]] Status reload() override;

private:
    FileSettingsStore(std::string path, std::string workspace, Json config);
    [[nodiscard]] static Json load_file(const std::string& path);
    [[nodiscard]] Status save_locked() const;           // requires mutex_ held
    [[nodiscard]] Json settings_locked() const;

    std::string path_;
    Json defaults_;
    mutable std::mutex mutex_;   // guards config_ (the whole file as an object; keys in file order)
    Json config_;
};

// ---- optional services (looked up with Services::find<T>(); absent = the Python fallback)

// Provided by the core itself (always present after Application::create): re-applies the core schema and then
// every installed feature's `schema` steps in feature order, the same code path as start-up (dataops._after_db
// re-runs every module's SCHEMA after a restore). All steps run; the first error is returned (Python ignores them).
class SchemaMaintenance {
public:
    SchemaMaintenance() = default;
    SchemaMaintenance(const SchemaMaintenance&) = delete;
    SchemaMaintenance& operator=(const SchemaMaintenance&) = delete;
    virtual ~SchemaMaintenance() = default;
    [[nodiscard]] virtual Status reapply_all() = 0;
};

// Per-account settings (users.settings, auth package WP-02). Used by GET/PUT /api/settings in server mode.
class PersonalSettings {
public:
    PersonalSettings() = default;
    PersonalSettings(const PersonalSettings&) = delete;
    PersonalSettings& operator=(const PersonalSettings&) = delete;
    virtual ~PersonalSettings() = default;
    [[nodiscard]] virtual Json get(std::string_view account_id) const = 0;               // {} when none
    [[nodiscard]] virtual Status put(std::string_view account_id, const Json& patch) = 0;  // merge=True
};

// The retention plan (features/chatcore.py retention_plan, WP-07): global days (0 = forever) and per-agent windows.
// Absent: (28, none), as server._retention_plan's fallback.
class RetentionPlan {
public:
    RetentionPlan() = default;
    RetentionPlan(const RetentionPlan&) = delete;
    RetentionPlan& operator=(const RetentionPlan&) = delete;
    virtual ~RetentionPlan() = default;
    [[nodiscard]] virtual std::pair<double, std::vector<std::pair<std::string, double>>> plan() const = 0;
};

// Called after PUT /api/settings changed the deployment settings (Python: library.invalidate() when download_dir
// changed). Packages register a callback by providing a SettingsListeners and appending to it, or find the core one.
class SettingsListeners {
public:
    void add(std::function<void(const Json& changed)> callback);
    void notify(const Json& changed) const;

private:
    mutable std::mutex mutex_;   // guards callbacks_
    std::vector<std::function<void(const Json&)>> callbacks_;
};

// The Host verdict of the LAN listener for published agents (astrala/lanserve.py gate, WP-09). The pipeline asks it
// for requests accepted on the "lan" listener; absent = every LAN request is refused with 403.
class LanGate {
public:
    LanGate() = default;
    LanGate(const LanGate&) = delete;
    LanGate& operator=(const LanGate&) = delete;
    virtual ~LanGate() = default;
    [[nodiscard]] virtual bool host_ok(const http::Request& request) const = 0;
};

}   // namespace astrala::app
