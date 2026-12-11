// The flow interpreter. Python reference: astrala/flows.py (FlowRun: trace, say, lookup, system_vars, assign,
// _prepare, match, intent, _quiet's cache, turn, _start, _switch_agent, _save, _run, _execute, _tool, _generate;
// narrow_policy is feat_agent's exact port; stricter_mode is in model.cpp).
#include <algorithm>
#include <chrono>
#include <ctime>
#include <format>
#include <list>
#include <mutex>
#include <unordered_map>

#include "astrala/base/ids.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_flows/flows.hpp"
#include "pytext.hpp"

namespace astrala::feat_flows {

namespace {

Error flow_error(std::string m) { return Error{"flow", std::move(m), 400}; }

// INTENT_CACHE: key -> (num, conf), least recently used first. Invariant: index_ and order_ hold the same keys.
class IntentCache {
public:
    std::optional<std::pair<std::int64_t, double>> get(const std::string& key) {
        std::scoped_lock l(mu_);
        auto it = index_.find(key);
        if (it == index_.end()) return std::nullopt;
        order_.splice(order_.end(), order_, it->second);   // move_to_end
        return it->second->second;
    }
    void put(const std::string& key, std::pair<std::int64_t, double> v) {
        std::scoped_lock l(mu_);
        if (auto it = index_.find(key); it != index_.end()) {
            it->second->second = v;
            order_.splice(order_.end(), order_, it->second);
        } else {
            order_.emplace_back(key, v);
            index_[key] = std::prev(order_.end());
        }
        while (order_.size() > kIntentCache) {
            index_.erase(order_.front().first);
            order_.pop_front();
        }
    }
    void clear() {
        std::scoped_lock l(mu_);
        order_.clear();
        index_.clear();
    }
    std::size_t size() {
        std::scoped_lock l(mu_);
        return order_.size();
    }

private:
    std::mutex mu_;
    std::list<std::pair<std::string, std::pair<std::int64_t, double>>> order_;
    std::unordered_map<std::string, std::list<std::pair<std::string, std::pair<std::int64_t, double>>>::iterator> index_;
};
IntentCache& intent_cache() {
    static IntentCache c;
    return c;
}

std::string message_text(const Json& msg) {
    const Json& c = msg["content"];
    if (c.is_array()) {
        std::string out;
        bool first = true;
        for (const auto& p : c.items()) {
            if (!p.is_object() || p["type"] != Json("text")) continue;
            if (!first) out += " ";
            first = false;
            out += std::string(p["text"].string_or(""));
        }
        return out;
    }
    return c.is_string() ? c.str() : std::string();
}

double now_seconds() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

}   // namespace

void clear_intent_cache() { intent_cache().clear(); }
std::size_t intent_cache_size() { return intent_cache().size(); }

FlowRun::FlowRun(FlowHost& host, const Json& request, FlowStorage storage, std::optional<Date> today)
    : host_(&host), req_(request), storage_(storage), today_(today), state_(new_state()) {}

void FlowRun::trace(std::string_view event, Json kw) {
    Json ev = Json::object({{"type", "flow"}, {"event", std::string(event)}});
    for (const auto& [k, v] : kw.members()) ev.set(k, v);
    host_->send(std::move(ev));
}

void FlowRun::say(const std::string& text) {
    if (text.empty()) return;
    if (!started_) {
        host_->send(Json::object({{"type", "assistant_start"}, {"topic", label_}}));
        started_ = true;
        host_->send(Json::object({{"type", "text"}, {"text", text}}));
    } else {
        host_->send(Json::object({{"type", "text"}, {"text", "\n\n" + text}}));
    }
}

Json FlowRun::lookup(std::string_view name) const {
    if (name.starts_with("sys.")) return system_vars()[name.substr(4)];
    if (name.starts_with("global.")) return state_["globals"][name.substr(7)];
    return state_["vars"][name];
}

Json FlowRun::system_vars() const {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#if ASTRALA_WINDOWS
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    const Date today = today_ ? *today_ : Date{tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday};
    const Json ch = host_->channel();
    const bool has_ch = ch.truthy();
    std::string channel = "chat";
    if (has_ch) channel = "published:" + (ch["kind"].truthy() ? py::str(ch["kind"]) : std::string("api"));
    const std::string user = host_->user();
    return Json::object({{"user_message", user_text_},
                         {"channel", channel},
                         {"date", std::format("{:04}-{:02}-{:02}", today.y, today.m, today.d)},
                         {"time", std::format("{:02}:{:02}", tm.tm_hour, tm.tm_min)},
                         {"user_id", has_ch ? (ch["end_user"].truthy() ? py::str(ch["end_user"]) : std::string())
                                            : (user.empty() ? std::string("owner") : user)},
                         {"agent", host_->agent_name()},
                         {"conversation_id", host_->session_id()}});
}

Status FlowRun::assign(const std::string& name, Json value) {
    if (name.starts_with("sys.")) return std::unexpected(flow_error("System variables are read-only."));
    if (value.is_string()) {
        value = Json(std::string(py::head(value.str(), kMaxText)));
    } else if (value.is_array()) {
        Json a = Json::array();
        for (std::size_t i = 0; i < value.size() && i < kMaxListItems; ++i) a.push_back(value[i]);
        value = std::move(a);
    } else if (!value.is_null() && !value.is_number() && !value.is_bool()) {
        value = Json(std::string(py::head(to_text(value), kMaxText)));
    }
    const bool global = name.starts_with("global.");
    const std::string bucket_name = global ? "globals" : "vars";
    const std::string key = global ? name.substr(7) : name;
    Json bucket = state_[bucket_name];
    if (!bucket.contains(key) && bucket.size() >= kMaxVars) return std::unexpected(flow_error("Too many variables."));
    const std::string shown(py::head(to_text(value), 200));
    bucket.set(key, std::move(value));
    state_.set(bucket_name, std::move(bucket));
    trace("var", Json::object({{"name", name}, {"value", shown}}));
    return {};
}

Prepared prepare_flows(const Json& flows) {
    Prepared p;
    p.flows = runnable(flows);
    const Json& defaults = default_system_flows();
    std::set<std::string> overridden;
    for (const auto& f : flows.items())
        if (f["system"].truthy()) overridden.insert(f["system"].str());
    for (const auto& kind : system_kinds()) {
        std::optional<Json> own;
        for (const auto& [_, f] : p.flows.members()) {
            if (f["system"] == Json(kind)) {
                own = f;
                break;
            }
        }
        if (own) {
            p.system.set(kind, *own);
        } else if (defaults.contains(kind) && !overridden.contains(kind)) {
            p.system.set(kind, defaults[kind]);
            p.flows.set(defaults[kind]["id"].str(), defaults[kind]);
        }
    }
    for (const auto& [id, f] : p.flows.members())
        if (!f["system"].truthy()) p.topic_ids.push_back(id);
    return p;
}

std::optional<std::pair<Json, std::string>> match_prepared(const Prepared& p, std::string_view text) {
    Json cands = Json::array();
    auto cand = [](const Json& f) {
        return Json::object({{"id", f["id"]}, {"enabled", true}, {"triggers", f["trigger"]["phrases"]}, {"regex", f["trigger"]["regex"]}});
    };
    for (const auto& id : p.topic_ids) cands.push_back(cand(p.flows[id]));
    if (p.system.contains("escalate")) cands.push_back(cand(p.system["escalate"]));
    const Json hit = feat_agent::match_topic(cands, text);
    if (!hit.is_object()) return std::nullopt;
    return std::pair<Json, std::string>{p.flows[hit["topic"]["id"].str()], py::str(hit["trigger"])};
}

Result<Json> match_flow(const Json& agent, std::string_view text) {
    auto flows = clean_flows(agent["flows"]);
    if (!flows) return std::unexpected(flows.error());
    const auto hit = match_prepared(prepare_flows(*flows), text);
    if (!hit) return Json::object({{"flow", Json()}, {"name", Json()}, {"trigger", Json()}});
    return Json::object({{"flow", hit->first["id"]}, {"name", hit->first["name"]}, {"trigger", hit->second}});
}

std::pair<Json, bool> FlowRun::intent(const std::string& text) {
    Json cands = Json::array();
    for (const auto& id : p_.topic_ids) {
        const Json& f = p_.flows[id];
        if (f["trigger"]["intent"].truthy() && !py::strip(f["description"].string_or("")).empty()) cands.push_back(f);
    }
    const std::string model = host_->model_id();
    if (cands.size() == 0 || py::strip(text).empty() || model.empty()) return {Json(), false};
    Json key_flows = Json::array();
    for (const auto& f : cands.items()) key_flows.push_back(Json(Json::Array{f["id"], f["name"], f["description"]}));
    const std::string key = python_json_dumps(Json(Json::Array{host_->agent()["id"], Json(model),
                                                               Json(std::string(py::head(text, 1500))), key_flows}));
    std::pair<std::int64_t, double> got;
    if (auto hit = intent_cache().get(key)) {
        got = *hit;
    } else {
        const std::string reply = host_->quiet(intent_prompt(cands, text));
        got = parse_intent(reply, static_cast<std::int64_t>(cands.size()));
        intent_cache().put(key, got);
    }
    const auto [num, conf] = got;
    if (num != 0 && conf >= cands[static_cast<std::size_t>(num - 1)]["trigger"]["threshold"].double_or(0.6))
        return {cands[static_cast<std::size_t>(num - 1)], false};
    return {Json(), true};
}

Json FlowRun::load_state() const {
    auto key = storage_.store != nullptr ? state_key(host_->user(), host_->session_id(), host_->temporary(), host_->agent_id())
                                         : std::nullopt;
    if (!key) {
        const Json& ts = req_["topic_state"];
        return ts.is_object() ? ts["flows"] : Json();
    }
    return storage_.store->load(*key);
}

void FlowRun::save() {
    auto key = storage_.store != nullptr ? state_key(host_->user(), host_->session_id(), host_->temporary(), host_->agent_id())
                                         : std::nullopt;
    if (!key) {
        host_->send(Json::object({{"type", "topic_state"},
                                  {"state", state_empty(state_) ? Json() : Json::object({{"flows", state_}})}}));
        return;
    }
    (void)storage_.store->save(*key, state_, now_seconds());   // Python logs and continues
}

void FlowRun::clear_flow() {
    state_.set("flow", Json());
    state_.set("node", Json());
    state_.set("awaiting", Json());
    state_.set("retries", 0);
    state_.set("vars", Json::object());
}

bool FlowRun::turn(const Json& client_messages) {
    const Json& agent = host_->agent();
    if (!agent.truthy() || host_->depth() != 0 || !host_->parent().empty() || req_["continue"].truthy() || host_->prefix_mode())
        return false;
    const Json last = client_messages.size() > 0 ? client_messages[client_messages.size() - 1] : Json();
    if (!last.truthy() || last["role"] != Json("user")) return false;
    bool any = false;
    for (const auto& f : agent["flows"].items())
        if (f.is_object() && (!f.contains("enabled") || f["enabled"].truthy())) any = true;
    if (!any) return false;
    auto cleaned = clean_flows(agent["flows"]);
    if (!cleaned) {
        host_->send(Json::object({{"type", "error"}, {"message", cleaned.error().message}}));
        return true;
    }
    p_ = prepare_flows(*cleaned);
    user_text_ = message_text(last);
    state_ = clean_state(load_state(), p_.flows);
    const Json& ts = req_["topic_state"];
    if (ts.is_object() && ts.contains("flows")) host_->forget_topic_state();

    if (state_["agent"].truthy()) {
        const Json target = host_->resolve_agent(state_["agent"].str());
        if (target.truthy() && switch_agent(target)) return false;
        state_.set("agent", Json());
    }

    auto matched = match_prepared(p_, user_text_);
    if (state_["awaiting"].truthy() && (!matched || matched->first["id"] == state_["flow"])) {
        const Json flow = p_.flows[state_["flow"].str()];
        label_ = py::str(flow["name"]);
        return run(flow, state_["awaiting"].str(), user_text_);
    }
    if (state_["flow"].truthy()) {
        trace("interrupted", Json::object({{"flow", state_["flow"]}}));
        clear_flow();
    }
    bool unsure = false;
    if (!matched) {
        auto [flow, u] = intent(user_text_);
        unsure = u;
        if (flow.truthy()) matched = std::pair<Json, std::string>{flow, "intent"};
    }
    bool first = true;
    for (const auto& m : client_messages.items())
        if (m["role"] == Json("assistant")) first = false;
    if (!matched && first && p_.system.contains("greeting")) matched = std::pair<Json, std::string>{p_.system["greeting"], "conversation start"};
    if (!matched && p_.system.contains("fallback"))
        matched = std::pair<Json, std::string>{p_.system["fallback"], unsure ? "model unsure" : "nothing matched"};
    if (!matched) {
        save();
        return false;
    }
    return start(matched->first, matched->second);
}

bool FlowRun::start(const Json& flow, const std::string& trigger) {
    state_.set("flow", flow["id"]);
    state_.set("node", flow["start"]);
    state_.set("awaiting", Json());
    state_.set("retries", 0);
    Json vars = Json::object();
    Json globals = state_["globals"];
    for (const auto& v : flow["variables"].items()) {
        const std::string name = py::str(v["name"]);
        if (v["scope"] == Json("flow")) {
            vars.set(name, v["default"]);
        } else if (!globals.contains(name)) {
            globals.set(name, v["default"]);
        }
    }
    state_.set("vars", std::move(vars));
    state_.set("globals", std::move(globals));
    label_ = py::str(flow["name"]);
    trace("started", Json::object({{"flow", flow["id"]}, {"name", flow["name"]}, {"trigger", trigger},
                                   {"system", flow["system"].truthy() ? flow["system"] : Json()}}));
    if (flow["system"] == Json("escalate")) trace("escalate", Json::object({{"flow", flow["id"]}}));
    return run(flow, flow["start"].str(), std::nullopt);
}

FlowRun::Handoff FlowRun::handoff_terms(const Json& current_policy, std::string_view current_mode, bool current_tools_enabled,
                                        const Json& target) {
    Handoff h;
    h.policy = current_policy;
    if (target.contains("_handoff_policy")) {
        const Json& other = target["_handoff_policy"];
        if (h.policy.is_null()) {
            h.policy = other;   // narrow_policy(None, b) -> dict(b) (None when b is None)
        } else if (!other.is_null()) {
            h.policy = feat_agent::narrow_policy(h.policy, other);
        }
    }
    const std::string target_mode = target.contains("permission_mode") && target["permission_mode"].is_string()
                                        ? target["permission_mode"].str() : std::string("ask");
    h.mode = stricter_mode(current_mode, target_mode);
    if (h.mode == "auto" && !h.policy.is_null() && (!h.policy["auto_mode"].truthy() || h.policy["no_approval"].truthy()))
        h.mode = "ask";
    h.tools_enabled = current_tools_enabled && (!target.contains("tools_enabled") || target["tools_enabled"].truthy());
    return h;
}

bool FlowRun::switch_agent(const Json& target_in) {
    Json target = target_in;
    const Handoff h = handoff_terms(host_->policy(), host_->mode(), host_->tools_enabled(), target);
    target.erase("_handoff_policy");
    return host_->switch_agent(target, h.policy, h.mode, h.tools_enabled);
}

bool FlowRun::run(const Json& flow, const std::string& node_id, std::optional<std::string> answer) {
    auto outcome = execute(flow, node_id, std::move(answer));
    if (!outcome && outcome.error().code == "cancelled") return true;
    Outcome out = Outcome::end;
    if (outcome) {
        out = *outcome;
    } else {
        trace("error", Json::object({{"flow", flow["id"]}, {"node", state_["node"]},
                                     {"message", std::string(py::head(outcome.error().message, 300))}}));
        clear_flow();
        if (p_.system.contains("error") && flow["id"] != p_.system["error"]["id"]) {
            const Json err = p_.system["error"];
            label_ = py::str(err["name"]);
            steps_ = kMaxStepsPerTurn - 10;   // the error flow gets a small budget of its own
            auto again = execute(err, err["start"].str(), std::nullopt);
            if (!again && again.error().code == "cancelled") return true;
            if (again) {
                out = *again;
            } else {
                trace("error", Json::object({{"flow", err["id"]}, {"message", std::string(py::head(again.error().message, 300))}}));
                out = Outcome::end;
            }
        }
    }
    switch (out) {
    case Outcome::wait: save(); return true;
    case Outcome::agent:
        clear_flow();
        save();
        return false;
    case Outcome::end_conversation: state_ = new_state(); break;
    case Outcome::end: clear_flow(); break;
    }
    save();
    return true;
}

Result<FlowRun::Outcome> FlowRun::execute(Json flow, std::string node_id, std::optional<std::string> answer) {
    auto index = [](const Json& f) {
        std::unordered_map<std::string, Json> m;
        for (const auto& n : f["nodes"].items()) m.insert_or_assign(n["id"].str(), n);
        return m;
    };
    auto nodes = index(flow);
    std::optional<std::string> resume = answer ? std::optional<std::string>(node_id) : std::nullopt;
    const Lookup look = [this](std::string_view n) { return lookup(n); };
    while (!node_id.empty()) {
        if (host_->stop().stop_requested()) return std::unexpected(Error{"cancelled", "cancelled", 499});
        if (++steps_ > kMaxStepsPerTurn)
            return std::unexpected(flow_error(std::format("The flow ran {} steps without waiting for the user and was stopped.", kMaxStepsPerTurn)));
        auto it = nodes.find(node_id);
        if (it == nodes.end()) return std::unexpected(flow_error(std::format("The flow points to a node that does not exist ({}).", node_id)));
        const Json node = it->second;
        state_.set("node", node_id);
        const std::string t = node["type"].str();
        if (!resume || node_id != *resume)
            trace("node", Json::object({{"flow", flow["id"]}, {"node", node_id}, {"node_type", t}}));
        if (t == "message") {
            say(render(node["text"].string_or(""), look));
            node_id = node["next"].str();
        } else if (t == "question") {
            if (resume && node_id == *resume) {
                resume.reset();
                auto [ok, value] = extract(node["entity"].str(), answer.value_or(""), node["options"], node["pattern"].string_or(""),
                                           today_ ? *today_ : local_today());
                if (ok) {
                    if (auto s = assign(node["var"].str(), std::move(value)); !s) return std::unexpected(s.error());
                    state_.set("awaiting", Json());
                    state_.set("retries", 0);
                    node_id = node["next"].str();
                    continue;
                }
                const std::int64_t retries = state_["retries"].int_or(0) + 1;
                state_.set("retries", retries);
                trace("invalid", Json::object({{"flow", flow["id"]}, {"node", node_id}, {"retries", retries}}));
                if (retries > node["max_retries"].int_or(2)) {
                    state_.set("awaiting", Json());
                    state_.set("retries", 0);
                    node_id = node["fail_next"].str();
                    if (node_id.empty()) say("Sorry, I couldn't understand that answer.");
                    continue;
                }
                const std::string retry = node["retry_text"].truthy() ? node["retry_text"].str()
                                                                      : "Sorry, I didn't get that. " + node["text"].str();
                say(render(retry, look));
                state_.set("awaiting", node_id);
                return Outcome::wait;
            }
            if (node["skip_if_known"].truthy() && !py::strip(to_text(lookup(node["var"].str()))).empty()) {
                node_id = node["next"].str();
                continue;
            }
            say(render(node["text"].string_or(""), look));
            if (node["entity"] == Json("choice") && node["options"].size() > 0)
                host_->send(Json::object({{"type", "flow"}, {"event", "choices"}, {"options", node["options"]}}));
            state_.set("awaiting", node_id);
            state_.set("retries", 0);
            trace("waiting", Json::object({{"flow", flow["id"]}, {"node", node_id}, {"var", node["var"]}}));
            return Outcome::wait;
        } else if (t == "condition") {
            std::string target = node["else_next"].str();
            Json which = "else";
            std::int64_t i = 0;
            for (const auto& b : node["branches"].items()) {
                ++i;
                auto v = eval_expr(b["expr"].string_or(""), look);
                if (!v) return std::unexpected(v.error());
                if (truthy(*v)) {
                    target = b["next"].str();
                    which = Json(i);
                    break;
                }
            }
            trace("branch", Json::object({{"flow", flow["id"]}, {"node", node_id}, {"branch", which},
                                          {"to", target.empty() ? Json() : Json(target)}}));
            node_id = target;
        } else if (t == "set") {
            auto v = eval_expr(node["expr"].string_or(""), look);
            if (!v) return std::unexpected(v.error());
            if (auto s = assign(node["var"].str(), std::move(*v)); !s) return std::unexpected(s.error());
            node_id = node["next"].str();
        } else if (t == "tool") {
            auto ok = tool(node);
            if (!ok) return std::unexpected(ok.error());
            node_id = *ok || !node["error_next"].truthy() ? node["next"].str() : node["error_next"].str();
        } else if (t == "generate") {
            if (auto s = generate(node); !s) return std::unexpected(s.error());
            node_id = node["next"].str();
        } else if (t == "goto_flow") {
            const std::string to = node["flow"].str();
            if (!p_.flows.contains(to)) return std::unexpected(flow_error("The flow to hand off to is missing, disabled or has errors."));
            const Json target = p_.flows[to];
            trace("handoff", Json::object({{"flow", flow["id"]}, {"to_flow", target["id"]}}));
            trace("ended", Json::object({{"flow", flow["id"]}, {"reason", "handoff"}}));
            state_.set("flow", target["id"]);
            state_.set("vars", Json::object());
            state_.set("awaiting", Json());
            state_.set("retries", 0);
            Json vars = Json::object();
            for (const auto& v : target["variables"].items())
                if (v["scope"] == Json("flow")) vars.set(py::str(v["name"]), v["default"]);
            state_.set("vars", std::move(vars));
            label_ = py::str(target["name"]);
            trace("started", Json::object({{"flow", target["id"]}, {"name", target["name"]}, {"trigger", "handoff"}}));
            flow = target;
            nodes = index(flow);
            node_id = flow["start"].str();
        } else if (t == "goto_agent") {
            const Json target = host_->resolve_agent(node["agent"].str());
            if (!target.truthy()) return std::unexpected(flow_error("The agent to hand off to is not available here."));
            // The switch is applied first (it sends nothing) so that a run that cannot switch fails before any text.
            if (!switch_agent(target)) return std::unexpected(flow_error("The agent to hand off to is not available here."));
            say(render(node["text"].string_or(""), look));
            trace("handoff", Json::object({{"flow", flow["id"]}, {"to_agent", node["agent"]}, {"name", target["name"]}}));
            trace("ended", Json::object({{"flow", flow["id"]}, {"reason", "handoff"}}));
            state_.set("agent", node["agent"]);
            return Outcome::agent;
        } else if (t == "end") {
            say(render(node["text"].string_or(""), look));
            trace("ended", Json::object({{"flow", flow["id"]}, {"reason", node["scope"]}}));
            if (node["scope"] == Json("conversation")) {
                trace("conversation_end", Json::object());
                return Outcome::end_conversation;
            }
            return Outcome::end;
        } else {
            node_id.clear();   // an unknown type ends the walk (clean_node never produces one)
        }
    }
    trace("ended", Json::object({{"flow", flow["id"]}, {"reason", "end"}}));
    return Outcome::end;
}

Result<bool> FlowRun::tool(const Json& node) {
    const std::vector<std::string> tools = host_->tool_names();
    const std::string name = node["tool"].str();
    if (std::ranges::find(tools, name) == tools.end()) {
        if (node["error_next"].truthy()) {
            if (node["var"].truthy())
                if (auto s = assign(node["var"].str(), Json(std::format("Tool '{}' is not available.", name))); !s)
                    return std::unexpected(s.error());
            return false;
        }
        return std::unexpected(flow_error(std::format("The tool '{}' is not available to this agent here.", name)));
    }
    const Lookup look = [this](std::string_view n) { return lookup(n); };
    const Json call = Json::object({{"id", "call_" + ids::uuid4_hex().substr(0, 12)}, {"name", name},
                                    {"arguments", render_value(node["args"], look)}});
    if (!started_) host_->send(Json::object({{"type", "assistant_start"}, {"topic", label_}}));
    Json ev = Json::object({{"type", "tool_call"}});
    for (const auto& [k, v] : call.members()) ev.set(k, v);
    host_->send(std::move(ev));
    const FlowHost::CallResult r = host_->run_call(call);
    Json res = Json::object({{"type", "tool_result"}, {"id", call["id"]}, {"name", name}, {"content", r.text}, {"is_error", r.is_error}});
    if (r.meta.truthy()) res.set("meta", r.meta);
    host_->send(std::move(res));
    started_ = false;
    if (node["var"].truthy())
        if (auto s = assign(node["var"].str(), Json(r.text)); !s) return std::unexpected(s.error());
    return !r.is_error;
}

Status FlowRun::generate(const Json& node) {
    const Json& agent = host_->agent();
    const Lookup look = [this](std::string_view n) { return lookup(n); };
    const std::string base(py::strip(agent["instructions"].string_or("")));
    const std::string instr(py::strip(render(node["instructions"].string_or(""), look)));
    std::string system;
    for (const std::string& x : {base, instr.empty() ? std::string() : "# Instructions for this reply\n" + instr}) {
        if (x.empty()) continue;
        if (!system.empty()) system += "\n\n";
        system += x;
    }
    if (node["knowledge"].truthy() && agent["knowledge"].truthy() && !py::strip(user_text_).empty()) {
        const Json k = host_->knowledge(user_text_);
        if (k.truthy()) {
            host_->send(Json::object({{"type", "sources"}, {"sources", k["sources"]}}));
            system += "\n\n# Knowledge\nBase your answer on these excerpts and cite the ones you use as [1], [2]. If they "
                      "do not contain the answer, say so.\n\n" + std::string(k["context"].string_or(""));
        }
    }
    Json msgs = Json::array();
    if (!system.empty()) msgs.push_back(Json::object({{"role", "system"}, {"content", system}}));
    msgs.push_back(Json::object({{"role", "user"}, {"content", user_text_.empty() ? std::string("(no message)") : user_text_}}));
    auto got = host_->generate(msgs, steps_, label_);
    started_ = false;
    if (!got) return std::unexpected(flow_error("The model could not answer."));
    if (node["var"].truthy()) {
        const Json& c = (*got)["content"];
        return assign(node["var"].str(), c.truthy() ? c : Json(""));
    }
    return {};
}

}   // namespace astrala::feat_flows
