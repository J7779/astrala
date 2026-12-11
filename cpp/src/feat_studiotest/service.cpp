// WP-14 feat_studiotest: the studiotest feature. Python reference: astrala/features/studiotest.py (editable,
// suite_row, run_row, resolve_target, base_request, unattended, make_turn_runner, make_judge, make_gate, execute_run,
// guarded_run / _check_request / OutputFilter / on_post_tool, every /api/studiotest route, maintenance).
//
// Deliberate differences (docs/status/studiotest.md): a suite run is unattended (unattended policy and every
// approval refused), not only approval-refusing. Guardrails are enforced on every run through feat_agent::RunGuard
// (guard.cpp); the pane and suites call svc.agent().run like every other channel.
#include "service.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <format>
#include <set>
#include <thread>

#include "astrala/app/context.hpp"
#include "astrala/app/errors.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/provider.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_providers/usage.hpp"
#include "astrala/feat_studiotest/guardrails.hpp"
#include "pytext.hpp"

namespace astrala::feat_studiotest {

using app::Context;
using app::HandlerResult;
using app::http_error;
using app::HttpError;
using app::JsonReply;

namespace {

std::string dumps(const Json& v) { return python_json_dumps(v); }   // json.dumps defaults (ensure_ascii=True)

Json parse_or(std::string_view text, Json fallback) {
    auto j = Json::parse(text);
    return j ? std::move(*j) : std::move(fallback);
}

std::string base_agent_id(std::string_view id) {
    return std::string(id.starts_with(kTestPrefix) ? id.substr(kTestPrefix.size()) : id);
}

}   // namespace

// ====================================================================== gate

bool stoppable_sleep(double seconds, std::stop_token stop) {
    std::mutex m;
    std::condition_variable_any cv;
    std::unique_lock lock(m);
    return !cv.wait_for(lock, stop, std::chrono::duration<double>(seconds), [] { return false; }) && !stop.stop_requested();
}

Gate make_gate(GateDeps deps) {
    auto waited = std::make_shared<double>(0.0);
    return [deps = std::move(deps), waited](std::stop_token stop) -> Status {
        if (!deps.server || !deps.has_principal) return {};
        const Json q = deps.quotas ? deps.quotas() : Json::object();
        if (q["tokens_day"].truthy()) {
            auto used = deps.tokens_used ? deps.tokens_used() : Result<std::int64_t>(0);
            // fail closed: a quota that cannot be read stops the run as a used-up one would
            if (!used || *used >= q["tokens_day"].int_or(0)) return fail(std::string(kQuotaStop), std::string(kQuotaTokens));
        }
        if (q["requests_min"].truthy()) {
            while (true) {
                if (stop.stop_requested()) return fail(std::string(kCancelled), "cancelled");
                auto [ok, retry] = deps.hit(q["requests_min"].int_or(0));
                if (ok) return {};
                const double wait = std::min(std::max(retry, kGateMinWait), kGateMaxWait);
                if (*waited + wait > kRunMaxWait) return fail(std::string(kQuotaStop), std::string(kQuotaRequests));
                *waited += wait;
                if (!deps.sleep(wait, stop)) return fail(std::string(kCancelled), "cancelled");
            }
        }
        return {};
    };
}

// ====================================================================== service

StudioTestService::StudioTestService(app::Services& svc) : svc_(&svc) {}

StudioTestService::~StudioTestService() { shutdown(); }

std::optional<Json> StudioTestService::guardrails(std::string_view agent_id) {
    auto row = svc_->db().one("SELECT config FROM st_guardrails WHERE agent_id=?", {base_agent_id(agent_id)});
    if (!row || !*row) return std::nullopt;
    auto parsed = Json::parse((**row).text_or("config", ""));
    if (!parsed) return std::nullopt;
    auto cfg = guard::normalize(*parsed);
    return cfg ? std::optional<Json>(std::move(*cfg)) : std::nullopt;
}

void StudioTestService::record_event(const Info& info, const Json& ev, const std::optional<std::string>& question) {
    const std::string detail(py::prefix(ev["detail"].truthy() ? py::to_str(ev["detail"]) : std::string(), kEventDetailChars));
    db::Value q;
    if (question) q = db::Value(guard::redact_pii(py::prefix(*question, kEventQuestionChars), guard::pii_types()).first);
    auto opt = [](const std::string& s) { return s.empty() ? db::Value() : db::Value(s); };
    auto txt = [](const Json& v) { return v.is_string() ? db::Value(v.str()) : db::Value(); };
    auto r = svc_->db().insert("st_guardrail_events", {{"ts", svc_->clock().now()}, {"agent_id", info.agent_id}, {"user_id", opt(info.user)},
                                                       {"session_id", opt(info.session_id)}, {"channel", opt(info.channel)},
                                                       {"test", info.test ? 1 : 0}, {"stage", txt(ev["stage"])}, {"kind", txt(ev["kind"])},
                                                       {"rule", txt(ev["rule"])}, {"action", txt(ev["action"])}, {"detail", detail},
                                                       {"question", q}});
    if (!r) svc_->log().write(app::LogLevel::error, "astrala.studiotest", "could not record a guardrail event: " + r.error().message);
}

std::optional<bool> StudioTestService::moderate(const Info& info, const Json& req, std::string_view text, std::string& why,
                                                std::stop_token stop) {
    auto& m = svc_->models();
    std::string model = info.cfg["moderation"]["model"].string_or("").empty() ? std::string() : info.cfg["moderation"]["model"].str();
    if (model.empty()) model = req["_agent"]["model"].string_or("").empty() ? std::string(req["model"].string_or("")) : req["_agent"]["model"].str();
    if (model.empty()) model = m.default_model();
    if (!model.empty()) {
        const std::string r = m.resolve(model);
        if (!r.empty()) model = r;
    }
    if (model.empty()) {
        why = "no model for moderation";
        return std::nullopt;
    }
    std::string out;
    std::optional<std::string> error;
    app::ChatRequest cr{guard::moderation_messages(info.cfg["moderation"]["policy"].string_or(""), text), Json::array(),
                        Json::object({{"temperature", 0}, {"max_tokens", 64}})};
    app::StreamOptions so;
    so.user = info.user.empty() ? "owner" : info.user;
    m.stream(model, cr, so, [&](const app::ProviderEvent& ev) {
        if (ev.kind == app::ProviderEvent::Kind::text) out += ev.text;
        else if (ev.kind == app::ProviderEvent::Kind::error) error = ev.text;
        return !error.has_value();
    }, stop);
    if (error) {
        why = "moderation failed (RuntimeError)";
        return std::nullopt;
    }
    auto [ok, reason] = guard::parse_verdict(out);
    why = reason;
    return ok;
}

// ---------------------------------------------------------------- moderation verdict cache (_MOD_CACHE)

std::string StudioTestService::mod_key(const Info& info, std::string_view text) {
    // _mod_key: sha256 of agent id, policy, moderation model and the exact text, joined by NUL.
    const Json& m = info.cfg["moderation"];
    std::string key = info.agent_id;
    for (std::string_view part : {std::string_view(m["policy"].string_or("")), std::string_view(m["model"].string_or("")), text}) {
        key += '\0';
        key += part;
    }
    return crypto::sha256_hex(key);
}

std::optional<std::pair<bool, std::string>> StudioTestService::mod_get(const std::string& key) {
    std::scoped_lock l(mod_mu_);
    auto it = mod_cache_.find(key);
    if (it == mod_cache_.end()) return std::nullopt;
    return it->second;
}

void StudioTestService::mod_remember(const std::string& key, std::pair<bool, std::string> verdict) {
    std::scoped_lock l(mod_mu_);
    if (auto it = mod_cache_.find(key); it != mod_cache_.end()) {
        it->second = std::move(verdict);   // an OrderedDict assignment keeps the old position
        return;
    }
    mod_cache_.emplace(key, std::move(verdict));
    mod_order_.push_back(key);
    while (mod_order_.size() > kModCacheMax) {
        mod_cache_.erase(mod_order_.front());
        mod_order_.pop_front();
    }
}

std::pair<std::optional<bool>, std::string> StudioTestService::moderate_text(const Info& info, const Json& req, const std::string& text,
                                                                             std::stop_token stop) {
    const std::string key = mod_key(info, text);
    if (auto hit = mod_get(key)) return {hit->first, hit->second};
    std::string why;
    auto ok = moderate(info, req, text, why, stop);
    if (ok) mod_remember(key, {*ok, why});
    return {ok, why};
}

std::pair<std::optional<bool>, std::string> StudioTestService::moderate_history(const Info& info, const Json& req,
                                                                                const std::vector<std::string>& texts, std::stop_token stop) {
    std::vector<std::string> todo;
    std::set<std::string> seen;
    for (const auto& t : texts) {
        if (!seen.insert(t).second) continue;
        auto hit = mod_get(mod_key(info, t));
        if (!hit) todo.push_back(t);
        else if (!hit->first) return {hit->first, hit->second};
    }
    auto judge = [&](const std::vector<std::string>& group) -> std::pair<std::optional<bool>, std::string> {
        if (group.size() == 1) return moderate_text(info, req, group[0], stop);
        std::string joined;
        for (const auto& g : group) joined += (joined.empty() ? "" : "\n\n---\n\n") + g;
        std::string why;
        auto ok = moderate(info, req, joined, why, stop);
        if (ok == std::optional<bool>(true))
            for (const auto& g : group) mod_remember(mod_key(info, g), {true, why});   // only a pass is shared by the group
        return {ok, why};
    };
    std::vector<std::string> batch;
    std::size_t batch_chars = 0;
    for (const auto& t : todo) {
        if (!batch.empty() && batch_chars + py::len(t) > kModBatchChars) {
            auto r = judge(batch);
            if (r.first != std::optional<bool>(true)) return r;
            batch.clear();
            batch_chars = 0;
        }
        batch.push_back(t);
        batch_chars += py::len(t);
    }
    if (!batch.empty()) {
        auto r = judge(batch);
        if (r.first != std::optional<bool>(true)) return r;
    }
    return {true, ""};
}

// _check_request: every user message of the transcript (and a per-chat system prompt) is checked; a blocked one
// refuses the run, a redacted one is replaced. Returns the refusal text, or nullopt to run `req` (possibly changed).
namespace {
// Every text the client wrote in a user message, as Python's _user_slots joins them: its content, then the text of each
// attached file (a parts-list content counts by its text parts).
std::string user_slots_text(const Json& m) {
    std::string out;
    bool any = false;
    auto add = [&](std::string_view t) {
        if (any) out += "\n\n";
        out += t;
        any = true;
    };
    if (m["content"].is_string()) add(m["content"].str());
    else if (m["content"].is_array()) add(guard::split_content(m["content"]).first);
    if (m["files"].is_array())
        for (const auto& f : m["files"].items())
            if (f.is_object() && f["text"].is_string()) add(f["text"].str());
    return out;
}
}  // namespace

std::optional<std::string> StudioTestService::check_request(const Info& info, Json& req, const app::EmitFn& emit, std::stop_token stop) {
    const Json& cfg = info.cfg;
    Json msgs = req["messages"].is_array() ? req["messages"] : Json::array();
    const std::string refusal = cfg["blocked"]["refusal"].string_or("").empty() ? std::string() : cfg["blocked"]["refusal"].str();
    const std::string refusal_s(py::strip(refusal));
    std::set<std::string> exempt{refusal_s, std::string(py::strip(cfg["output"]["message"].string_or("")))};
    const auto& items = msgs.items();
    const std::optional<std::size_t> newest =
        (!items.empty() && items.back().is_object() && items.back()["role"].string_or("") == "user" && !req["continue"].truthy())
            ? std::optional<std::size_t>(items.size() - 1) : std::nullopt;
    std::set<std::size_t> drop;
    std::map<std::size_t, Json> replace;
    std::vector<std::string> to_moderate;   // history_mod
    std::optional<std::string> newest_text;
    auto note = [&](const Json& events, std::optional<std::size_t> index, const std::optional<std::string>& question, bool blocked) {
        for (const auto& e0 : events.items()) {
            if (index != newest && e0["action"].string_or("") != "block") continue;
            Json e = e0;
            e.set("stage", "input");
            record_event(info, e, blocked ? question : std::nullopt);
            Json ev = Json::object({{"type", "guardrail"}});
            for (const auto& [k, v] : e.members()) ev.set(k, v);
            if (index != newest) ev.set("message_index", index ? Json(*index) : Json("system_prompt"));
            (void)emit(std::move(ev));
        }
    };
    auto said = [&](std::size_t i) -> std::optional<std::string> {
        if (i + 1 >= items.size()) return std::nullopt;
        const Json& n = items[i + 1];
        if (n.is_object() && n["role"].string_or("") == "assistant" && n["content"].is_string()) return std::string(py::strip(n["content"].str()));
        return std::nullopt;
    };
    for (std::size_t i = 0; i < items.size(); ++i) {
        const Json& m = items[i];
        if (!m.is_object() || drop.contains(i)) continue;
        const std::string_view role = m["role"].string_or("");
        if (role == "user") {
            const std::string joined = user_slots_text(m);
            const auto answer = (newest && i == *newest) ? std::nullopt : said(i);
            if (answer && *answer == refusal_s) {
                drop.insert(i);
                drop.insert(i + 1);
                continue;
            }
            const Json res = guard::check_input(cfg, joined);
            if (res["action"].string_or("") == "block") {
                if (answer && *answer == py::strip(py::to_str(res["refusal"]))) {
                    drop.insert(i);
                    drop.insert(i + 1);
                    continue;
                }
                note(res["events"], i, joined, true);
                return py::to_str(res["refusal"]);
            }
            note(res["events"], i, std::nullopt, false);
            std::string seen = joined;
            if (res["text"].string_or("") != joined) {
                Json copy = m;
                if (m["files"].is_array()) {
                    Json files = Json::array();
                    for (const auto& f : m["files"].items()) {
                        Json g = f;
                        if (f.is_object() && f["text"].is_string()) g.set("text", guard::redact_input(cfg, f["text"].str()).first);
                        files.push_back(std::move(g));
                    }
                    copy.set("files", std::move(files));
                }
                if (m["content"].is_string()) copy.set("content", guard::redact_input(cfg, m["content"].str()).first);
                seen = user_slots_text(copy);
                replace[i] = std::move(copy);
            }
            if (!py::strip(seen).empty() && cfg["moderation"]["enabled"].truthy()) {
                if (py::len(seen) > guard::kMaxScan) {
                    note(Json(Json::Array{Json::object({{"kind", "input_length"}, {"rule", "max_moderation"}, {"action", "block"},
                                                        {"detail", std::format("{} characters (moderation reads at most {})", py::len(seen), guard::kMaxScan)}})}),
                         i, std::nullopt, true);
                    return std::format("Your message is too long for this agent (limit {} characters).", guard::kMaxScan);
                }
                auto parts = guard::windows(seen, guard::kModerationChars, 500);
                std::size_t first = 0;
                if (newest && i == *newest && !parts.empty()) {
                    newest_text = std::string(parts[0]);
                    first = 1;
                }
                for (std::size_t k = first; k < parts.size(); ++k) to_moderate.emplace_back(parts[k]);
            }
        } else if ((role == "assistant" || role == "summary") && cfg["blocked"]["check_output"].truthy() && m["content"].is_string() &&
                   !exempt.contains(std::string(py::strip(m["content"].str())))) {
            const Json hit = guard::blocked_match(cfg, m["content"].str());
            if (!hit.is_null()) {
                note(Json(Json::Array{Json::object({{"kind", "blocked"}, {"rule", hit["rule"]}, {"action", "block"}, {"detail", hit["value"]}})}), i,
                     m["content"].str(), true);
                return refusal;
            }
        }
    }
    if (req["system_prompt"].is_string() && !py::strip(req["system_prompt"].str()).empty()) {
        const std::string sp = req["system_prompt"].str();
        const Json res = guard::check_input(cfg, sp);
        if (res["action"].string_or("") == "block") {
            note(res["events"], std::nullopt, sp, true);
            return py::to_str(res["refusal"]);
        }
        if (res["text"].string_or("") != sp) req.set("system_prompt", res["text"]);
        for (auto w : guard::windows(py::prefix(req["system_prompt"].str(), guard::kMaxScan), guard::kModerationChars, 500)) to_moderate.emplace_back(w);
    }
    if (cfg["moderation"]["enabled"].truthy()) {   // fails closed: an unclear or failed verdict refuses
        auto refuse = [&](const std::string& why, bool history, const std::string& text) {
            Json e = Json::object({{"kind", "moderation"}, {"rule", "policy"}, {"action", "block"},
                                   {"detail", why.empty() ? std::string("the moderation model refused the message") : why}, {"stage", "input"}});
            record_event(info, e, text);
            Json ev = Json::object({{"type", "guardrail"}});
            for (const auto& [k, v] : e.members()) ev.set(k, v);
            if (history) ev.set("message_index", "history");
            (void)emit(std::move(ev));
        };
        if (!to_moderate.empty()) {
            auto [ok, why] = moderate_history(info, req, to_moderate, stop);
            if (ok != std::optional<bool>(true)) {
                refuse(why, true, to_moderate.back());
                return refusal;
            }
        }
        if (newest_text) {
            auto [ok, why] = moderate_text(info, req, *newest_text, stop);
            if (ok != std::optional<bool>(true)) {
                refuse(why, false, *newest_text);
                return refusal;
            }
        }
    }
    if (!drop.empty() || !replace.empty()) {
        Json kept = Json::array();
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (drop.contains(i)) continue;
            kept.push_back(replace.contains(i) ? replace[i] : items[i]);
        }
        req.set("messages", std::move(kept));
    }
    return std::nullopt;
}

