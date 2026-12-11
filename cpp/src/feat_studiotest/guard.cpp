// WP-14 feat_studiotest: guardrails on every agent run through feat_agent::RunGuard. Python reference:
// astrala/features/studiotest.py install_enforcement: guarded_run / _check_request (check_input), on_session_start
// (env substitution), OutputFilter (filter / finish, retrieved-excerpt wrapping), the manager.stream wrapper and
// install_search_observer (trace observers).
//
// Deliberate differences (docs/status/studiotest.md):
//  - an agent whose saved guardrails cannot be read is refused (Python's load_guardrails returns None and runs it
//    unguarded);
//  - text stays held across mid-generation events (progress, context, ...); Python releases at any non-text event;
//  - until the studiotest service is attached, GuardGate refuses the runs of agents with guardrails saved.
#include <format>
#include <optional>
#include <vector>

#include "astrala/db/database.hpp"
#include "astrala/feat_studiotest/guardrails.hpp"
#include "pytext.hpp"
#include "service.hpp"

namespace astrala::feat_studiotest {

namespace {

std::string base_of(std::string_view id) {
    return std::string(id.starts_with(kTestPrefix) ? id.substr(kTestPrefix.size()) : id);
}

Json guardrail_event(const Json& e) {
    Json ev = Json::object({{"type", "guardrail"}});
    for (const auto& [k, v] : e.members()) ev.set(k, v);
    return ev;
}

}   // namespace

// The filter of one run. The agent serializes every call (one at a time, under its lock).
class StudioFilter final : public feat_agent::RunFilter {
public:
    StudioFilter(std::shared_ptr<StudioTestService> service, StudioTestService::Info info)
        : svc_(std::move(service)), info_(std::move(info)), check_(!info_.cfg.is_null() && guard::output_active(info_.cfg)) {}

    // guarded_run / _check_request: every user message and the system prompt, before any model sees the request.
    Result<feat_agent::InputVerdict> check_input(const Json& prepared, std::stop_token stop) override {
        feat_agent::InputVerdict v;
        if (info_.cfg.is_null()) return v;
        Json req = prepared;
        std::vector<Json> events;
        const app::EmitFn collect = [&events](app::Event ev) {
            events.push_back(std::move(ev));
            return true;
        };
        auto refusal = svc_->check_request(info_, req, collect, stop);
        v.events = std::move(events);
        if (refusal) {
            v.refusal = std::move(*refusal);
            return v;
        }
        if (!(req["messages"] == prepared["messages"])) v.messages = req["messages"];
        if (req["system_prompt"].is_string() && !(req["system_prompt"] == prepared["system_prompt"])) v.system_prompt = req["system_prompt"].str();
        return v;
    }

    // on_session_start: {{env.NAME}} from the environment this run belongs to (published channels: production).
    Status on_session_start(Json& agent, const app::RunContext& run) override {
        if (!agent.is_object() || !agent["instructions"].is_string() || agent["instructions"].str().find("{{") == std::string::npos) return {};
        if (info_.agent_id.empty() || info_.agent_id == "default") return {};
        const std::string env = run.channel().truthy() ? std::string("production")
                                : !info_.env.empty()   ? info_.env
                                : info_.test           ? std::string("test") : std::string("dev");
        const Json values = svc_->env_values(info_.agent_id, env);
        if (values.size() > 0) agent.set("instructions", substitute_env(agent["instructions"].str(), values));
        return {};
    }

    // The manager.stream wrapper: the exact request of each model call, for a traced run.
    void on_generate(std::string_view model, const Json& messages, const Json& tools, const Json& params) override {
        if (info_.trace.empty()) return;
        svc_->with_trace(info_.trace, [&](Trace& t) { t.on_generate(model, messages, tools, params); });
    }

