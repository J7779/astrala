// The studio adapter: the only place the knowledge package looks up agents (astrala/studio.py get, owner_of_kb,
// set_kb_embedded). With the agent package in the build (ASTRALA_KB_WITH_AGENT) and its feature installed, every
// call goes to WP-06's StudioStore (svc->find<feat_agent::StudioStore>()). Only a build or a Services without it
// (unit tests, ASTRALA_ONLY builds) reads and writes the agents table directly, with Python's semantics.
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#ifdef ASTRALA_KB_WITH_AGENT
#include "astrala/feat_agent/studio.hpp"
#endif

namespace astrala::feat_knowledge {

namespace {

Result<Json> table_agent_row(db::Database& db, std::string_view agent_id) {
    if (agent_id.empty() || agent_id == "default") return Json();
    auto r = db.one("SELECT * FROM agents WHERE id=?", {db::Value(agent_id)});
    if (!r) return std::unexpected(r.error());
    if (!*r) return Json();
    auto a = Json::parse((*r)->text_or("data", ""));
    if (!a || !a->is_object()) return Json();
    a->set("owner_id", std::string((*r)->text_or("owner_id", "owner")));
    a->set("visibility", std::string((*r)->text_or("visibility", "private")));
    return std::move(*a);
}

Result<Json> table_owner_of_kb(db::Database& db, std::string_view kb_id) {
    // SQLite LIKE treats % and _ as wildcards (Python does the same); the exact check follows.
    auto rows = db.query("SELECT * FROM agents WHERE data LIKE ?", {db::Value("%\"" + std::string(kb_id) + "\"%")});
    if (!rows) return std::unexpected(rows.error());
    for (const auto& row : *rows) {
        auto a = Json::parse(row.text_or("data", ""));
        if (!a || !a->is_object()) continue;
        for (const auto& k : (*a)["knowledge"].items())
            if (k.is_object() && k["id"].is_string() && k["id"].str() == kb_id) {
                a->set("owner_id", std::string(row.text_or("owner_id", "owner")));
                a->set("visibility", std::string(row.text_or("visibility", "private")));
                return std::move(*a);
            }
    }
    return Json();
}

Status table_set_kb_embedded(db::Database& db, std::string_view agent_id, std::string_view kb_id, const std::optional<std::string>& model) {
    auto hold = db.hold();
    auto a = table_agent_row(db, agent_id);
    if (!a) return std::unexpected(a.error());
    if (!a->is_object()) return {};
    Json agent = std::move(*a);
    Json kbs = agent["knowledge"];
    if (kbs.is_array()) {
        Json out = Json::array();
        for (Json k : kbs.items()) {
            if (k.is_object() && k["id"].is_string() && k["id"].str() == kb_id) k.set("embedded_with", model ? Json(*model) : Json());
            out.push_back(std::move(k));
        }
        agent.set("knowledge", std::move(out));
    }
    agent.erase("owner_id");
    agent.erase("visibility");
    auto r = db.execute("UPDATE agents SET data=? WHERE id=?", {db::json_text(agent), db::Value(agent_id)});
    if (!r) return std::unexpected(r.error());
    return {};
}


}   // namespace

Result<Json> agent_row(app::Services* svc, db::Database& db, std::string_view agent_id) {
#ifdef ASTRALA_KB_WITH_AGENT
    if (auto st = svc != nullptr ? svc->find<feat_agent::StudioStore>() : nullptr) {
        auto a = st->find(agent_id);
        return a ? std::move(*a) : Json();
    }
#else
    (void)svc;
#endif
    return table_agent_row(db, agent_id);
}

Result<Json> owner_of_kb(app::Services* svc, db::Database& db, std::string_view kb_id) {
#ifdef ASTRALA_KB_WITH_AGENT
    if (auto st = svc != nullptr ? svc->find<feat_agent::StudioStore>() : nullptr) {
        auto a = st->owner_of_kb(kb_id);
        return a ? std::move(*a) : Json();
    }
#else
    (void)svc;
#endif
    return table_owner_of_kb(db, kb_id);
}

Status set_kb_embedded(app::Services* svc, db::Database& db, std::string_view agent_id, std::string_view kb_id,
                       const std::optional<std::string>& model) {
#ifdef ASTRALA_KB_WITH_AGENT
    if (auto st = svc != nullptr ? svc->find<feat_agent::StudioStore>() : nullptr) return st->set_kb_embedded(agent_id, kb_id, model);
#else
    (void)svc;
#endif
    return table_set_kb_embedded(db, agent_id, kb_id, model);
}

}   // namespace astrala::feat_knowledge