StudioTestService::Info StudioTestService::info_of(const Json& req) {
    const std::string agent_id = req["_agent"]["id"].is_string() ? req["_agent"]["id"].str()
                                 : req["agent_id"].is_string()   ? req["agent_id"].str() : std::string("default");
    Info info;
    info.agent_id = base_agent_id(agent_id);
    info.test = agent_id.starts_with(kTestPrefix);
    info.user = req["_user"].is_string() ? req["_user"].str() : std::string("owner");
    info.session_id = (!req["temporary"].truthy() && req["session_id"].is_string()) ? req["session_id"].str() : std::string();
    info.channel = req["_channel"]["key_id"].is_string() ? req["_channel"]["key_id"].str() : std::string();
    info.env = req["_st_env"].is_string() ? req["_st_env"].str() : std::string();
    info.trace = req["_st_trace"].is_string() ? req["_st_trace"].str() : std::string();
    return info;
}

// ====================================================================== runs

Gate StudioTestService::gate_for(const app::Principal& principal) {
    GateDeps deps;
    deps.server = svc_->config().is_server();
    deps.has_principal = true;
    app::Services* svc = svc_;
    const app::Principal p = principal;
    deps.quotas = [svc, p] { return svc->auth().quotas_for(p); };
    deps.tokens_used = [svc, p] { return feat_providers::usage_tokens_used(svc->db(), p.id); };
    deps.hit = [svc, p](std::int64_t limit) { return svc->auth().hit("chat:" + p.id, limit, kRateWindow); };
    deps.sleep = stoppable_sleep;
    return make_gate(std::move(deps));
}