    // install_search_observer: each knowledge base a traced run searches.
    void on_search(const Json& knowledge, std::string_view query, const Result<Json>& result, double seconds) override {
        if (info_.trace.empty()) return;
        // Python records one item per knowledge base (its agent searches them one by one); the C++ agent searches its
        // list in one call, so the result is split back per base by the base each excerpt names (all of it when the
        // agent has one base).
        std::vector<Json> bases;
        if (knowledge.is_array()) {
            for (const auto& kb : knowledge.items())
                if (kb.is_object()) bases.push_back(kb);
        } else if (knowledge.is_object()) {
            bases.push_back(knowledge);
        }
        if (bases.empty()) bases.push_back(Json::object());
        svc_->with_trace(info_.trace, [&](Trace& t) {
            for (const Json& kb : bases) {
                if (!result) {
                    t.on_search(kb, query, Json(), seconds, std::string(py::prefix(result.error().message, kTraceErrorChars)));
                    continue;
                }
                auto same = [&kb](const Json& x) {
                    return (kb["id"].truthy() && (x["kb_id"] == kb["id"] || x["kb"] == kb["id"])) || (kb["name"].truthy() && x["kb"] == kb["name"]);
                };
                Json part = *result;
                if (bases.size() > 1) {
                    Json rows = Json::array();
                    for (const auto& r : (*result)["results"].items())
                        if (same(r)) rows.push_back(r);
                    part.set("results", std::move(rows));
                }
                // The per-base search report (method, note, error), when the knowledge search gives one ("bases":
                // [{kb_id, kb, method, note, error}]; docs/patches/wp14-tests.patch adds it to feat_knowledge).
                std::optional<std::string> error;
                for (const auto& b : (*result)["bases"].items()) {
                    if (!b.is_object() || !(same(b) || bases.size() == 1)) continue;
                    part.set("method", b["method"]);
                    part.set("note", b["note"]);
                    if (b["error"].is_string()) error = std::string(py::prefix(b["error"].str(), kTraceErrorChars));
                    break;
                }
                t.on_search(kb, query, part, seconds, error);
            }
        });
    }

    // OutputFilter (sources): excerpts that look like prompt injection are wrapped before the model sees them.
    Result<Json> rewrite_sources(const Json& excerpts) override {
        if (info_.cfg.is_null() || !info_.cfg["injection"]["enabled"].truthy() || !excerpts.is_array()) return excerpts;
        Json out = Json::array();
        for (const auto& s0 : excerpts.items()) {
            Json s = s0;
            if (s.is_object() && s["text"].is_string() && py::prefix(s["text"].str(), kUntrustedPeek).find("<untrusted_content") == std::string_view::npos) {
                const auto sig = guard::injection_signals(s["text"].str());
                if (!sig.empty()) {
                    const std::string title = s["title"].truthy() ? py::to_str(s["title"]) : std::string("excerpt");
                    s.set("text", guard::wrap_untrusted(s["text"].str(), "knowledge: " + title, sig));
                    std::string joined;
                    for (const auto& x : sig) joined += (joined.empty() ? "" : ", ") + x;
                    guard_event(Json::object({{"kind", "injection"}, {"rule", "retrieved_content"}, {"action", "wrap"}, {"stage", "retrieval"},
                                              {"detail", title + ": " + joined}}),
                                pending_);
                }
            }
            out.push_back(std::move(s));
        }
        return out;
    }

    // OutputFilter.__call__: the reply text, and every other shown model text (reasoning, what a subagent says and
    // thinks, a flow variable), is held until its stream ends, checked whole, then released. A phrase split across
    // chunks is therefore never partly released.
    Result<std::vector<Json>> filter(Json ev) override {
        std::vector<Json> out = std::move(pending_);
        pending_.clear();
        const std::string_view t = ev["type"].string_or("");
        if (t == "sources" && !ev["parent"].truthy() && ev["sources"].size() > 0) used_knowledge_ = true;
        if (!check_) {
            out.push_back(std::move(ev));
            return out;
        }
        const Json parent = ev["parent"].truthy() ? ev["parent"] : Json();
        if (t == "text" || t == "thinking") {
            if (parent.is_null() && t == "text") {
                if (reply_.text.empty() && reply_.shape.is_null()) {
                    reply_.shape = ev;
                    reply_.shape.erase("text");
                }
                reply_.text += ev["text"].string_or("");
            } else {
                side(parent, t) += ev["text"].string_or("");
            }
            return out;
        }
        if (t == "flow" && ev["event"] == Json("var") && ev["value"].is_string()) {   // the trace's flow variable
            ev.set("value", screened(ev["value"].str(), out));
            out.push_back(std::move(ev));
            return out;
        }
        // Events inside a generation (progress, context, ...) pass while the text stays held: releasing there would
        // let a phrase split around them out in two checked halves. Only the end of a generation releases.
        if (!ends_generation(t)) {
            out.push_back(std::move(ev));
            return out;
        }
        if (!parent.is_null()) {
            flush_side(&parent, std::nullopt, out);   // a nested stream ends with its parent's next non-text event
        } else {
            flush(out);
            if (t == "error" || t == "done") flush_side(nullptr, std::nullopt, out, true);   // nothing held may outlive the run
        }
        out.push_back(std::move(ev));
        return out;
    }

