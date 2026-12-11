// Recorder, approvals and tool policies. Matches astrala/agent.py (Recorder, Agent.pending*, resolve_permission),
// server.py policy_for, astrala/access.py (tool_policy, shared_policy as JSON), the unattended-policy shape of
// selftools.UNATTENDED / runs.key_policy (round-6 AG-3).
#include <algorithm>
#include <atomic>
#include <iterator>
#include <set>

#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "internal.hpp"

namespace astrala::feat_agent {

// ------------------------------------------------------------------------------------------------- Recorder

Recorder::Recorder(Json base_messages, bool continue_last)
    : messages_(base_messages.is_array() ? std::move(base_messages) : Json::array()) {
    const auto& items = messages_.items();
    continue_last_ = continue_last && !items.empty() && items.back()["role"] == Json("assistant");
    scopes_.emplace_back("", Scope{});
}

Json* Recorder::list_at(const std::vector<std::size_t>& path) {
    Json* list = &messages_;
    for (std::size_t i = 0; i + 1 < path.size(); i += 2) {
        auto* items = list->mutable_items();
        if (items == nullptr || path[i] >= items->size()) return nullptr;
        Json* calls = (*items)[path[i]].find_mutable("tool_calls");
        if (calls == nullptr || calls->mutable_items() == nullptr || path[i + 1] >= calls->size()) return nullptr;
        list = (*calls->mutable_items())[path[i + 1]].find_mutable("sub");
        if (list == nullptr) return nullptr;
    }
    return list;
}

bool Recorder::find_call(Json& list, const std::string& id, std::vector<std::size_t>& path) {
    auto* items = list.mutable_items();
    if (items == nullptr) return false;
    for (std::size_t m = 0; m < items->size(); ++m) {
        Json& msg = (*items)[m];
        if (msg["role"] != Json("assistant")) continue;
        Json* calls = msg.find_mutable("tool_calls");
        if (calls == nullptr || calls->mutable_items() == nullptr) continue;
        for (std::size_t c = 0; c < calls->size(); ++c) {
            Json& call = (*calls->mutable_items())[c];
            path.push_back(m);
            path.push_back(c);
            if (call["id"].is_string() && call["id"].str() == id) return true;
            if (Json* sub = call.find_mutable("sub"); sub != nullptr && sub->truthy() && find_call(*sub, id, path)) return true;
            path.pop_back();
            path.pop_back();
        }
    }
    return false;
}

Recorder::Scope& Recorder::scope(const std::string& parent) {
    for (auto& [k, s] : scopes_) {
        if (k == parent) return s;
    }
    Scope s;
    std::vector<std::size_t> path;
    if (!parent.empty() && find_call(messages_, parent, path)) {
        Json* list = list_at(std::vector<std::size_t>(path.begin(), path.end() - 2));
        Json& msg = (*list->mutable_items())[path[path.size() - 2]];
        Json& call = (*msg.find_mutable("tool_calls")->mutable_items())[path.back()];
        call.set("sub", Json::array());
        s.path = std::move(path);
    } else {
        s.attached = parent.empty();
    }
    scopes_.emplace_back(parent, std::move(s));
    return scopes_.back().second;
}

void Recorder::feed(const app::Event& ev) {
    const std::string t(ev["type"].string_or(""));
    const std::string parent = ev["parent"].truthy() ? detail::py_str(ev["parent"]) : std::string();
    Scope& sc = scope(parent);
    if (!sc.attached) return;   // a list that hangs off nothing (Python records it nowhere visible)
    Json* list = list_at(sc.path);
    if (list == nullptr) return;
    auto& items = *list->mutable_items();
    Json* cur = sc.current && *sc.current < items.size() ? &items[*sc.current] : nullptr;
    if (t == "assistant_start" && continue_last_ && parent.empty()) {
        continue_last_ = false;
        auto& root = *messages_.mutable_items();
        Json copy = root.back();
        copy.set("content", copy["content"].truthy() ? copy["content"] : Json(""));
        copy.set("reasoning_content", copy["reasoning_content"].truthy() ? copy["reasoning_content"] : Json(""));
        copy.set("tool_calls", copy["tool_calls"].is_array() ? copy["tool_calls"] : Json::array());
        root.back() = std::move(copy);
        sc.current = root.size() - 1;
    } else if (t == "assistant_start") {
        Json m = Json::object({{"role", "assistant"}, {"content", ""}, {"reasoning_content", ""}, {"tool_calls", Json::array()}});
        if (ev["topic"].truthy()) m.set("topic", ev["topic"]);
        if (pending_sources_.truthy() && parent.empty()) {
            m.set("sources", pending_sources_);
            pending_sources_ = Json();
        }
        items.push_back(std::move(m));
        sc.current = items.size() - 1;
    } else if (t == "thinking" && cur != nullptr) {
        cur->set("reasoning_content", std::string((*cur)["reasoning_content"].string_or("")) + std::string(ev["text"].string_or("")));
    } else if (t == "text" && cur != nullptr) {
        cur->set("content", std::string((*cur)["content"].string_or("")) + std::string(ev["text"].string_or("")));
    } else if (t == "tool_call" && cur != nullptr) {
        Json* calls = cur->find_mutable("tool_calls");
        if (calls == nullptr || !calls->is_array()) {
            cur->set("tool_calls", Json::array());
            calls = cur->find_mutable("tool_calls");
        }
        calls->push_back(Json::object({{"id", ev["id"]}, {"name", ev["name"]}, {"arguments", ev["arguments"]}}));
    } else if (t == "tool_result") {
        Json m = Json::object({{"role", "tool"}, {"tool_call_id", ev["id"]}, {"name", ev["name"]}, {"content", ev["content"]},
                               {"is_error", ev["is_error"]}});
        if (ev["meta"].truthy()) m.set("meta", ev["meta"]);
        items.push_back(std::move(m));
    } else if (t == "stats" && cur != nullptr) {
        Json stats = Json::object();
        for (const auto& [k, v] : ev.members()) {
            if (k != "type" && k != "parent") stats.set(k, v);
        }
        cur->set("stats", std::move(stats));
    } else if (t == "sources") {
        if (cur != nullptr && parent.empty()) {
            Json s = (*cur)["sources"].is_array() ? (*cur)["sources"] : Json::array();
            for (const auto& x : ev["sources"].items()) s.push_back(x);
            cur->set("sources", std::move(s));
        } else {
            if (!pending_sources_.is_array()) pending_sources_ = Json::array();
            for (const auto& x : ev["sources"].items()) pending_sources_.push_back(x);
        }
    } else if ((t == "notice" || t == "error") && parent.empty()) {
        std::string text(ev["message"].truthy() ? ev["message"].string_or("") : ev["content"].string_or(""));
        messages_.push_back(Json::object({{"role", "notice"}, {"content", text}, {"error", t == "error"}}));
    }
}

Json Recorder::result() const {
    Json out = Json::array();
    for (const auto& m : messages_.items()) {
        if (m["role"] != Json("assistant") || m["content"].truthy() || m["reasoning_content"].truthy() || m["tool_calls"].truthy())
            out.push_back(m);
    }
    return out;
}

// ------------------------------------------------------------------------------------------------- approvals

struct ApprovalBroker::Entry {
    Ticket ticket;
    std::optional<std::string> answer;   // guarded by the broker's mutex
};

std::uint64_t ApprovalBroker::new_run_token() noexcept {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

std::string args_digest(const Json& args) { return detail::sha1_hex(args.canonical()); }

Status ApprovalBroker::open(Ticket ticket) {
    std::scoped_lock lock(mu_);
    if (entries_.size() >= kMaxPendingApprovals) return fail("limit", "Too many approvals are waiting.", 429);
    for (const auto& e : entries_) {
        if (e->ticket.call_id == ticket.call_id) return fail("conflict", "Another run is waiting for this tool call id.", 409);
    }
    auto e = std::make_shared<Entry>();
    e->ticket = std::move(ticket);
    entries_.push_back(std::move(e));
    return {};
}

std::string ApprovalBroker::wait(std::string_view call_id, std::uint64_t run_token, std::stop_token stop,
                                 std::chrono::milliseconds timeout) {
    std::unique_lock lock(mu_);
    auto find = [&]() -> std::shared_ptr<Entry> {
        for (const auto& e : entries_) {
            if (e->ticket.call_id == call_id && e->ticket.run_token == run_token) return e;
        }
        return nullptr;
    };
    auto entry = find();
    if (!entry) return "deny";
    (void)cv_.wait_for(lock, stop, timeout, [&] { return entry->answer.has_value(); });
    std::string answer = entry->answer.value_or("deny");
    std::erase(entries_, entry);
    return answer;
}

bool ApprovalBroker::resolve(std::string_view call_id, std::string_view decision, std::string_view user, const Json* rule,
                             PermissionRules* rules) {
    std::shared_ptr<Entry> entry;
    {
        std::scoped_lock lock(mu_);
        for (const auto& e : entries_) {
            if (e->ticket.call_id == call_id) entry = e;
        }
        if (!entry || entry->ticket.user != user || entry->answer) return false;   // somebody else's approval
    }
    std::string answer;
    if (rule != nullptr) {
        if (!rule->is_object() || rules == nullptr) return false;
        const Json& effect = (*rule)["effect"];
        const Json& tool = (*rule)["tool"];
        const Json& pattern = (*rule)["pattern"];
        bool offered = false;
        for (const auto& s : entry->ticket.suggested_rules.items()) {
            offered = offered || (s["effect"] == effect && s["tool"] == tool && s["pattern"] == pattern);
        }
        if (!offered || !effect.is_string() || !tool.is_string() || !pattern.is_string()) return false;
        if (!rules->add_rule(entry->ticket.user, effect.str(), tool.str(), pattern.str())) return false;
        answer = "rule";
    } else {
        answer = (decision == "allow" || decision == "always" || decision == "deny") ? std::string(decision) : "deny";
    }
    {
        std::scoped_lock lock(mu_);
        if (entry->answer) return false;
        if (std::ranges::find(entries_, entry) == entries_.end()) return false;   // the run stopped waiting meanwhile
        entry->answer = std::move(answer);
    }
    cv_.notify_all();
    return true;
}

std::size_t ApprovalBroker::pending() const {
    std::scoped_lock lock(mu_);
    return entries_.size();
}

// ------------------------------------------------------------------------------------------------- policies

Json policy_to_json(const app::ToolPolicy& p) {
    Json names = Json::array();
    for (const auto& n : p.names) names.push_back(n);
    return Json::object({{"all", p.all}, {"names", std::move(names)}, {"mcp", p.mcp}, {"auto_mode", p.auto_mode},
                         {"author_code", p.author_code}, {"custom", p.custom}, {"ssrf_guard", p.ssrf_guard},
                         {"no_approval", p.no_approval}, {"preapproved", Json::array()}});
}

namespace {
std::set<std::string> name_set(const Json& v) {
    std::set<std::string> s;
    for (const auto& x : v.items()) {
        if (x.is_string()) s.insert(x.str());
    }
    return s;
}
Json to_array(const std::set<std::string>& s) {
    Json a = Json::array();
    for (const auto& x : s) a.push_back(x);
    return a;
}

app::ToolPolicy policy_from_json_impl(const Json& j) {
    app::ToolPolicy p;
    p.all = j["all"].truthy();
    p.names = name_set(j["names"]);
    p.mcp = j["mcp"].truthy();
    p.auto_mode = j["auto_mode"].truthy();
    p.author_code = j["author_code"].truthy();
    p.custom = j["custom"].truthy();
    p.ssrf_guard = j["ssrf_guard"].truthy();
    p.no_approval = j["no_approval"].truthy();
    return p;
}
}   // namespace

app::ToolPolicy detail::policy_from_json(const Json& j) { return policy_from_json_impl(j); }

Json unattended_policy(const Json& base, const std::vector<std::string>& host_extra_tools) {
    std::set<std::string> allowed;
    const bool everything = base.is_null() || base["all"].truthy();
    if (everything) {
        // Every tool a run could have, minus what acts on the host.
        for (const auto& [n, t] : builtin_tools()) allowed.insert(n);
        for (std::string_view n : {"todo_write", "knowledge_search", "delegate"}) allowed.emplace(n);
    } else {
        allowed = name_set(base["names"]);
    }
    for (auto h : app::host_tools()) allowed.erase(std::string(h));
    for (const auto& h : host_extra_tools) allowed.erase(h);
    return Json::object({{"all", false}, {"names", to_array(allowed)}, {"mcp", false},
                         {"auto_mode", false}, {"author_code", false}, {"custom", false}, {"ssrf_guard", true},
                         {"no_approval", true}, {"preapproved", Json::array()}});
}

Json narrow_policy(const Json& a, const Json& b) {
    // flows.narrow_policy: names intersected ("all" on one side means the other side's list); all/mcp/custom/
    // auto_mode/author_code need both; ssrf_guard/no_approval either; preapproved intersected when both have one.
    if (a.is_null()) return b;
    if (b.is_null()) return a;
    auto has = [](const Json& p, std::string_view k) { return p["all"].truthy() || p[k].truthy(); };
    Json out = b;
    for (const auto& [k, v] : a.members()) out.set(k, v);
    out.set("all", a["all"].truthy() && b["all"].truthy());
    std::set<std::string> names;
    if (a["all"].truthy() && b["all"].truthy()) {
    } else if (a["all"].truthy()) {
        names = name_set(b["names"]);
    } else if (b["all"].truthy()) {
        names = name_set(a["names"]);
    } else {
        const auto na = name_set(a["names"]), nb = name_set(b["names"]);
        std::ranges::set_intersection(na, nb, std::inserter(names, names.begin()));
    }
    out.set("names", to_array(names));
    out.set("mcp", has(a, "mcp") && has(b, "mcp"));
    out.set("custom", has(a, "custom") && has(b, "custom"));
    for (std::string_view k : {"auto_mode", "author_code"}) out.set(k, a[k].truthy() && b[k].truthy());
    for (std::string_view k : {"ssrf_guard", "no_approval"}) out.set(k, a[k].truthy() || b[k].truthy());
    const bool pa = a.contains("preapproved") && !a["preapproved"].is_null();
    const bool pb = b.contains("preapproved") && !b["preapproved"].is_null();
    if (pa && pb) {
        const auto x = name_set(a["preapproved"]), y = name_set(b["preapproved"]);
        std::set<std::string> both;
        std::ranges::set_intersection(x, y, std::inserter(both, both.begin()));
        out.set("preapproved", to_array(both));
    } else if (pa || pb) {
        out.set("preapproved", to_array(name_set(pa ? a["preapproved"] : b["preapproved"])));
    }
    if (!out["no_approval"].truthy()) out.erase("no_approval");
    return out;
}

Json policy_for(app::Services& svc, const app::Principal& principal, const Json& agent) {
    const auto& cfg = svc.config();
    if (!cfg.is_server()) return Json();
    app::ToolPolicy pol = app::tool_policy(cfg, &principal);
    std::string owner_role;
    bool owner_disabled = false;
    if (agent.is_object()) {
        auto row = svc.db().one("SELECT role, disabled FROM users WHERE id=?",
                                {std::string(agent["owner_id"].string_or(""))});
        if (row && *row) {
            if (const std::string* r = (**row)["role"].as_text()) owner_role = *r;
            owner_disabled = (**row)["disabled"].truthy();
        }
    }
    pol.custom = agent.is_object() &&
                 (owner_role == "admin" || (owner_role == "builder" && cfg.tools.builders_can_author_code));
    const std::string owner_id = agent["owner_id"].truthy() ? std::string(agent["owner_id"].string_or("owner")) : "owner";
    if (agent.is_object() && owner_id != principal.id && owner_role != "admin") {
        auto role = app::parse_role(owner_role);
        const app::Role r = role && *role != app::Role::public_ && !owner_disabled ? *role : app::Role::user;
        pol = app::shared_policy(cfg, pol, r);
    }
    return policy_to_json(pol);
}

}   // namespace astrala::feat_agent