RunTurn StudioTestService::turn_runner(const Json& base_req, const app::Principal& principal, bool deny_approvals, Gate gate,
                                       std::stop_token stop) {
    return [this, base_req, principal, deny_approvals, gate = std::move(gate), stop](const Json& messages, const Json& state) -> Result<TurnOutcome> {
        if (stop.stop_requested()) return fail(std::string(kCancelled), "cancelled");
        if (gate)
            if (auto g = gate(stop); !g) return std::unexpected(g.error());
        std::string query;
        for (const auto& m : messages.items()) {
            if (m["role"].string_or("") == "user") query = m["content"].is_string() ? m["content"].str() : py::to_str(m["content"]);
        }
        Trace trace(query);
        feat_agent::Recorder rec(messages);
        Json req = base_req;
        req.set("messages", messages);
        req.set("topic_state", state);
        std::mutex mu;
        const std::string token = register_trace(&trace, &mu);
        req.set("_st_trace", token);
        const app::EmitFn emit = [&](app::Event ev) -> bool {
            {
                std::scoped_lock l(mu);
                trace.feed(ev);
                rec.feed(ev);
            }
            if (ev["type"].string_or("") == "permission" && deny_approvals) {
                // nobody is there to answer in an unattended run: refuse (the trace records it as "denied")
                (void)svc_->agent().resolve_permission(ev["id"].string_or(""), "deny", principal, Json());
            }
            return !stop.stop_requested();
        };
        auto st = svc_->agent().run(req, emit, stop);   // guarded once, by this package's RunGuard
        unregister_trace(token);
        if (stop.stop_requested()) return fail(std::string(kCancelled), "cancelled");
        if (!st) return std::unexpected(st.error());
        std::scoped_lock l(mu);
        return TurnOutcome{trace.result(), rec.result(), trace.topic_state() ? *trace.topic_state() : state};
    };
}