    // End of the run ("done"): everything still held is checked and released.
    Result<std::vector<Json>> finish() override {
        std::vector<Json> out = std::move(pending_);
        pending_.clear();
        flush(out);
        flush_side(nullptr, std::nullopt, out, true);
        ++svc_->guard_finishes;
        return out;
    }

private:
    // Events after which a stream's text so far is complete (Python flushes on every non-text event; the C++ loop also
    // sends progress events mid-generation, which must not cut the text).
    static bool ends_generation(std::string_view t) {
        for (std::string_view e : kGenerationEnds)
            if (t == e) return true;
        return false;
    }
    static constexpr std::string_view kGenerationEnds[] = {"assistant_start", "tool_call", "stats",       "error",       "permission",
                                                           "tool_result",     "sources",   "subagent_start", "subagent_end", "topic", "done"};

    struct Held {
        Json shape;         // the first reply text event without its text
        std::string text;
    };
    struct Side {           // OutputFilter.side: (parent, type) -> held text, in arrival order
        Json parent;
        std::string type;
        std::string text;
    };

    std::string& side(const Json& parent, std::string_view type) {
        for (auto& s : side_)
            if (s.parent == parent && s.type == type) return s.text;
        side_.push_back(Side{parent, std::string(type), {}});
        return side_.back().text;
    }

    void guard_event(Json e, std::vector<Json>& out) {
        if (!e["stage"].truthy()) e.set("stage", "output");
        svc_->record_event(info_, e, std::nullopt);
        out.push_back(guardrail_event(e));
    }

    std::string screened(const std::string& text, std::vector<Json>& out) {
        const Json res = guard::screen_side_text(info_.cfg, text);
        for (const auto& e : res["events"].items()) guard_event(e, out);
        return std::string(res["text"].string_or(""));
    }

    // flush_side: release the held side text of one stream (`parent`; nullptr = top level unless `all`), optionally
    // of one type only.
    void flush_side(const Json* parent, std::optional<std::string_view> only, std::vector<Json>& out, bool all = false) {
        std::vector<Side> keep;
        std::vector<Side> take;
        for (auto& s : side_) {
            const bool match = (all || (parent ? s.parent == *parent : s.parent.is_null())) && (!only || s.type == *only);
            (match ? take : keep).push_back(std::move(s));
        }
        side_ = std::move(keep);
        for (auto& s : take) {
            const std::string text = screened(s.text, out);
            if (text.empty()) continue;
            Json ev = Json::object({{"type", s.type}, {"text", text}});
            if (!s.parent.is_null()) ev.set("parent", s.parent);
            out.push_back(std::move(ev));
        }
    }

    // OutputFilter.flush: top-level reasoning first (it led to the reply), then the reply, then any other top-level
    // side text.
    void flush(std::vector<Json>& out) {
        flush_side(nullptr, "thinking", out);
        if (!reply_.text.empty()) {
            Held h = std::move(reply_);
            reply_ = Held{};
            const Json res = guard::check_output(info_.cfg, h.text, used_knowledge_);
            for (const auto& e : res["events"].items()) guard_event(e, out);
            if (res["text"].truthy()) {
                Json ev = h.shape.is_object() ? h.shape : Json::object({{"type", "text"}});
                ev.set("type", "text");
                ev.set("text", res["text"]);
                out.push_back(std::move(ev));
            }
        } else {
            reply_ = Held{};
        }
        flush_side(nullptr, std::nullopt, out);
    }

