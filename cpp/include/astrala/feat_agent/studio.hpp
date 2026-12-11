// WP-06 feat_agent: stored agents (the `agents` table), topics and custom-tool definitions.
// Python reference: astrala/studio.py (normalize, sanitize_import, Studio, match_topic, render, render_args,
// _clean_topic), astrala/customtools.py (validate, schema_for, result_text, TEMPLATE), astrala/store.py
// (set_subagents, valid_id, PERMISSION_MODES).
#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/principal.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_agent/agent.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_agent {

inline constexpr std::size_t kCustomToolMaxTimeout = 600, kCustomToolDefaultTimeout = 30;
inline constexpr std::size_t kMatchTextChars = 4000;        // studio.MATCH_TEXT_CHARS

// store.valid_id: ^[A-Za-z0-9_-]{1,64}$.
[[nodiscard]] bool valid_id(std::string_view id) noexcept;
// studio.ICONS / COLORS, customtools.TEMPLATE / TEMPLATE_SCHEMA.
[[nodiscard]] const Json& studio_icons();
[[nodiscard]] const Json& studio_colors();
[[nodiscard]] std::string_view custom_tool_template() noexcept;
[[nodiscard]] const Json& custom_tool_template_schema();

// customtools.validate: the normalised tool or Error{"invalid", Python's text}. `existing`: names already taken.
[[nodiscard]] Result<Json> validate_custom_tool(const Json& tool, const std::vector<std::string>& existing,
                                                CustomToolRunner* checker);
// customtools.schema_for.
[[nodiscard]] Json custom_tool_schema(const Json& tool);
// customtools.result_text: (text the model sees, is_error).
[[nodiscard]] std::pair<std::string, bool> custom_tool_result_text(const Json& result);

// studio._clean_topic / normalize / sanitize_import. `now` = time.time(). Errors: invalid custom tool.
[[nodiscard]] Json clean_topic(const Json& topic);
[[nodiscard]] Result<Json> normalize_agent(const Json& agent, bool keep_id, double now, const AgentNormalizers& norms,
                                           CustomToolRunner* checker);
// Changes `data` in place; returns the notes for the user (AG-4).
[[nodiscard]] std::vector<std::string> sanitize_import(Json& data);

// studio.match_topic: {"topic": <topic>, "trigger": text} or null.
[[nodiscard]] Json match_topic(const Json& topics, std::string_view text);
// studio.render / render_args ({{ var }} substitution).
[[nodiscard]] std::string render_template(std::string_view tmpl, const Json& variables);
[[nodiscard]] Json render_args(const Json& args, const Json& variables);
// store.set_subagents normalisation (names lower-cased, unique, 40 chars).
[[nodiscard]] Json clean_subagents(const Json& items);
// store.DEFAULT_SUBAGENTS (explorer, coder, researcher).
[[nodiscard]] const Json& default_subagents();

// The agents table (studio.Studio) + app::Studio for other packages. Thread-safe (the Database serialises).
class StudioStore final : public app::Studio {
public:
    StudioStore(app::Services& svc, db::Database& db);

    // app::Studio
    [[nodiscard]] Result<Json> get(std::string_view agent_id) const override;    // "not_found" when absent
    [[nodiscard]] Result<Json> list(const app::Principal& viewer) const override;
    [[nodiscard]] Result<Json> save(const app::Principal& editor, Json agent) override;
    [[nodiscard]] Status remove(const app::Principal& editor, std::string_view agent_id) override;
    [[nodiscard]] Json match_topic(const Json& topics, std::string_view text) const override;
    void on_deleted(std::function<void(std::string_view agent_id)> callback) override;

    // Python Studio API.
    [[nodiscard]] std::optional<Json> find(std::string_view agent_id) const;           // Studio.get (None)
    [[nodiscard]] Result<Json> list_for(const std::optional<std::string>& user) const;  // Studio.list(user)
    [[nodiscard]] Result<Json> store(const Json& agent, const std::optional<std::string>& owner,
                                     const std::optional<std::string>& visibility);    // Studio.save
    [[nodiscard]] Result<Json> create(const Json& agent, const std::optional<std::string>& owner);
    [[nodiscard]] Result<bool> erase(std::string_view agent_id);                      // Studio.delete
    [[nodiscard]] Result<std::optional<Json>> duplicate(std::string_view agent_id);
    [[nodiscard]] Result<std::optional<Json>> export_agent(std::string_view agent_id);
    [[nodiscard]] Result<std::pair<Json, std::vector<std::string>>> import_agent(const Json& payload);
    // studio.owner_of_kb: the agent (with owner_id, visibility) whose "knowledge" lists kb_id; nullopt when none.
    [[nodiscard]] std::optional<Json> owner_of_kb(std::string_view kb_id) const;
    // studio.set_kb_embedded: sets knowledge[i].embedded_with = model (nullopt = null) for kb_id on that agent and
    // stores the agent's data as Python does (no owner_id/visibility in the JSON, "updated" untouched). Nothing
    // happens for an unknown agent.
    [[nodiscard]] Status set_kb_embedded(std::string_view agent_id, std::string_view kb_id, const std::optional<std::string>& model);
    void notify_deleted(std::string_view agent_id);
    // 2.x data/agents/*.json moved into the table once (db.import_agent_files).
    [[nodiscard]] Result<int> import_agent_files(const std::string& agents_dir);

private:
    [[nodiscard]] AgentNormalizers normalizers() const;
    [[nodiscard]] CustomToolRunner* checker() const;
    app::Services* svc_;
    mutable std::mutex checker_mu_;
    mutable std::shared_ptr<CustomToolRunner> provided_checker_, fallback_checker_;
    db::Database* db_;
    mutable std::mutex mu_;   // guards deleted_
    std::vector<std::function<void(std::string_view)>> deleted_;
};

}   // namespace astrala::feat_agent