Judge StudioTestService::judge_for(const std::string& model, const app::Principal& principal, Gate gate, std::stop_token stop) {
    return [this, model, principal, gate = std::move(gate), stop](std::string_view criterion, std::string_view user, std::string_view reply)
               -> Result<std::pair<std::optional<bool>, std::string>> {
        auto& m = svc_->models();
        std::string mid = model.empty() ? m.default_model() : m.resolve(model);
        if (mid.empty()) mid = model;
        if (mid.empty()) return std::pair<std::optional<bool>, std::string>(std::nullopt, "no model available");
        if (gate)
            if (auto g = gate(stop); !g) return std::unexpected(g.error());
        std::string out;
        std::optional<std::string> error;
        std::int64_t tokens = 0;
        app::ChatRequest cr{judge_messages(criterion, user, reply), Json::array(), Json::object({{"temperature", 0}, {"max_tokens", 200}})};
        app::StreamOptions so;
        so.user = principal.id;
        m.stream(mid, cr, so, [&](const app::ProviderEvent& ev) {
            if (ev.kind == app::ProviderEvent::Kind::text) out += ev.text;
            else if (ev.kind == app::ProviderEvent::Kind::error) error = ev.text;
            else if (ev.kind == app::ProviderEvent::Kind::done) tokens = ev.stats.prompt_tokens.value_or(0) + ev.stats.output_tokens.value_or(0);
            return !error.has_value() && !stop.stop_requested();
        }, stop);
        if (stop.stop_requested()) return fail(std::string(kCancelled), "cancelled");
        if (error) return std::pair<std::optional<bool>, std::string>(std::nullopt, std::string(py::prefix(*error, 200)));
        // the judge's tokens count against the account's quota like any reply
        if (tokens > 0) (void)feat_providers::usage_add(svc_->db(), principal.id, tokens, 0);
        return guard::parse_verdict(out, "PASS", "FAIL");
    };
}