    std::shared_ptr<StudioTestService> svc_;
    StudioTestService::Info info_;
    const bool check_;
    bool used_knowledge_ = false;
    Held reply_;
    std::vector<Side> side_;
    std::vector<Json> pending_;
};

// ---------------------------------------------------------------- service side

Result<std::optional<Json>> StudioTestService::load_config(std::string_view agent_id) {
    auto row = svc_->db().one("SELECT config FROM st_guardrails WHERE agent_id=?", {base_of(agent_id)});
    if (!row) return std::unexpected(row.error());
    if (!*row) return std::optional<Json>();
    auto parsed = Json::parse((**row).text_or("config", ""));
    if (!parsed) return fail("guard", std::string(kUnreadableGuardrails));
    auto cfg = guard::normalize(*parsed);
    if (!cfg) return fail("guard", std::string(kUnreadableGuardrails));
    return std::optional<Json>(std::move(*cfg));
}

Json StudioTestService::env_values(std::string_view agent_id, std::string_view env) {
    auto r = svc_->db().one("SELECT data FROM st_env_vars WHERE agent_id=? AND env=?", {base_of(agent_id), std::string(env)});
    if (!r || !*r) return Json::object();
    auto j = Json::parse((**r).text_or("data", "{}"));
    return (j && j->is_object()) ? std::move(*j) : Json::object();
}

std::string StudioTestService::register_trace(Trace* trace, std::mutex* mu) {
    std::string token = new_id();
    std::scoped_lock l(trace_mu_);
    traces_[token] = {trace, mu};
    return token;
}

void StudioTestService::unregister_trace(const std::string& token) {
    std::scoped_lock l(trace_mu_);
    traces_.erase(token);
}

void StudioTestService::with_trace(const std::string& token, const std::function<void(Trace&)>& fn) {
    std::scoped_lock l(trace_mu_);   // held while observing: unregister waits for a running observer
    auto it = traces_.find(token);
    if (it == traces_.end()) return;
    std::scoped_lock tl(*it->second.second);
    fn(*it->second.first);
}

Result<std::unique_ptr<feat_agent::RunFilter>> StudioTestService::begin_guard(const Json& prepared) {
    Info info = info_of(prepared);
    const bool real_agent = !info.agent_id.empty() && info.agent_id != "default";
    if (real_agent) {
        auto cfg = load_config(info.agent_id);
        if (!cfg) return std::unexpected(cfg.error());   // fails closed: never run unguarded on a read error
        if (*cfg && (**cfg)["enabled"].truthy()) info.cfg = std::move(**cfg);
    }
    bool env = false;
    if (real_agent && info.cfg.is_null() && info.trace.empty()) {
        auto r = svc_->db().one("SELECT 1 x FROM st_env_vars WHERE agent_id=? LIMIT 1", {info.agent_id});
        env = r && *r;
    }
    if (info.cfg.is_null() && info.trace.empty() && !env) return std::unique_ptr<feat_agent::RunFilter>();
    ++guard_begins;
    return std::unique_ptr<feat_agent::RunFilter>(std::make_unique<StudioFilter>(shared_from_this(), std::move(info)));
}

// ---------------------------------------------------------------- GuardGate

void GuardGate::attach(const std::shared_ptr<StudioTestService>& service) {
    std::scoped_lock l(mu_);
    service_ = service;
}

Result<std::unique_ptr<feat_agent::RunFilter>> GuardGate::begin(const Json& prepared) {
    std::shared_ptr<StudioTestService> service;
    {
        std::scoped_lock l(mu_);
        service = service_.lock();
    }
    if (service) return service->begin_guard(prepared);
    // Not ready (the studiotest feature did not install, or is shutting down): an agent with guardrails saved is
    // refused; an agent without them runs as it would without this package.
    const Json& id = prepared["_agent"]["id"].is_string() ? prepared["_agent"]["id"] : prepared["agent_id"];
    const std::string base = base_of(id.string_or(""));
    if (base.empty() || base == "default") return std::unique_ptr<feat_agent::RunFilter>();
    auto has = svc_->db().table_exists("st_guardrails");
    if (!has) return std::unexpected(has.error());
    if (!*has) return std::unique_ptr<feat_agent::RunFilter>();   // nothing can be saved without the table
    auto row = svc_->db().one("SELECT config FROM st_guardrails WHERE agent_id=?", {base});
    if (!row) return std::unexpected(row.error());
    if (!*row) return std::unique_ptr<feat_agent::RunFilter>();
    if (auto parsed = Json::parse((**row).text_or("config", "")); parsed)
        if (auto cfg = guard::normalize(*parsed); cfg && !(*cfg)["enabled"].truthy()) return std::unique_ptr<feat_agent::RunFilter>();
    return fail("guard", std::string(kGuardNotReady));
}

}   // namespace astrala::feat_studiotest