void StudioTestService::execute_run(const std::string& run_id, const Json& suite, const Json& cases, const Json& base_req,
                                    const std::string& model, const app::Principal& principal, const std::shared_ptr<Task>& task) {
    auto& db = svc_->db();
    const std::stop_token stop = task->stop.get_token();
    Gate gate = gate_for(principal);
    const RunTurn run_turn = turn_runner(base_req, principal, true, gate, stop);
    const std::string judge_model = model.empty() ? std::string(base_req["_agent"]["model"].string_or("")) : model;
    const Judge judge = judge_for(judge_model, principal, gate, stop);
    Json results = Json::array();
    std::optional<Error> stopped;
    for (const auto& c : cases.items()) {
        auto r = run_case(c, run_turn, judge);
        if (!r) {
            stopped = r.error();
            break;
        }
        results.push_back(std::move(*r));
        std::int64_t passed = 0;
        for (const auto& x : results.items()) passed += x["ok"].truthy() ? 1 : 0;
        (void)db.execute("UPDATE st_runs SET results=?, passed=?, failed=? WHERE id=?",
                         {dumps(results), passed, static_cast<std::int64_t>(results.size()) - passed, run_id});
    }
    const double now = svc_->clock().now();
    if (stopped && stopped->code == kCancelled) {
        (void)db.execute("UPDATE st_runs SET status='cancelled', finished=? WHERE id=?", {now, run_id});
    } else if (stopped) {
        const std::string msg = stopped->code == kQuotaStop ? stopped->message : std::format("RuntimeError: {}", stopped->message);
        (void)db.execute("UPDATE st_runs SET status='error', finished=?, error=? WHERE id=?", {now, std::string(py::prefix(msg, 500)), run_id});
    } else {
        auto prev = db.one("SELECT results FROM st_runs WHERE suite_id=? AND status='done' AND id<>? ORDER BY started DESC LIMIT 1",
                           {suite["id"].str(), run_id});
        Json previous = Json::array();
        if (prev && *prev && (**prev).truthy("results")) previous = parse_or((**prev).text_or("results", "[]"), Json::array());
        const Json diff = diff_runs(previous, results);
        (void)db.execute("UPDATE st_runs SET status='done', finished=?, diff=? WHERE id=?", {now, dumps(diff), run_id});
    }
    if (auto old = db.query("SELECT id FROM st_runs WHERE suite_id=? ORDER BY started DESC LIMIT -1 OFFSET ?",
                            {suite["id"].str(), static_cast<std::int64_t>(kRunKeep)})) {
        for (const auto& o : *old) (void)db.execute("DELETE FROM st_runs WHERE id=?", {std::string(o.text_or("id", ""))});
    }
    task->done = true;
    std::scoped_lock l(mu_);
    tasks_.erase(run_id);
}

bool StudioTestService::running(std::string_view run_id) {
    std::scoped_lock l(mu_);
    return tasks_.contains(run_id);
}

void StudioTestService::shutdown() noexcept {
    std::vector<std::shared_ptr<Task>> all;
    {
        std::scoped_lock l(mu_);
        for (auto& [_, t] : tasks_) all.push_back(t);
    }
    for (auto& t : all) t->stop.request_stop();
    for (int i = 0; i < 500; ++i) {   // up to 5 s for the run threads to record their state
        {
            std::scoped_lock l(mu_);
            if (tasks_.empty()) return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

Json StudioTestService::maintenance() {
    auto& db = svc_->db();
    const double now = svc_->clock().now();
    auto n = db.execute("DELETE FROM st_guardrail_events WHERE ts < ?", {now - kEventDays * 86400.0});
    auto stale = db.execute("UPDATE st_runs SET status='error', error='interrupted' WHERE status='running' AND started < ?",
                            {now - kStaleRunSeconds});
    return Json::object({{"guardrail_events", n ? Json(n->rowcount) : Json()}, {"stale_runs", stale ? Json(stale->rowcount) : Json()}});
}

Status StudioTestService::startup() {
    std::weak_ptr<StudioTestService> weak = weak_from_this();
    // on_post_tool: a tool result that looks like prompt injection is flagged, recorded and wrapped (the C++ loop
    // uses the hook's text as the result the model sees: POST_TOOL_REPLACES).
    svc_->agent().add_post_tool_hook([weak](app::RunContext& run, std::string_view tool, const Json&, const app::ToolResult& result)
                                         -> std::optional<std::string> {
        auto self = weak.lock();
        if (!self) return std::nullopt;
        const std::string base = base_agent_id(run.agent_id());
        if (base.empty() || base == "default") return std::nullopt;
        auto cfg = self->guardrails(base);
        if (!cfg || !(*cfg)["enabled"].truthy() || !(*cfg)["injection"]["enabled"].truthy()) return std::nullopt;
        const auto sig = guard::injection_signals(result.text);
        if (sig.empty()) return std::nullopt;
        std::string joined;
        for (const auto& s : sig) joined += (joined.empty() ? "" : ", ") + s;
        Json ev = Json::object({{"kind", "injection"}, {"rule", "tool_result"}, {"action", "wrap"}, {"stage", "tool"},
                                {"detail", std::format("{}: {}", tool, joined)}});
        Info info;
        info.agent_id = base;
        info.test = run.agent_id().starts_with(kTestPrefix);
        info.user = run.user();
        info.session_id = run.temporary() ? std::string() : run.session_id();
        info.channel = run.channel()["key_id"].is_string() ? run.channel()["key_id"].str() : std::string();
        self->record_event(info, ev, std::nullopt);
        Json out = Json::object({{"type", "guardrail"}});
        for (const auto& [k, v] : ev.members()) out.set(k, v);
        (void)run.send(std::move(out));
        return guard::wrap_untrusted(result.text, std::format("tool {}", tool), sig);
    });
    svc_->studio().on_deleted([weak](std::string_view agent_id) {
        auto self = weak.lock();
        if (!self) return;
        for (std::string_view t : {"st_guardrails", "st_guardrail_events", "st_suites", "st_runs", "st_env", "st_env_history", "st_env_vars"})
            (void)self->svc_->db().execute(std::format("DELETE FROM {} WHERE agent_id=?", t), {std::string(agent_id)});
    });
    return {};
}

}   // namespace astrala::feat_studiotest
