// The agent loop. Matches astrala/agent.py as it stands after security round 6: Agent.build_tools, available_tools,
// offline, system_prompt, build_messages (@mentions, attached files, images), _context (working folder rules AG-6,
// Auto only where the policy allows it, options, prefill/continue), run, _run (turn handlers, topics, knowledge),
// _apply_options, _ensure_model, _generate (stop strings, stats), _loop (step limit, repeat guard), _approve,
// _audit, _run_call, _todo, _knowledge_tool, _delegate, _run_script, compact, _save_session; and server.py
// _prepare_run.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <thread>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>

#include "astrala/app/context.hpp"
#include "astrala/app/provider.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
// The audio-input interface (header only; its implementation is found through Services at request time).
#include "astrala/feat_audio3d/audio3d.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "astrala/feat_flows/bridge.hpp"
#include "astrala/textlib/regex.hpp"
#include "internal.hpp"
#include "service.hpp"

namespace astrala::feat_agent {
namespace fs = std::filesystem;
using detail::cp_head;
using detail::py_str;
using detail::py_strip;

namespace {

constexpr std::string_view kRulesFiles[] = {"AGENTS.md", "CLAUDE.md"};
constexpr std::string_view kSampling[] = {"temperature", "top_p", "top_k", "max_tokens", "reasoning", "min_p",
                                          "repeat_penalty", "presence_penalty", "frequency_penalty", "seed"};
constexpr std::string_view kOptionParams[] = {"stop", "response_format", "grammar", "continue_final"};
constexpr std::string_view kRequestSettings[] = {"reasoning", "permission_mode", "tools_enabled", "temperature", "top_p",
                                                 "top_k", "max_tokens", "max_steps"};
constexpr std::string_view kOfflineTools[] = {"web_search", "web_fetch"};
constexpr std::string_view kPlanNotice =
    "\n\n# Plan mode\nYou are in Plan mode. Only read-only tools are available: you cannot write files, run commands "
    "or change anything. Investigate as needed, then present a clear, numbered plan of what you would do. "
    "The user will switch modes to let you carry it out.";
constexpr std::string_view kCompactPrompt =
    "Summarize the conversation so far so that work can continue from the summary alone. Keep: the user's goals and "
    "constraints, decisions made, facts and file paths discovered, what was done and what remains. Be specific and "
    "compact. Write the summary only, no preamble.";
constexpr std::size_t kMaxImageBytes = 20u * 1024 * 1024;
// A reply cut off by the output limit (finish_reason "length") with no tool call is continued at most this many times
// a turn; these are the words the model is given to continue with.
constexpr int kMaxLengthContinues = 3;
constexpr std::string_view kReportNow =
    "Your context is almost full. Do not use any more tools. Write your final report now: what you found or did, and what is left.";
constexpr std::string_view kContinueAfterText =
    "Your reply was cut off by the output length limit. Continue exactly where it stopped, without repeating anything.";
constexpr std::string_view kContinueAfterThinking =
    "Your reply was cut off by the output length limit while you were still thinking, before you wrote any answer. "
    "Think briefly this time, then write your answer (or make the next tool call).";

// llama.cpp: "the request exceeds the available context size"; OpenAI-style servers: "maximum context length",
// "context_length_exceeded"; others: "prompt is too long", "context window".
bool looks_like_context_overflow(std::string_view message) {
    std::string m(message);
    for (char& c : m) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const std::string_view k : {"context size", "context length", "context_length", "context window", "prompt is too long",
                                     "too many tokens", "exceeds the available context"})
        if (m.find(k) != std::string::npos) return true;
    return false;
}

std::string feature_label(std::string_view w) {
    if (w == "seed") return "a fixed seed";
    if (w == "json") return "JSON output";
    if (w == "json_schema") return "JSON-schema output";
    if (w == "grammar") return "a GBNF grammar";
    return "stop strings";
}

// name.split("__", 2)[-1] and name.split("__")[1] of an MCP tool name ("mcp__<server>__<tool>").
std::string mcp_label(std::string_view n) {
    const auto a = n.find("__");
    if (a == std::string_view::npos) return std::string(n);
    const auto b = n.find("__", a + 2);
    return std::string(b == std::string_view::npos ? n.substr(a + 2) : n.substr(b + 2));
}
std::string mcp_source(std::string_view n) {
    const auto a = n.find("__");
    if (a == std::string_view::npos) return {};
    const auto b = n.find("__", a + 2);
    return std::string(n.substr(a + 2, b == std::string_view::npos ? std::string_view::npos : b - a - 2));
}

// rules.redact / rules.summarize_args: secret-looking keys redacted, JSON text cut at 2000 characters.
Json redact(const Json& v, int depth = 0) {
    if (depth > 6) return Json("\u2026");
    static const auto secret = textlib::Regex::compile("key|token|secret|password|passwd|authorization", {textlib::kIgnoreCase});
    if (v.is_object()) {
        Json o = Json::object();
        for (const auto& [k, x] : v.members()) {
            const bool hit = secret && secret->search(k).value_or(std::nullopt).has_value();
            o.set(k, hit ? Json("[redacted]") : redact(x, depth + 1));
        }
        return o;
    }
    if (v.is_array()) {
        Json a = Json::array();
        for (const auto& x : v.items()) a.push_back(redact(x, depth + 1));
        return a;
    }
    return v;
}
std::string summarize_args(const Json& args) {
    const std::string t = python_json_dumps(redact(args), {.ensure_ascii = false});
    return detail::cp_len(t) <= 2000 ? t : std::string(cp_head(t, 1999)) + "\u2026";
}

double round_to(double v, int digits) {
    const double f = std::pow(10.0, digits);
    return std::round(v * f) / f;
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

std::string today_iso() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
#if ASTRALA_WINDOWS
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return std::format("{:04}-{:02}-{:02}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

bool valid_call_id(std::string_view id) {
    if (id.empty() || id.size() > kMaxCallIdBytes) return false;
    return std::ranges::all_of(id, [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-' || c == '.' || c == ':';
    });
}

// parser.StopCutter: cuts streamed text at the first stop string.
class StopCutter {
public:
    explicit StopCutter(std::vector<std::string> stops) : stops_(std::move(stops)) {}
    std::string feed(std::string_view text) {
        if (hit_) return {};
        buf_ += text;
        std::size_t first = std::string::npos;
        for (const auto& s : stops_) first = std::min(first, s.empty() ? std::string::npos : buf_.find(s));
        if (first != std::string::npos) {
            std::string out = buf_.substr(0, first);
            buf_.clear();
            hit_ = true;
            return out;
        }
        std::size_t keep = 0;
        for (const auto& s : stops_) {
            for (std::size_t k = std::min(s.size() - 1, buf_.size()); k > keep; --k) {
                if (std::string_view(buf_).ends_with(std::string_view(s).substr(0, k))) {
                    keep = k;
                    break;
                }
            }
        }
        std::string out = buf_.substr(0, buf_.size() - keep);
        buf_.erase(0, buf_.size() - keep);
        return out;
    }
    std::string flush() {
        std::string out = hit_ ? std::string() : buf_;
        buf_.clear();
        return out;
    }
    [[nodiscard]] bool hit() const noexcept { return hit_; }

private:
    std::vector<std::string> stops_;
    std::string buf_;
    bool hit_ = false;
};

// store.save_data_url: a data: image URL written to the uploads folder (sniffed type, size capped).
std::optional<std::string> save_data_url(const std::string& url, const std::string& uploads) {
    static const auto rx = textlib::Regex::compile(R"(^data:image/(png|jpeg|jpg|webp|gif);base64,(.+)$)", {textlib::kDotAll});
    if (!rx || uploads.empty()) return std::nullopt;
    auto m = rx->search(url);
    if (!m || !m->has_value()) return std::nullopt;
    const std::string_view b64 = (*m)->group(2).value_or("");
    if (b64.size() > kMaxImageBytes * 4 / 3 + 16) return std::nullopt;
    std::string cleaned;
    for (char c : b64) {
        if (!text::is_ascii_space(c)) cleaned.push_back(c);
    }
    while (cleaned.size() % 4 != 0) cleaned.push_back('=');
    auto raw = encoding::base64_decode(cleaned);
    if (!raw || raw->size() > kMaxImageBytes) return std::nullopt;
    const std::string_view r = *raw;
    std::string ext;
    if (r.starts_with("\x89PNG\r\n\x1a\n")) ext = "png";
    else if (r.starts_with("\xff\xd8\xff")) ext = "jpg";
    else if (r.starts_with("GIF87a") || r.starts_with("GIF89a")) ext = "gif";
    else if (r.size() > 12 && r.starts_with("RIFF") && r.substr(8, 4) == "WEBP") ext = "webp";
    else return std::nullopt;
    const fs::path path = fs::path(uploads) / (detail::sha1_hex(r) + "." + ext);
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        fs::create_directories(uploads, ec);
        std::ofstream out(path, std::ios::binary);
        out.write(r.data(), static_cast<std::streamsize>(r.size()));
        if (!out) return std::nullopt;
    }
    return path.string();
}

std::string format_context(const Json& results) {
    std::string out;
    std::size_t n = 0;
    for (const auto& r : results.items()) {
        if (!out.empty()) out += "\n\n";
        std::string where = r["title"].truthy() ? py_str(r["title"]) : std::string("source");
        if (r["locator"].truthy()) where += " - " + py_str(r["locator"]);
        out += std::format("[{}] {}\n{}", ++n, where, py_strip(r["text"].string_or("")));
    }
    return out;
}

Json public_sources(const Json& results) {
    Json out = Json::array();
    std::int64_t n = 0;
    for (const auto& r : results.items()) {
        const Json& match = r.contains("match") ? r["match"] : r["text"];
        out.push_back(Json::object({{"n", ++n}, {"title", r["title"]}, {"locator", r["locator"]}, {"ref", r["ref"]},
                                    {"kind", r["kind"]}, {"score", r["score"]},
                                    {"snippet", std::string(cp_head(match.string_or(""), 500))},
                                    {"chunk_id", r["chunk_id"]}, {"source_id", r["source_id"]}, {"doc", r["doc"]},
                                    {"url", r["url"]}, {"page", r["page"]}, {"start", r["start"]}, {"end", r["end"]}}));
    }
    return out;
}

}   // namespace

namespace detail {

Json principal_json(const app::Principal& p) {
    return Json::object({{"id", p.id}, {"email", p.email}, {"name", p.name}, {"role", std::string(app::role_name(p.role))},
                         {"via", static_cast<std::int64_t>(p.via)}});
}

std::optional<app::Principal> principal_from(const Json& j) {
    if (!j.is_object() || !j["id"].is_string()) return std::nullopt;
    app::Principal p;
    p.id = j["id"].str();
    p.email = std::string(j["email"].string_or(""));
    p.name = std::string(j["name"].string_or(""));
    p.role = app::parse_role(j["role"].string_or("user")).value_or(app::Role::user);
    if (p.role == app::Role::public_) p.role = app::Role::user;
    p.via = via_from(j["via"]);
    return p;
}

app::Via via_from(const Json& v) noexcept {
    // Every kind the core defines (local .. run) round-trips. Anything else (missing, not an integer, out of range,
    // a bool) is a run principal: the least privileged kind that still names the account (no CSRF token, no
    // session-only action). Never session, and never "no principal" (a null principal is a system run).
    if (!v.is_int() || v.is_bool()) return app::Via::run;
    const std::int64_t n = v.int_or(-1);
    if (n < 0 || n > static_cast<std::int64_t>(app::Via::run)) return app::Via::run;
    return static_cast<app::Via>(n);
}

}   // namespace detail

// ------------------------------------------------------------------------------------------------- Spec, RunCtx

struct Spec {
    Json schema;
    std::string source;
    bool needs_approval = false;
    bool read_only = true;
    std::string kind;      // builtin | internal | extra | mcp | custom
    std::string label;
    Json custom;           // custom tool definition
    std::shared_ptr<const app::ToolDef> extra;
};

// The RunGuard filter of one run (run_seams.hpp), shared by the run, its subagents and nested runs. Invariant: every
// call into `filter` happens with `mu` held, so the guard sees one call at a time and events leave in filter order.
struct GuardState {
    std::unique_ptr<RunFilter> filter;
    std::mutex mu;
    bool failed = false;   // a filter call failed: nothing more leaves the run
    // While set: the top-level reply text the filter let out (a flow's generate step keeps what the user saw, not
    // what the model wrote, so the value it stores and shows again has passed the filter).
    std::optional<std::string> capture;
};

class RunCtx final : public app::RunContext {
public:
    std::function<bool(app::Event)> emit_raw;   // (guard filter,) records and forwards; false = stop
    std::shared_ptr<GuardState> guard;          // null = not guarded
    std::string current_call;                   // id of the tool call whose handler runs now ("" otherwise)
    bool in_package_call = false;               // that handler is a package (extra) tool
    const Specs* tools_now = nullptr;           // the tools of the loop that runs the current call
    std::vector<std::string> chain;             // agent ids of in-loop nested runs, top-level agent first
    // After a flow hand-off (FlowAgentBridge::switch_agent): the tools the run had before it (tool_key), so the next
    // agent never gains one. Unset = no ceiling.
    std::shared_ptr<const std::set<std::string>> tool_ceiling;
    bool topic_state_forgotten = false;         // a flow cleared req["topic_state"] for the rest of this run
    std::string session_id_, agent_id_ = "default", agent_name = "Astrala";
    Json agent_, settings_;
    std::string mode_ = "ask";
    std::shared_ptr<std::set<std::string>> auto_allow = std::make_shared<std::set<std::string>>();
    std::string cwd_, model_id_;
    Json params = Json::object();
    std::int64_t max_steps = kDefaultMaxSteps;
    // Why the turn stopped before the model finished ("" when it finished): "steps" (the step limit), "length" (the
    // reply kept reaching the output limit), "context" (the conversation no longer fits the context window). Sent
    // in the "done" event, so that the chat page can pick the task up again after compacting.
    std::string unfinished;
    std::shared_ptr<Json> todos = std::make_shared<Json>(Json::array());
    std::unique_ptr<ModelHold> hold_;   // manager.Hold of this run (null without a scheduler)
    Json sources_ = Json::array();
    mutable std::mutex sources_mu_;
    int depth_ = 0;
    std::string parent_, subagent;
    std::string user_ = "owner";
    std::optional<std::int64_t> context;
    std::optional<app::Principal> principal_;
    Json channel_, policy_json;
    app::ToolPolicy policy_;
    std::vector<std::string> stops, wanted;
    std::optional<std::string> prefix;
    std::string prefix_mode;
    bool temporary_ = false;
    std::string cwd_set, start_error;
    std::uint64_t run_token = ApprovalBroker::new_run_token();
    std::shared_ptr<std::stop_source> stop_src;
    std::shared_ptr<std::set<std::string>> seen_ids = std::make_shared<std::set<std::string>>();
    // Guards what a run shares with subagents that work at the same time: *auto_allow, *todos and *seen_ids.
    std::shared_ptr<std::mutex> shared_mu = std::make_shared<std::mutex>();
    std::int64_t used_tokens = 0;       // context the last model call used (prompt and reply); 0 = not reported
    std::int64_t token_limit = 0;       // a parallel subagent's part of the context pool; 0 = the whole context
    bool shared_context = false;        // that part is reserved (StreamOptions::shared_context)
    AgentService* owner_svc = nullptr;

    const std::string& session_id() const noexcept override { return session_id_; }
    const std::string& agent_id() const noexcept override { return agent_id_; }
    const Json& agent() const noexcept override { return agent_; }
    const Json& settings() const noexcept override { return settings_; }
    std::string_view mode() const noexcept override { return mode_; }
    const std::string& cwd() const noexcept override { return cwd_; }
    const std::string& model_id() const noexcept override { return model_id_; }
    const std::string& user() const noexcept override { return user_; }
    Json sources() const override {
        std::scoped_lock l(sources_mu_);
        return sources_;
    }
    std::size_t add_sources(const Json& items) override {
        std::scoped_lock l(sources_mu_);
        const std::size_t before = sources_.size();
        for (const auto& r : items.items()) sources_.push_back(r);
        return before;
    }
    const app::Principal* principal() const noexcept override { return principal_ ? &*principal_ : nullptr; }
    const app::ToolPolicy* policy() const noexcept override { return policy_json.is_null() ? nullptr : &policy_; }
    const Json& channel() const noexcept override { return channel_; }
    int depth() const noexcept override { return depth_; }
    const std::string& parent() const noexcept override { return parent_; }
    bool temporary() const noexcept override { return temporary_; }
    bool host_ok(std::string_view tool) const noexcept override {
        return policy_json.is_null() || policy_.all || policy_.names.contains(std::string(tool));
    }
    bool send(app::Event ev) override {
        if (!parent_.empty()) {
            ev.set("parent", parent_);
        } else if (in_package_call && !current_call.empty() && !ev.contains("parent") &&
                   (ev["type"] == Json("subagent_start") || ev["type"] == Json("subagent_end"))) {
            // A package tool that starts a nested run of its own (ask_agent hand-offs): its start / end events belong
            // to the running call's card, as Python's sub.send(parent=call_id).
            ev.set("parent", current_call);
        }
        return emit_plain(std::move(ev));
    }
    bool emit_plain(app::Event ev) {
        if (stop_src->stop_requested()) return false;
        if (!emit_raw(std::move(ev))) {
            stop_src->request_stop();
            return false;
        }
        return true;
    }
    Result<std::string> ask_permission(const Json& call, const Json& suggestions) override {
        // Inside a tool handler the card is always the running call's own (Python: the pre_tool hook's call id).
        if (current_call.empty()) return owner_svc->ask(*this, call, suggestions);
        Json bound = call.is_object() ? call : Json::object();
        bound.set("id", current_call);
        return owner_svc->ask(*this, bound, suggestions);
    }
    std::stop_token stop_token() const noexcept override { return stop_src->get_token(); }
    Json owner_columns() const override {
        return Json::object({{"user_id", user_.empty() ? std::string("owner") : user_},
                             {"channel", channel_["key_id"]}, {"end_user", channel_["end_user"]}});
    }
    [[nodiscard]] bool stopped() const { return stop_src->stop_requested(); }
    [[nodiscard]] std::string pid() const { return detail::provider_of(model_id_); }
};

namespace {
db::NamedParams owner_params(const RunCtx& ctx) {
    const Json& ch = ctx.channel_;
    return {{"user_id", ctx.user_.empty() ? std::string("owner") : ctx.user_},
            {"channel", ch["key_id"].is_string() ? db::Value(ch["key_id"].str()) : db::Value()},
            {"end_user", ch["end_user"].is_string() ? db::Value(ch["end_user"].str()) : db::Value()}};
}
db::Value opt_text(const std::string& s) { return s.empty() ? db::Value() : db::Value(s); }
db::Value json_num(const Json& v) {
    if (v.is_int()) return db::Value(static_cast<long long>(v.int_or(0)));
    if (v.is_number()) return db::Value(v.double_or(0));
    return db::Value();
}
}   // namespace

// ------------------------------------------------------------------------------------------------- registry

}   // namespace astrala::feat_agent

// app::ToolDef::name (tool.hpp; WP-06 implements the tool part of the contract).
std::string_view astrala::app::ToolDef::name() const noexcept {
    const Json& n = schema["function"]["name"];
    return n.is_string() ? std::string_view(n.str()) : std::string_view();
}

namespace astrala::feat_agent {

Status ToolRegistryImpl::add(app::ToolDef tool) {
    const std::string name(tool.name());
    if (name.empty()) return fail("invalid", "A tool needs schema.function.name.");
    std::scoped_lock lock(mu_);
    auto def = std::make_shared<const app::ToolDef>(std::move(tool));
    for (auto& t : tools_) {
        if (t->name() == name) {
            t = def;
            return {};
        }
    }
    tools_.push_back(std::move(def));
    return {};
}

const app::ToolDef* ToolRegistryImpl::find(std::string_view name) const noexcept {
    std::scoped_lock lock(mu_);
    for (const auto& t : tools_) {
        if (t->name() == name) return t.get();
    }
    return nullptr;
}

std::vector<std::shared_ptr<const app::ToolDef>> ToolRegistryImpl::all() const {
    std::scoped_lock lock(mu_);
    return tools_;
}

Json ToolRegistryImpl::describe(const Json& disabled_tools) const {
    std::set<std::string> disabled;
    for (const auto& d : disabled_tools.items()) disabled.insert(py_str(d));
    Json out = Json::array();
    auto enabled = [&](const std::string& n) { return !disabled.contains(n); };
    for (const auto& [name, t] : builtin_tools()) {
        out.push_back(Json::object({{"name", name}, {"label", t.label}, {"source", "built-in"}, {"needs_approval", t.needs_approval},
                                    {"read_only", t.read_only}, {"enabled", enabled(name)},
                                    {"description", t.schema["function"]["description"]}}));
    }
    out.push_back(Json::object({{"name", "todo_write"}, {"label", "Todo list"}, {"source", "built-in"}, {"needs_approval", false},
                                {"read_only", true}, {"enabled", enabled("todo_write")},
                                {"description", todo_schema()["function"]["description"]}}));
    out.push_back(Json::object({{"name", "delegate"}, {"label", "Delegate to subagent"}, {"source", "built-in"},
                                {"needs_approval", false}, {"read_only", true}, {"enabled", enabled("delegate")},
                                {"description", "Hand a task to one of the enabled subagents and get its report back."}}));
    for (const auto& t : all()) {
        const std::string n(t->name());
        out.push_back(Json::object({{"name", n}, {"label", t->label.empty() ? n : t->label}, {"source", "built-in"},
                                    {"needs_approval", t->needs_approval}, {"read_only", t->read_only}, {"enabled", enabled(n)},
                                    {"host", t->host}, {"description", t->schema["function"]["description"]}}));
    }
    for (const auto& s : svc_->mcp().tool_schemas().items()) {
        const std::string n(s["function"]["name"].string_or(""));
        out.push_back(Json::object({{"name", n}, {"label", mcp_label(n)},
                                    {"source", mcp_source(n)}, {"needs_approval", true},
                                    {"read_only", false}, {"enabled", enabled(n)}, {"description", s["function"]["description"]}}));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------- service

AgentService::AgentService(app::Services& svc, std::shared_ptr<ToolRegistryImpl> tools, std::shared_ptr<StudioStore> studio)
    : svc_(&svc), tools_(std::move(tools)), studio_(std::move(studio)) {}
AgentService::~AgentService() = default;

AgentService::Hooks AgentService::hooks() const {
    std::scoped_lock lock(mu_);
    return hooks_;
}
void AgentService::add_prompt_part(app::PromptPart part) { std::scoped_lock l(mu_); hooks_.prompt_parts.push_back(std::move(part)); }
void AgentService::add_pre_tool_hook(app::PreToolHook hook) { std::scoped_lock l(mu_); hooks_.pre_tool.push_back(std::move(hook)); }
void AgentService::add_post_tool_hook(app::PostToolHook hook) { std::scoped_lock l(mu_); hooks_.post_tool.push_back(std::move(hook)); }
void AgentService::add_session_start_hook(app::SessionHook hook) { std::scoped_lock l(mu_); hooks_.session_start.push_back(std::move(hook)); }
void AgentService::add_session_stop_hook(app::SessionHook hook) { std::scoped_lock l(mu_); hooks_.session_stop.push_back(std::move(hook)); }
void AgentService::add_turn_handler(app::TurnHandler handler) { std::scoped_lock l(mu_); hooks_.turn_handlers.push_back(Hooks::TurnBox{std::move(handler)}); }
void AgentService::add_before_run(std::function<Status(const Json&)> check) { std::scoped_lock l(mu_); hooks_.before_run.push_back(std::move(check)); }

SessionSink* AgentService::sessions() const {
    if (auto s = svc_->find<SessionSink>()) return s.get();
    std::scoped_lock lock(mu_);
    if (!default_sessions_) default_sessions_ = chat_store_sink(*svc_);
    return default_sessions_.get();
}
PermissionRules* AgentService::rules() const { return svc_->find<PermissionRules>().get(); }

std::shared_ptr<ModelPresets> AgentService::model_presets() const {
    if (auto p = svc_->find<ModelPresets>()) return p;
    std::scoped_lock lock(mu_);
    if (!default_presets_) default_presets_ = default_presets(*svc_);
    return default_presets_;
}

bool AgentService::offline() const { return svc_->settings().settings()["offline"].truthy(); }

bool AgentService::offline_blocked(std::string_view name, const Spec* spec) const {
    if (std::ranges::find(kOfflineTools, name) != std::end(kOfflineTools)) return true;
    // MCP: the server list (to recognise loopback servers) is not part of the McpClients contract, so every MCP
    // tool counts as remote (fails closed).
    return (spec != nullptr && spec->kind == "mcp") || name.starts_with("mcp__");
}

Json AgentService::available_tools() const { return tools_->describe(svc_->settings().settings()["disabled_tools"]); }

Json AgentService::subagents_for(const RunCtx& ctx) const {
    Json out = Json::array();
    if (ctx.depth_ > 0 || !(ctx.settings_.contains("subagents_enabled") ? ctx.settings_["subagents_enabled"].truthy() : true)) return out;
    const Json& allowed = ctx.agent_["subagents"];
    Json subs = svc_->settings().config()["subagents"];
    for (const auto& s : subs.items()) {
        if (!s["enabled"].truthy()) continue;
        if (allowed.is_array()) {
            bool in = false;
            for (const auto& a : allowed.items()) in = in || a == s["id"];
            if (!in) continue;
        }
        out.push_back(s);
    }
    return out;
}

namespace {
// What makes two tools the same tool for the hand-off ceiling: name, kind and, for an agent's own code tool, the code.
// A custom tool of the next agent that borrows a built-in's name is a different tool.
std::string tool_key(const std::string& name, const Spec& s) {
    std::string k = name + '\x1f' + s.kind;
    if (s.kind == "custom") k += '\x1f' + s.custom.dump();
    return k;
}
}   // namespace

Specs AgentService::build_tools(const RunCtx& ctx, const Json* only) const {
    Specs specs;
    if (!(ctx.settings_.contains("tools_enabled") ? ctx.settings_["tools_enabled"].truthy() : true)) return specs;
    std::set<std::string> disabled;
    for (const auto& d : svc_->settings().settings()["disabled_tools"].items()) disabled.insert(py_str(d));
    const Json& agent_allow = ctx.agent_["tools"];
    auto permitted = [&](const std::string& name) {
        if (disabled.contains(name)) return false;
        if (!agent_allow.is_array()) return true;
        for (const auto& a : agent_allow.items()) {
            if (a.is_string() && a.str() == name) return true;
        }
        return false;
    };
    auto put = [&](const std::string& name, Spec s) {
        for (auto& [n, v] : specs) {
            if (n == name) {
                v = std::move(s);
                return;
            }
        }
        specs.emplace_back(name, std::move(s));
    };
    for (const auto& [name, t] : builtin_tools()) {
        if (permitted(name)) put(name, Spec{t.schema, "built-in", t.needs_approval, t.read_only, "builtin", t.label, {}, nullptr});
    }
    if (permitted("todo_write")) put("todo_write", Spec{todo_schema(), "astrala", false, true, "internal", "Todo list", {}, nullptr});
    for (const auto& t : tools_->all()) {
        const std::string name(t->name());
        if (!permitted(name) || (t->available && !t->available(ctx))) continue;
        const bool needs = t->needs_approval_fn ? t->needs_approval_fn(ctx) : t->needs_approval;
        put(name, Spec{t->schema, "astrala", needs, t->read_only, "extra", t->label.empty() ? name : t->label, {}, t});
    }
    for (const auto& s : svc_->mcp().tool_schemas().items()) {
        const std::string name(s["function"]["name"].string_or(""));
        if (name.empty() || !permitted(name)) continue;
        put(name, Spec{s, mcp_source(name), true, false, "mcp", mcp_label(name), {}, nullptr});
    }
    if (ctx.agent_.is_object() && ctx.depth_ == 0) {
        for (const auto& t : ctx.agent_["custom_tools"].items()) {
            const bool enabled = t.contains("enabled") ? t["enabled"].truthy() : true;
            const bool trusted = t.contains("trusted") ? t["trusted"].truthy() : true;
            if (enabled && trusted && t["name"].is_string())
                put(t["name"].str(), Spec{custom_tool_schema(t), "custom", t.contains("needs_approval") ? t["needs_approval"].truthy() : true,
                                          false, "custom", t["name"].str(), t, nullptr});
        }
        const std::string kb_mode(ctx.agent_["kb_mode"].string_or("auto"));
        if (ctx.agent_["knowledge"].truthy() && (kb_mode == "tool" || kb_mode == "both")) {
            auto probe = svc_->knowledge().search(Json::array(), "", 0, "", {});
            if (probe || probe.error().code != "unavailable")
                put("knowledge_search",
                    Spec{function_schema("knowledge_search",
                                         "Search this agent's knowledge base and return the most relevant excerpts, numbered for citation.",
                                         Json::object({{"query", Json::object({{"type", "string"}, {"description", "What to look for."}})}}),
                                         {"query"}),
                         "astrala", false, true, "internal", "Knowledge search", {}, nullptr});
        }
    }
    const Json subs = subagents_for(ctx);
    if (subs.size() > 0 && permitted("delegate")) {
        std::string roster;
        Json names = Json::array();
        for (const auto& s : subs.items()) {
            if (!roster.empty()) roster += "\n";
            roster += "- " + py_str(s["name"]) + ": " + py_str(s["description"]);
            names.push_back(s["name"]);
        }
        put("delegate",
            Spec{function_schema("delegate",
                                 "Hand a self-contained task to a subagent. It works on its own with its own tools and returns a report; "
                                 "it does not see this conversation, so put everything it needs in the task. For several "
                                 "independent tasks, call this once per task in the same reply: they run at the same time when there is "
                                 "room. Never let two of them change the same files.\nAvailable subagents:\n" + roster,
                                 Json::object({{"agent", Json::object({{"type", "string"}, {"enum", names}, {"description", "Which subagent."}})},
                                               {"task", Json::object({{"type", "string"}, {"description", "Complete instructions for the subagent."}})}}),
                                 {"agent", "task"}),
                 "astrala", false, true, "internal", "Delegate", {}, nullptr});
    }
    if (only != nullptr && !only->is_null()) {
        std::erase_if(specs, [&](const auto& p) {
            for (const auto& o : only->items()) {
                if (o.is_string() && o.str() == p.first) return false;
            }
            return true;
        });
    }
    if (!ctx.policy_json.is_null() && !ctx.policy_.all) {
        // Server mode, or a published agent: only what this role / this agent was granted.
        std::set<std::string> names = ctx.policy_.names;
        if (names.contains("knowledge")) names.insert("knowledge_search");
        std::erase_if(specs, [&](const auto& p) {
            const auto& [name, s] = p;
            bool granted = false;
            if (s.kind == "mcp") granted = ctx.policy_.mcp || names.contains(name);
            else if (s.kind == "custom") granted = ctx.policy_.custom || names.contains(name);
            else if (s.kind == "extra") granted = ctx.policy_.no_approval ? names.contains(name) : (!s.extra->host || names.contains(name));
            else granted = names.contains(name);
            return !granted;
        });
    }
    if (ctx.mode_ == "plan") std::erase_if(specs, [](const auto& p) { return !p.second.read_only; });
    if (offline()) std::erase_if(specs, [&](const auto& p) { return offline_blocked(p.first, &p.second); });
    if (ctx.tool_ceiling) std::erase_if(specs, [&](const auto& p) { return !ctx.tool_ceiling->contains(tool_key(p.first, p.second)); });
    return specs;
}

// ------------------------------------------------------------------------------------------------- prepare

std::expected<Json, app::HttpError> AgentService::prepare(const app::Context& ctx, Json body) {
    return prepare_for(ctx.me(), std::move(body));
}

std::expected<Json, app::HttpError> AgentService::prepare_for(const app::Principal& p, Json raw) {
    const bool server = svc_->config().is_server();
    Json body = Json::object();
    for (const auto& [k, v] : raw.members()) {
        if (!k.starts_with("_")) body.set(k, v);
    }
    if (body["session_id"].truthy()) {
        const std::string sid = py_str(body["session_id"]);
        if (!valid_id(sid)) return std::unexpected(app::http_error(400, "Bad session id"));
        if (SessionSink* s = sessions(); s != nullptr && server) {
            auto owner = s->owner(sid);
            if (owner && *owner && **owner != p.id) return std::unexpected(app::http_error(404, "No such chat"));
        }
    }
    std::optional<Json> agent_obj;
    if (body["agent_id"].truthy()) agent_obj = studio_->find(py_str(body["agent_id"]));
    if (body["agent_id"].truthy() && body["agent_id"] != Json("default")) {
        if (!agent_obj || (server && !app::can_view_agent(*agent_obj, p))) return std::unexpected(app::http_error(404, "No such agent"));
    }
    const bool foreign = server && agent_obj && std::string((*agent_obj)["owner_id"].string_or("owner")) != p.id && !p.is_admin();
    if (foreign) {
        // Someone else's agent keeps its own instructions; a person using it may make it stricter, not looser.
        body.erase("system_prompt");
        if (body["settings"].is_object()) {
            Json mine = body["settings"];
            if (!((*agent_obj).contains("tools_enabled") ? (*agent_obj)["tools_enabled"].truthy() : true)) mine.erase("tools_enabled");
            auto strict = [](const Json& v, int dflt) {
                const std::string_view s = v.string_or("");
                return s == "plan" ? 0 : s == "ask" ? 1 : s == "auto" ? 2 : dflt;
            };
            if (strict(mine["permission_mode"], 3) > strict((*agent_obj)["permission_mode"].truthy() ? (*agent_obj)["permission_mode"] : Json("ask"), 1))
                mine.erase("permission_mode");
            body.set("settings", std::move(mine));
        }
    }
    if (server) {
        const Json q = svc_->auth().quotas_for(p);
        if (q["requests_min"].truthy()) {
            auto [ok, retry] = svc_->auth().hit("chat:" + p.id, q["requests_min"].int_or(0), 60);
            if (!ok) {
                const auto secs = static_cast<std::int64_t>(retry) + 1;
                app::HttpError e = app::http_error(429, std::format("Too many requests. Try again in {} s.", secs));
                e.headers.emplace_back("Retry-After", std::to_string(secs));
                return std::unexpected(e);
            }
        }
        if (q["tokens_day"].truthy()) {
            const double now = detail::now();
            std::int64_t used = 0;
            if (auto r = svc_->db().one("SELECT COALESCE(SUM(COALESCE(prompt_tokens,0)+COALESCE(output_tokens,0)),0) AS n FROM replies "
                                        "WHERE user_id=? AND ts>?", {p.id, now - 86400.0}); r && *r)
                used = (**r)["n"].as_int().value_or(0);
            if (auto has = svc_->db().table_exists("usage_ledger"); has && *has) {
                const auto first = static_cast<std::int64_t>(std::floor((now - 86400.0) / 3600.0)) + 1;
                if (auto r = svc_->db().one("SELECT COALESCE(SUM(tokens), 0) AS n FROM usage_ledger WHERE user_id=? AND bucket>=?",
                                            {p.id, static_cast<long long>(first)}); r && *r)
                    used = std::max(used, (**r)["n"].as_int().value_or(0));
            }
            if (used >= q["tokens_day"].int_or(0))
                return std::unexpected(app::http_error(429, "Your daily token quota is used up. It resets over the next 24 hours."));
        }
    }
    if (body["context"].truthy()) {
        std::string mid;
        if (agent_obj && (*agent_obj)["model"].truthy()) mid = py_str((*agent_obj)["model"]);
        else if (body["model"].truthy()) mid = svc_->models().resolve(py_str(body["model"]));
        else mid = svc_->models().default_model();
        Json value;
        if (!mid.empty()) {
            if (auto mc = svc_->find<feat_chats::ModelContext>()) {
                auto v = mc->context_arg(mid, body["context"]);
                if (!v) return std::unexpected(v.error());
                value = *v ? Json(**v) : Json();
            } else if (auto i = detail::py_int(body["context"]); i && *i > 0) {
                value = *i;
            }
        }
        body.set("context", value);
    }
    body.set("_user", p.id);
    body.set("_principal", detail::principal_json(p));
    body.set("_policy", policy_for(*svc_, p, agent_obj ? *agent_obj : Json()));
    return body;
}

// ------------------------------------------------------------------------------------------------- context

std::unique_ptr<RunCtx> AgentService::context(const Json& req, app::EmitFn emit, std::stop_token stop) {
    auto ctx = std::make_unique<RunCtx>();
    ctx->owner_svc = this;
    ctx->stop_src = std::make_shared<std::stop_source>();
    ctx->emit_raw = std::move(emit);
    (void)stop;
    Json agent;
    if (req["_agent"].is_object()) agent = req["_agent"];   // a published snapshot, never the draft
    else if (req["agent_id"].truthy()) agent = studio_->find(py_str(req["agent_id"])).value_or(Json());
    Json settings = svc_->settings().settings();
    std::string model_id;
    if (req["model"].truthy()) model_id = svc_->models().resolve(py_str(req["model"]));
    if (model_id.empty()) model_id = svc_->models().default_model();
    if (agent.is_object() && agent["model"].truthy()) {
        model_id = svc_->models().resolve(py_str(agent["model"]));
        if (model_id.empty()) model_id = py_str(agent["model"]);
    }
    if (!model_id.empty()) {
        if (auto presets = model_presets()) {
            for (const auto& [k, v] : presets->sampling(model_id).members()) settings.set(k, v);
        }
    }
    if (agent.is_object()) {
        for (const auto& [k, v] : agent["settings"].members()) settings.set(k, v);
        settings.set("permission_mode", agent.contains("permission_mode") ? agent["permission_mode"] : Json("ask"));
        settings.set("tools_enabled", agent.contains("tools_enabled") ? agent["tools_enabled"] : Json(true));
    }
    for (auto k : kRequestSettings) {
        const Json& v = req["settings"][k];
        if (req["settings"].contains(k) && !v.is_null()) settings.set(k, v);
    }
    std::string mode(settings["permission_mode"].string_or("ask"));
    if (mode != "ask" && mode != "auto" && mode != "plan") mode = "ask";
    const Json& policy = req["_policy"];
    if (!policy.is_null() && mode == "auto" && !policy["auto_mode"].truthy()) mode = "ask";   // Auto only where granted
    std::string start_error, cwd_set, cwd;
    const std::string settings_cwd = expand_user(settings["cwd"].string_or(""));
    Json wanted_cwd = req["cwd"].truthy() ? req["cwd"] : req["chat"]["cwd"];
    const fs::path data_dir = svc_->paths().data;
    if (agent["cwd"].truthy()) {
        const std::string acwd = py_str(agent["cwd"]);
        cwd = expand_user(acwd);   // an agent's own working directory wins; the picker's rules apply (fails closed)
        if (auto why = folder_refusal(acwd, data_dir)) {
            start_error = "This agent's working folder cannot be used: " + acwd + " (" + *why + ")";
            cwd = settings_cwd;
        }
    } else if (wanted_cwd.truthy()) {
        cwd = settings_cwd;
        std::error_code ec;
        if (!(policy.is_null() || policy["all"].truthy())) {
            start_error = "Only accounts that may use tools on the server can set a working directory.";
        } else if (!wanted_cwd.is_string() || !fs::is_directory(expand_user(wanted_cwd.str()), ec)) {
            start_error = "The working directory does not exist: " + py_str(wanted_cwd);
        } else {
            const fs::path picked = fs::absolute(fs::path(expand_user(wanted_cwd.str())), ec).lexically_normal();
            std::string ps = picked.string();
            while (ps.size() > 1 && ps.back() == '/') ps.pop_back();
            if (folder_refusal(ps, data_dir)) start_error = "This folder cannot be used as a working directory: " + wanted_cwd.str();
            else cwd = cwd_set = ps;
        }
    } else {
        cwd = settings_cwd;
    }
    if (cwd_set.empty() && !cwd.empty()) {
        std::error_code ec;
        fs::create_directories(cwd, ec);
    }
    Json params = Json::object();
    for (auto k : kSampling) {
        if (!settings[k].is_null() && settings.contains(k)) params.set(k, settings[k]);
    }
    // options (Agent._options)
    std::string opt_error;
    const Json& opts = req["options"];
    if (req.contains("options") && !opts.is_null()) {
        if (!opts.is_object()) {
            opt_error = "options must be an object.";
        } else {
            [&] {
                if (!opts["seed"].is_null()) {
                    auto s = detail::py_int(opts["seed"]);
                    if (!s) { opt_error = "options.seed must be an integer."; return; }
                    params.set("seed", *s);
                    ctx->wanted.emplace_back("seed");
                }
                if (opts["stop"].truthy()) {
                    Json raw = opts["stop"].is_array() ? opts["stop"] : Json(Json::Array{opts["stop"]});
                    bool ok = raw.size() <= kMaxStops;
                    for (const auto& x : raw.items()) ok = ok && x.is_string() && !x.str().empty() && detail::cp_len(x.str()) <= kMaxStopChars;
                    if (!ok) { opt_error = std::format("options.stop takes up to {} non-empty strings.", kMaxStops); return; }
                    Json uniq = Json::array();
                    for (const auto& x : raw.items()) {
                        if (std::ranges::find(ctx->stops, x.str()) == ctx->stops.end()) {
                            ctx->stops.push_back(x.str());
                            uniq.push_back(x);
                        }
                    }
                    params.set("stop", uniq);
                    ctx->wanted.emplace_back("stop");
                }
                const Json& rf = opts["response_format"];
                if (rf.truthy()) {
                    const std::string kind(rf.is_object() ? rf["type"].string_or("") : "");
                    if (kind == "json_object") {
                        params.set("response_format", Json::object({{"type", "json_object"}}));
                        ctx->wanted.emplace_back("json");
                    } else if (kind == "json_schema") {
                        const Json& js = rf["json_schema"];
                        if (!js.is_object() || !js["schema"].is_object()) { opt_error = "options.response_format.json_schema needs a schema object."; return; }
                        static const auto bad = textlib::Regex::compile(R"([^A-Za-z0-9_-])");
                        const std::string nm = js["name"].truthy() ? py_str(js["name"]) : std::string("response");
                        std::string cleaned(cp_head(bad->sub("_", nm).value_or("response"), 64));
                        if (cleaned.empty()) cleaned = "response";
                        Json clean = Json::object({{"name", cleaned}, {"schema", js["schema"]}});
                        if (js.contains("strict")) clean.set("strict", js["strict"].truthy());
                        params.set("response_format", Json::object({{"type", "json_schema"}, {"json_schema", clean}}));
                        ctx->wanted.emplace_back("json_schema");
                    } else if (kind != "text") {
                        opt_error = "options.response_format.type must be json_object or json_schema.";
                        return;
                    }
                }
                if (opts["grammar"].truthy()) {
                    if (!opts["grammar"].is_string() || detail::cp_len(opts["grammar"].str()) > kMaxGrammarChars) {
                        opt_error = "options.grammar must be a GBNF grammar (text).";
                        return;
                    }
                    params.set("grammar", opts["grammar"]);
                    ctx->wanted.emplace_back("grammar");
                }
            }();
        }
        if (!opt_error.empty()) {
            ctx->stops.clear();
            ctx->wanted.clear();
        }
    }
    if (start_error.empty()) start_error = opt_error;
    const Json& msgs = req["messages"];
    if (req["continue"].truthy()) {
        const Json& last = msgs.size() > 0 ? msgs[msgs.size() - 1] : Json();
        if (last["role"] != Json("assistant") || !last["content"].is_string() || last["content"].str().empty()) {
            if (start_error.empty()) start_error = "There is no assistant reply to continue.";
        } else {
            ctx->prefix = last["content"].str();
            ctx->prefix_mode = "continue";
        }
    } else if (req["prefill"].is_string() && !req["prefill"].str().empty()) {
        ctx->prefix = std::string(cp_head(req["prefill"].str(), kMaxPrefillChars));
        ctx->prefix_mode = "prefill";
    }
    ctx->temporary_ = req["temporary"].truthy();
    ctx->session_id_ = ctx->temporary_ || !req["session_id"].truthy() ? std::string() : py_str(req["session_id"]);
    ctx->agent_ = agent;
    ctx->agent_id_ = agent.is_object() && agent["id"].is_string() ? agent["id"].str() : std::string("default");
    ctx->agent_name = agent.is_object() && agent.contains("name") ? py_str(agent["name"]) : std::string("Astrala");
    ctx->settings_ = settings;
    ctx->mode_ = mode;
    // A published conversation has nobody who could have said "always": only an admin's pre-approval counts there
    // (C++ hardening; Python's publish route never sends "auto_allow" either).
    if (!req["_channel"].truthy())
        for (const auto& a : req["auto_allow"].items()) ctx->auto_allow->insert(py_str(a));
    ctx->cwd_ = cwd;
    ctx->model_id_ = model_id;
    ctx->params = params;
    ctx->cwd_set = cwd_set;
    ctx->start_error = start_error;
    ctx->max_steps = settings["max_steps"].truthy() ? detail::py_int(settings["max_steps"]).value_or(kDefaultMaxSteps) : kDefaultMaxSteps;
    if (req["todos"].is_array()) *ctx->todos = req["todos"];
    ctx->user_ = req["_user"].truthy() ? py_str(req["_user"]) : std::string("owner");
    ctx->principal_ = detail::principal_from(req["_principal"]);
    ctx->channel_ = req["_channel"];
    ctx->policy_json = policy;
    ctx->policy_ = detail::policy_from_json(policy);
    if (auto c = detail::py_int(req["context"]); c && *c > 0 && !req["context"].is_bool()) ctx->context = *c;
    return ctx;
}

// ------------------------------------------------------------------------------------------------- messages

std::pair<std::string, Json> AgentService::system_prompt(RunCtx& ctx, const Json& req, bool with_tools, const std::string* summary) {
    Json info = Json::object();
    std::string system;
    const std::string over(py_strip(req["system_prompt"].string_or("")));
    if (!over.empty()) {
        system = over;
        info.set("system", "chat");
    } else if (ctx.agent_.is_object() && !py_strip(ctx.agent_["instructions"].string_or("")).empty()) {
        system = std::string(py_strip(ctx.agent_["instructions"].string_or("")));
        info.set("system", "agent");
    } else {
        std::string preset;
        if (auto p = model_presets()) preset = std::string(py_strip(p->system_prompt(ctx.model_id_)));
        system = !preset.empty() ? preset : std::string(py_strip(ctx.settings_["system_prompt"].string_or("")));
        info.set("system", preset.empty() ? "global" : "model");
    }
    if (ctx.settings_.contains("load_rules") ? ctx.settings_["load_rules"].truthy() : true) {
        if (ctx.host_ok("read_file")) {
            for (auto name : kRulesFiles) {
                const fs::path p = fs::path(ctx.cwd_) / name;
                std::error_code ec;
                if (!fs::is_regular_file(p, ec)) continue;
                std::ifstream in(p, std::ios::binary);
                std::string data;
                data.resize(kMaxRulesChars * 4);
                in.read(data.data(), static_cast<std::streamsize>(data.size()));
                data.resize(static_cast<std::size_t>(in.gcount()));
                const std::string textv = text::repair_utf8(data);
                system += "\n\n# Project rules (from " + std::string(name) + " in the working directory)\n" +
                          std::string(py_strip(cp_head(textv, kMaxRulesChars)));
                info.set("rules", std::string(name));
                break;
            }
        }
    }
    for (const auto& part : hooks().prompt_parts) {
        if (auto extra = part(ctx, req); extra && !py_strip(*extra).empty()) system += "\n\n" + std::string(py_strip(*extra));
    }
    if (with_tools) {
        system += "\n\n# Environment\n- Working directory: " + ctx.cwd_ + "\n- Platform: macOS on Apple Silicon\n- Date: " + today_iso();
        if (offline()) system += "\n- Offline mode: web search, web fetch and remote MCP tools are turned off.";
    }
    if (ctx.mode_ == "plan") system += kPlanNotice;
    if (summary != nullptr && !summary->empty())
        system += "\n\n# Summary of the earlier conversation\n" + std::string(py_strip(*summary));
    return {system, info};
}

namespace {
// Agent._expand_mentions: @file references inside the working folder (never the data folder).
std::string expand_mentions(const std::string& textv, const std::string& cwd, std::int64_t& budget, Json& attached,
                            const fs::path& data_dir) {
    static const auto rx = textlib::Regex::compile(R"((?<![\w/@])@((?:~|\.{1,2})?/?[\w.\-]+(?:/[\w.\-]+)*))",
                                                   {0, true});
    if (!rx) return textv;
    std::vector<std::string> blocks;
    auto all = rx->find_all(textv, 1000);
    if (!all) return textv;
    for (const auto& m : *all) {
        const std::string raw(detail::py_rstrip(std::string(text::trim_right(m.group(1).value_or("")))));
        std::string r = raw;
        while (!r.empty() && std::string_view(".,;:!?)").find(r.back()) != std::string_view::npos) r.pop_back();
        fs::path p(expand_user(r));
        if (!p.is_absolute()) p = fs::path(cwd) / p;
        std::error_code ec;
        if (!fs::is_regular_file(p, ec)) continue;
        bool dup = false;
        for (const auto& a : attached.items()) dup = dup || a.str() == r;
        if (dup || inside_any(p, {data_dir})) continue;
        const fs::path real = fs::canonical(p, ec);
        if (ec) continue;
        std::ifstream in(real, std::ios::binary);
        std::string data(kMaxMentionBytes + 1, '\0');
        in.read(data.data(), static_cast<std::streamsize>(data.size()));
        data.resize(static_cast<std::size_t>(in.gcount()));
        if (data.substr(0, 4096).find('\0') != std::string::npos || budget <= 0) continue;
        const bool clipped = data.size() > kMaxMentionBytes;
        data.resize(std::min<std::size_t>(data.size(), std::min<std::size_t>(kMaxMentionBytes, static_cast<std::size_t>(budget))));
        const std::string body = text::repair_utf8(data);
        budget -= static_cast<std::int64_t>(detail::cp_len(body));
        attached.push_back(r);
        blocks.push_back("<file path=\"" + r + "\">\n" + body + "\n" + (clipped ? "[file truncated]\n" : "") + "</file>");
    }
    if (blocks.empty()) return textv;
    std::string out = textv + "\n\n";
    for (std::size_t i = 0; i < blocks.size(); ++i) out += (i ? "\n\n" : "") + blocks[i];
    return out;
}

std::string attach_files(const std::string& textv, const Json& files, std::int64_t& budget) {
    std::vector<std::string> blocks;
    static const auto bad = textlib::Regex::compile(R"(["<>\n\r])");
    for (const auto& f : files.items()) {
        if (!f.is_object() || !f["text"].is_string()) continue;
        const std::string name0 = f["name"].truthy() ? py_str(f["name"]) : std::string("file");
        const std::string name(cp_head(bad->sub("_", name0).value_or("file"), 200));
        const std::string& body0 = f["text"].str();
        if (budget <= 0) {
            blocks.push_back("<file name=\"" + name + "\">\n[file left out: the attachment budget is used up]\n</file>");
            continue;
        }
        const std::size_t cap = std::min<std::size_t>(kMaxMentionBytes, static_cast<std::size_t>(budget));
        const bool clipped = detail::cp_len(body0) > cap;
        const std::string body(cp_head(body0, cap));
        budget -= static_cast<std::int64_t>(detail::cp_len(body));
        blocks.push_back("<file name=\"" + name + "\">\n" + body + "\n" + (clipped ? "[file truncated]\n" : "") + "</file>");
    }
    if (blocks.empty()) return textv;
    std::string out = textv + "\n\n";
    for (std::size_t i = 0; i < blocks.size(); ++i) out += (i ? "\n\n" : "") + blocks[i];
    return out;
}
}   // namespace

std::pair<Json, Json> AgentService::build_messages(const Json& client_messages, const std::string& system, RunCtx& ctx, bool vision,
                                                   bool audio_ok) {
    Json out = Json::array();
    if (!system.empty()) out.push_back(Json::object({{"role", "system"}, {"content", system}}));
    Json info = Json::object({{"mentions", Json::array()}, {"dropped_images", 0}});
    std::vector<std::string> pending;
    std::int64_t budget = static_cast<std::int64_t>(kMaxMentionTotal);
    std::int64_t dropped = 0;
    Json mentions = Json::array();
    auto close_pending = [&] {
        for (const auto& cid : pending)
            out.push_back(Json::object({{"role", "tool"}, {"tool_call_id", cid}, {"content", "[interrupted before a result was returned]"}}));
        pending.clear();
    };
    for (const auto& m : client_messages.items()) {
        if (!m.is_object()) continue;
        const std::string role(m["role"].string_or(""));
        if (role != "tool") close_pending();
        if (role == "user") {
            std::string textv = m["content"].is_string() ? m["content"].str() : std::string();
            if (ctx.host_ok("read_file")) textv = expand_mentions(textv, ctx.cwd_, budget, mentions, svc_->paths().data);
            if (m["files"].truthy()) textv = attach_files(textv, m["files"], budget);
            Json msg = Json::object({{"role", "user"}, {"content", textv}});
            const Json& images = m["images"];
            if (images.truthy() && vision) {
                Json paths = Json::array();
                for (const auto& u : images.items()) {
                    if (auto p = save_data_url(py_str(u), svc_->paths().uploads)) paths.push_back(*p);
                }
                if (paths.size() > 0) msg.set("images", paths);
            } else if (images.truthy()) {
                dropped += static_cast<std::int64_t>(images.size());
            }
            // audioin.attach: the clip itself for a model that hears audio, else its transcript. The audio-input
            // package is looked up per request (no link dependency); without it audio references are ignored.
            if (m["audio"].truthy()) {
                if (auto audio = svc_->find<feat_audio3d::AudioInput>())
                    audio->attach(msg, m, ctx.user_, audio_ok, !ctx.session_id_.empty() && !ctx.temporary_, info);
            }
            out.push_back(std::move(msg));
        } else if (role == "assistant") {
            const Json& calls = m["tool_calls"];
            if (!(m["content"].truthy() || calls.truthy())) continue;
            // Content the model server accepts: a string or a list of parts (anything else as its JSON text).
            const Json& mc = m["content"];
            Json content = !mc.truthy() ? Json("") : (mc.is_string() || mc.is_array()) ? mc : Json(mc.dump());
            Json msg = Json::object({{"role", "assistant"}, {"content", std::move(content)}});
            if (m["reasoning_content"].truthy()) msg.set("reasoning_content", m["reasoning_content"]);
            if (calls.truthy()) {
                Json tc = Json::array();
                for (const auto& c : calls.items()) {
                    // Astrala's stored shape {id, name, arguments} or the OpenAI shape {id, function: {name, arguments}}.
                    // A call without a name cannot be replayed (llama.cpp refuses the whole request: the chat would
                    // stay broken), so it is left out; a missing id gets one, so its result can still be matched.
                    const Json& fn = c["function"];
                    const Json& name = c["name"].is_string() ? c["name"] : fn["name"];
                    if (!name.is_string() || name.str().empty()) continue;
                    const Json& args = c.contains("arguments") ? c["arguments"] : fn["arguments"];
                    const std::string id = c["id"].is_string() && !c["id"].str().empty()
                                               ? c["id"].str()
                                               : std::format("call_{}_{}", out.size(), tc.size());
                    tc.push_back(Json::object({{"id", id}, {"type", "function"},
                                               {"function", Json::object({{"name", name}, {"arguments", args.truthy() ? args : Json::object()}})}}));
                    pending.push_back(id);
                }
                if (tc.size() > 0) msg.set("tool_calls", std::move(tc));
                else if (!m["content"].truthy()) continue;
            }
            out.push_back(std::move(msg));
        } else if (role == "tool") {
            // A result needs the id of a call it answers: without one it takes the oldest unanswered call's, and a
            // result that answers nothing is left out (the model server refuses null ids).
            std::string cid = m["tool_call_id"].is_string() ? m["tool_call_id"].str() : std::string();
            auto it = std::ranges::find(pending, cid);
            if (it == pending.end() && cid.empty() && !pending.empty()) it = pending.begin();
            if (it == pending.end() && cid.empty()) continue;
            if (it != pending.end()) {
                cid = *it;
                pending.erase(it);
            }
            const Json& tcn = m["content"];
            out.push_back(Json::object({{"role", "tool"}, {"tool_call_id", cid},
                                        {"content", !tcn.truthy() ? Json("") : (tcn.is_string() || tcn.is_array()) ? tcn : Json(tcn.dump())}}));
        }
    }
    close_pending();
    info.set("mentions", mentions);
    info.set("dropped_images", dropped);
    return {out, info};
}

void AgentService::apply_options(RunCtx& ctx, Json& messages) {
    const auto feats = svc_->models().request_features(ctx.model_id_);
    std::vector<std::string> missing;
    for (const auto& w : ctx.wanted) {
        if (!feats.contains(w) && w != "stop") missing.push_back(w);
    }
    if (std::ranges::find(missing, "json") != missing.end() && feats.contains("json_schema")) std::erase(missing, std::string("json"));
    auto notice = [&](const std::string& t) { ctx.send(Json::object({{"type", "notice"}, {"message", t}, {"content", t}})); };
    if (std::ranges::find(ctx.wanted, "grammar") != ctx.wanted.end() && ctx.params.contains("response_format") && feats.contains("grammar")) {
        ctx.params.erase("response_format");
        notice("A grammar and a response format were both given; the grammar was used.");
    }
    if (!missing.empty()) {
        std::string labels;
        for (const auto& w : missing) {
            if (w == "seed") ctx.params.erase("seed");
            else if (w == "json" || w == "json_schema") ctx.params.erase("response_format");
            else if (w == "grammar") ctx.params.erase("grammar");
            labels += (labels.empty() ? "" : ", ") + feature_label(w);
        }
        notice(ctx.model_id_ + " cannot use " + labels + "; the reply is generated without it.");
    }
    if (ctx.prefix_mode.empty()) return;
    const bool native = feats.contains("prefill");
    auto* items = messages.mutable_items();
    if (ctx.prefix_mode == "continue") {
        if (!items->empty() && items->back()["role"] == Json("assistant") && native) {
            items->back() = Json::object({{"role", "assistant"}, {"content", items->back()["content"].truthy() ? items->back()["content"] : Json("")}});
            ctx.params.set("continue_final", true);
        } else {
            items->push_back(Json::object({{"role", "user"}, {"content", "Continue your previous reply exactly where it stopped, mid-sentence "
                                                                         "if needed. Do not repeat anything already written and do not comment on the continuation."}}));
            ctx.params.set("_fallback", 1);
            notice(ctx.model_id_ + " cannot continue a reply directly; it was asked to carry on instead.");
        }
    } else if (native) {
        items->push_back(Json::object({{"role", "assistant"}, {"content", *ctx.prefix}}));
        ctx.params.set("continue_final", true);
    } else {
        const std::string note = "\n\n# Reply already begun\nYour reply to the last message has already begun with the text between the "
                                 "markers below, and the user can see it. Write only what comes next, continuing mid-sentence if needed. "
                                 "Do not repeat it.\n<<<\n" + *ctx.prefix + "\n>>>";
        if (!items->empty() && (*items)[0]["role"] == Json("system")) (*items)[0].set("content", (*items)[0]["content"].str() + note);
        else items->insert(items->begin(), Json::object({{"role", "system"}, {"content", std::string(py_strip(note))}}));
        ctx.params.set("_fallback", 1);
        notice(ctx.model_id_ + " cannot start from given text; it was instructed to continue it instead.");
    }
}

Result<std::string> AgentService::ensure_model(RunCtx& ctx, const std::string& wanted) {
    auto& mm = svc_->models();
    std::string target = wanted.empty() ? mm.default_model() : mm.resolve(wanted);
    if (target.empty()) target = wanted;
    if (target.empty()) return fail("model", "No model is selected. Pick one in the model menu.");
    if (target.find("::") == std::string::npos || mm.provider(detail::provider_of(target)) == nullptr)
        return fail("model", "Unknown model: " + target);
    if (!ctx.hold_ || ctx.hold_->model() != target) {   // manager.unhold(old); manager.hold(target)
        ctx.hold_.reset();
        ctx.hold_ = hold_model(*svc_, target);
    }
    return target;
}

// ------------------------------------------------------------------------------------------------- run

// The licence gates, before anything starts (and so before a model load): the agent's own add_before_run hooks, then
// the core's before-start hooks with kind "run".
Status AgentService::before_start(const Json& req) const {
    for (const auto& check : hooks().before_run) {
        if (auto st = check(req); !st) return st;
    }
    const Json info = Json::object({{"model", req["model"]}, {"user", req["_user"].truthy() ? req["_user"] : Json("owner")},
                                    {"agent", req["_agent"]}});
    if (auto no = svc_->check_before_start("run", info)) return fail("license", no->message, no->status);
    return {};
}

namespace {

// The event types a filter may return for an input event of type `type` (run_seams.hpp RunFilter::filter).
bool allowed_output(const Json& in_type, const Json& out) {
    if (!out.is_object() || !out["type"].is_string()) return false;
    const Json& t = out["type"];
    // "thinking": held reasoning is released screened at the end of its generation (studiotest OutputFilter, bf4da12)
    return t == in_type || t == Json("guardrail") || t == Json("text") || t == Json("thinking") || t == Json("notice") ||
           t == Json("error");
}

// Passes `events` (filter output) on through `inner`, in order; false = the client left (stop).
bool pass_on(std::vector<Json>& events, const Json& in_type, const app::EmitFn& inner, std::string* capture = nullptr) {
    std::size_t n = 0;
    for (auto& e : events) {
        if (++n > kMaxGuardEvents) break;
        if (!allowed_output(in_type, e)) continue;
        if (capture != nullptr && e["type"] == Json("text") && !e.contains("parent") && e["text"].is_string()) *capture += e["text"].str();
        if (!inner(std::move(e))) return false;
    }
    return true;
}

// An emit function that sends every event through the run's guard filter before `inner` (record + forward). A filter
// that fails or throws drops the event, sends kGuardFailedText once and stops the run (fails closed).
app::EmitFn guarded_emit(std::shared_ptr<GuardState> g, app::EmitFn inner) {
    return [g = std::move(g), inner = std::move(inner)](app::Event ev) -> bool {
        std::scoped_lock l(g->mu);
        if (g->failed) return false;
        const Json in_type = ev["type"];
        Result<std::vector<Json>> out = std::vector<Json>{};
        try {
            out = g->filter->filter(std::move(ev));
        } catch (...) {
            out = std::unexpected(Error{"guard", "the filter threw", 0});
        }
        if (!out) {
            g->failed = true;
            (void)inner(Json::object({{"type", "error"}, {"message", std::string(kGuardFailedText)}}));
            return false;
        }
        return pass_on(*out, in_type, inner, g->capture ? &*g->capture : nullptr);
    };
}

// RunFilter::finish through `inner`, under the guard's lock (end of a run, also when it was stopped).
void guard_finish(GuardState& g, const app::EmitFn& inner) {
    std::scoped_lock l(g.mu);
    if (g.failed) return;
    Result<std::vector<Json>> out = std::vector<Json>{};
    try {
        out = g.filter->finish();
    } catch (...) {
        out = std::unexpected(Error{"guard", "finish threw", 0});
    }
    if (!out) {
        g.failed = true;   // what was held back is dropped, never released unchecked
        (void)inner(Json::object({{"type", "error"}, {"message", std::string(kGuardFailedText)}}));
        return;
    }
    (void)pass_on(*out, Json("text"), inner);
}

// RunFilter::check_input with a deadline: a stop source triggered by the run's stop or by a timer; a check that
// returns after the deadline (or fails, or throws) is an Error.
Result<InputVerdict> timed_input_check(RunFilter& f, const Json& req, std::chrono::milliseconds limit, std::stop_token run_stop) {
    std::stop_source src;
    std::stop_callback link(run_stop, [&src] { src.request_stop(); });
    std::mutex m;
    std::condition_variable_any cv;
    bool done = false;   // guarded by m
    std::jthread timer([&](std::stop_token st) {
        std::unique_lock lk(m);
        if (!cv.wait_for(lk, st, limit, [&] { return done; }) && !st.stop_requested()) src.request_stop();
    });
    Result<InputVerdict> r = InputVerdict{};
    try {
        r = f.check_input(req, src.get_token());
    } catch (...) {
        r = std::unexpected(Error{"guard", "the input check threw", 0});
    }
    {
        std::scoped_lock lk(m);
        done = true;
    }
    cv.notify_all();
    timer.request_stop();
    timer.join();
    if (r && src.stop_requested()) return fail("timeout", "the input check did not finish in time");
    return r;
}

// The refusal reply (studiotest.guarded_run): assistant_start, text, done; nothing is recorded or stored.
void send_refusal(const app::EmitFn& emit, const std::string& text) {
    (void)emit(Json::object({{"type", "assistant_start"}}));
    (void)emit(Json::object({{"type", "text"}, {"text", text}}));
    (void)emit(Json::object({{"type", "done"}}));
}

}   // namespace

Result<std::shared_ptr<GuardState>> AgentService::begin_guard(const Json& req) const {
    auto guard = svc_->find<RunGuard>();
    if (!guard) return std::shared_ptr<GuardState>();
    Result<std::unique_ptr<RunFilter>> f = std::unique_ptr<RunFilter>();
    try {
        f = guard->begin(req);
    } catch (...) {
        return fail("guard", "the guard threw");
    }
    if (!f) return std::unexpected(f.error());
    if (!*f) return std::shared_ptr<GuardState>();
    auto g = std::make_shared<GuardState>();
    g->filter = std::move(*f);
    return g;
}

Status AgentService::run(const Json& prepared, const app::EmitFn& emit, std::stop_token stop) {
    if (auto st = before_start(prepared); !st) return st;
    // 1. studiotest.guarded_run: the input check, before anything else sees the request.
    auto guard = begin_guard(prepared);
    if (!guard) {
        send_refusal(emit, std::string(kGuardRefusedText));
        return {};
    }
    Json req = prepared;
    if (*guard) {
        auto rg = svc_->find<RunGuard>();
        const auto limit = std::min<std::chrono::milliseconds>(rg ? rg->input_timeout() : std::chrono::milliseconds(kGuardInputTimeout),
                                                               kGuardInputTimeoutMax);
        Result<InputVerdict> verdict = InputVerdict{};
        {
            std::scoped_lock l((*guard)->mu);
            verdict = timed_input_check(*(*guard)->filter, prepared, limit, stop);
        }
        if (!verdict) {
            send_refusal(emit, std::string(kGuardRefusedText));
            return {};
        }
        std::size_t n = 0;
        for (auto& e : verdict->events) {
            if (++n > kMaxGuardEvents || !e.is_object()) continue;
            e.set("type", "guardrail");
            (void)emit(std::move(e));
        }
        if (verdict->refusal) {
            send_refusal(emit, *verdict->refusal);
            return {};
        }
        // Only the transcript and the per-chat system prompt can change; policy, account and the rest stay.
        if (verdict->messages && verdict->messages->is_array()) req.set("messages", *verdict->messages);
        if (verdict->system_prompt) req.set("system_prompt", *verdict->system_prompt);
    }
    const Json client_messages = req["messages"].is_array() ? req["messages"] : Json::array();
    auto recorder = std::make_shared<Recorder>(client_messages, req["continue"].truthy());
    std::mutex rec_mu;   // the recorder may be fed from threads a tool starts
    app::EmitFn record = [&, recorder](app::Event ev) {
        {
            std::scoped_lock l(rec_mu);
            recorder->feed(ev);
        }
        return emit(std::move(ev));
    };
    // 2. The emit filter sits before the recorder: what is stored is what was sent.
    app::EmitFn out = *guard ? guarded_emit(*guard, record) : record;
    auto ctx = context(req, out, stop);
    ctx->guard = *guard;
    std::stop_callback link(stop, [src = ctx->stop_src] { src->request_stop(); });
    if (!ctx->start_error.empty()) {
        (void)out(Json::object({{"type", "error"}, {"message", ctx->start_error}}));
        if (*guard) guard_finish(**guard, record);
        (void)emit(Json::object({{"type", "done"}}));
        return {};
    }
    // 3. on_session_start: this run's own agent copy; only its instructions are taken back.
    if (*guard) {
        Json copy = ctx->agent_;
        Status st;
        {
            std::scoped_lock l((*guard)->mu);
            try {
                st = (*guard)->filter->on_session_start(copy, *ctx);
            } catch (...) {
                st = fail("guard", "on_session_start threw");
            }
        }
        if (st && ctx->agent_.is_object() && copy.is_object() && copy["instructions"].is_string())
            ctx->agent_.set("instructions", copy["instructions"]);
    }
    const Hooks h = hooks();
    for (const auto& hook : h.session_start) hook(*ctx);
    run_turn(*ctx, req, client_messages);
    ctx->hold_.reset();   // finally: manager.unhold(ctx.hold), before the session is saved
    if (*guard) guard_finish(**guard, record);   // held-back text, checked, before the transcript is stored
    {
        std::scoped_lock l(rec_mu);
        save_session(*ctx, req, *recorder);
    }
    for (const auto& hook : h.session_stop) hook(*ctx);
    if (ctx->stopped()) return {};   // the registry adds {"type":"done","cancelled":true}
    (void)emit(ctx->unfinished.empty() ? Json::object({{"type", "done"}}) : Json::object({{"type", "done"}, {"unfinished", ctx->unfinished}}));
    return {};
}

void AgentService::run_turn(RunCtx& ctx, const Json& req, const Json& client_messages) {
    auto target = ensure_model(ctx, ctx.model_id_);
    if (!target) {
        ctx.send(Json::object({{"type", "error"}, {"message", target.error().message}}));
        return;
    }
    ctx.model_id_ = *target;
    const Json* last_user = nullptr;
    for (std::size_t i = client_messages.size(); i-- > 0;) {
        if (client_messages[i]["role"] == Json("user")) {
            last_user = &client_messages[i];
            break;
        }
    }
    const std::string user_text = last_user != nullptr && (*last_user)["content"].is_string() ? (*last_user)["content"].str() : std::string();
    const Hooks turn_hooks = hooks();
    for (const auto& handler : turn_hooks.turn_handlers) {
        const Result<bool> handled = handler.fn(ctx, req, client_messages);
        if (handled.has_value() && handled.value()) return;
        if (ctx.stopped()) return;
    }
    std::string topic_instructions;
    if (ctx.agent_.is_object() && last_user != nullptr && client_messages.size() > 0 &&
        last_user == &client_messages[client_messages.size() - 1]) {
        const Json state = req["topic_state"].truthy() && !ctx.topic_state_forgotten ? req["topic_state"] : Json();
        const Json& topics = ctx.agent_["topics"];
        const Json matched = match_topic(topics, user_text);
        const Json* resume = nullptr;
        for (const auto& t : topics.items()) {
            if (state.truthy() && t["id"] == state["topic"]) {
                resume = &t;
                break;
            }
        }
        if (resume != nullptr && !(matched.truthy() && matched["topic"]["id"] != (*resume)["id"])) {
            run_script(ctx, *resume, state, user_text);
            return;
        }
        if (state.truthy()) ctx.send(Json::object({{"type", "topic_state"}, {"state", Json()}}));
        if (matched.truthy()) {
            const Json& topic = matched["topic"];
            ctx.send(Json::object({{"type", "topic"}, {"id", topic["id"]}, {"name", topic["name"]}, {"trigger", matched["trigger"]},
                                   {"kind", topic["kind"]}}));
            if (topic["kind"] == Json("script") && topic["steps"].truthy()) {
                run_script(ctx, topic, Json(), user_text);
                return;
            }
            if (topic["instructions"].truthy())
                topic_instructions = "\n\n# Topic: " + py_str(topic["name"]) +
                                     "\nThe user's message matches this topic. Follow these instructions for this reply:\n" +
                                     std::string(py_strip(topic["instructions"].string_or("")));
        }
    }
    const Specs tools = build_tools(ctx);
    // _after_summary
    Json history = client_messages;
    std::optional<std::string> summary;
    for (std::size_t i = client_messages.size(); i-- > 0;) {
        if (client_messages[i]["role"] == Json("summary")) {
            Json rest = Json::array();
            for (std::size_t k = i + 1; k < client_messages.size(); ++k) rest.push_back(client_messages[k]);
            history = std::move(rest);
            summary = client_messages[i]["content"].truthy() ? py_str(client_messages[i]["content"]) : std::string();
            break;
        }
    }
    auto [system, info] = system_prompt(ctx, req, !tools.empty(), summary ? &*summary : nullptr);
    system += topic_instructions;
    const std::string kb_mode(ctx.agent_["kb_mode"].string_or("auto"));
    if (ctx.agent_.is_object() && ctx.agent_["knowledge"].truthy() && topic_instructions.empty() &&
        (kb_mode == "auto" || kb_mode == "both") && !py_strip(user_text).empty()) {
        Json results = retrieve(ctx, user_text);
        if (results.size() > 0) {
            {
                std::scoped_lock l(ctx.sources_mu_);
                ctx.sources_ = results;
            }
            ctx.send(Json::object({{"type", "sources"}, {"sources", public_sources(results)}}));
            system += "\n\n# Knowledge\nThese excerpts come from your knowledge base. Base your answer on them and cite the ones "
                      "you use inline as [1], [2]. If they do not contain the answer, say so instead of guessing.\n\n" +
                      format_context(results);
        }
    }
    const bool vision = svc_->models().supports_vision(ctx.model_id_);
    auto [messages, minfo] = build_messages(history, system, ctx, vision, hears_audio(ctx.model_id_));
    if (minfo["dropped_images"].int_or(0) > 0)
        ctx.send(Json::object({{"type", "notice"}, {"message", "This model cannot see images; the attached image was left out."}}));
    if (auto audio = svc_->find<feat_audio3d::AudioInput>()) {   // audioin.turn_event: which clips were heard / read
        if (Json ev = audio->turn_event(minfo); !ev.is_null()) ctx.send(ev);
    }
    apply_options(ctx, messages);
    ctx.send(Json::object({{"type", "context"}, {"model", ctx.model_id_}, {"mode", ctx.mode_}, {"system", info["system"]},
                           {"rules", info["rules"]}, {"mentions", minfo["mentions"]}, {"tools", tools.size()},
                           {"agent", ctx.agent_name}, {"cwd", ctx.host_ok("read_file") ? Json(ctx.cwd_) : Json()},
                           {"temporary", ctx.temporary_}}));
    (void)loop(ctx, messages, tools);
}

// audioin.native, as the audio-input package ports it (Clips::native): the provider kinds that pass input_audio
// parts, and the model's request features name "audio".
bool AgentService::hears_audio(std::string_view model_id) const {
    const auto sep = model_id.find("::");
    if (sep == std::string_view::npos) return false;
    auto prov = svc_->models().provider(model_id.substr(0, sep));
    if (!prov) return false;
    const std::string_view kind = prov->kind();
    if (kind != "llamacpp" && kind != "lmstudio" && kind != "custom" && kind != "openai") return false;
    return prov->request_features(model_id.substr(sep + 2)).contains("audio");
}

Json AgentService::retrieve(RunCtx& ctx, const std::string& query) {
    Json merged = Json::array();
    std::int64_t limit = 5;
    for (const auto& kb : ctx.agent_["knowledge"].items()) limit = std::max<std::int64_t>(limit == 5 && kb["top_k"].truthy() ? 0 : limit, kb["top_k"].truthy() ? kb["top_k"].int_or(5) : 5);
    const auto t0 = std::chrono::steady_clock::now();
    auto r = svc_->knowledge().search(ctx.agent_["knowledge"], query, std::min<std::int64_t>(limit, 10), "auto", ctx.stop_token());
    if (ctx.guard) {   // the knowledge-search observer (studiotest.install_search_observer)
        std::scoped_lock l(ctx.guard->mu);
        try {
            ctx.guard->filter->on_search(ctx.agent_["knowledge"], query, r, seconds_since(t0));
        } catch (...) {
        }
    }
    if (!r) {
        if (r.error().code != "unavailable")
            ctx.send(Json::object({{"type", "notice"}, {"message", "Knowledge search failed: " + r.error().message}}));
        return merged;
    }
    std::vector<Json> all;
    for (const auto& x : (*r)["results"].items()) all.push_back(x);
    std::ranges::stable_sort(all, [](const Json& a, const Json& b) { return a["score"].double_or(0) > b["score"].double_or(0); });
    for (std::size_t i = 0; i < all.size() && std::cmp_less(i, std::min<std::int64_t>(limit, 10)); ++i) merged.push_back(all[i]);
    if (ctx.guard && merged.size() > 0) {
        // The sources step (OutputFilter on "sources"): the excerpts are rewritten before the model or the client
        // sees them. A failure or a changed count drops them all (fails closed).
        Result<Json> rw = Json();
        {
            std::scoped_lock l(ctx.guard->mu);
            try {
                rw = ctx.guard->filter->rewrite_sources(merged);
            } catch (...) {
                rw = std::unexpected(Error{"guard", "rewrite_sources threw", 0});
            }
        }
        if (!rw || !rw->is_array() || rw->size() != merged.size()) {
            ctx.send(Json::object({{"type", "notice"}, {"message", "The knowledge excerpts were left out: a safety check failed."}}));
            return Json::array();
        }
        merged = std::move(*rw);
    }
    return merged;
}

std::optional<AgentService::Generated> AgentService::generate(RunCtx& ctx, Json& messages, const Specs& tools, std::int64_t step,
                                                             const std::string& topic, const Json* params) {
    Json ev0 = Json::object({{"type", "assistant_start"}});
    if (!topic.empty()) ev0.set("topic", topic);
    ctx.send(ev0);
    std::string think, textv;
    std::vector<Json> calls;
    Json stats = Json::object();
    const bool first_turn = step == 0 && !ctx.prefix_mode.empty() && ctx.depth_ == 0;
    const bool keep_ws = first_turn;
    if (first_turn && ctx.prefix_mode == "prefill") {
        textv = ctx.prefix.value_or("");
        ctx.send(Json::object({{"type", "text"}, {"text", textv}}));
    }
    std::optional<StopCutter> cutter;
    if (!ctx.stops.empty() && ctx.depth_ == 0) cutter.emplace(ctx.stops);
    Json send_params = Json::object();
    for (const auto& [k, v] : (params != nullptr ? *params : ctx.params).members()) {
        if (!k.starts_with("_")) send_params.set(k, v);
    }
    if (!first_turn) send_params.erase("continue_final");
    Json schemas = Json::array();
    for (const auto& [n, s] : tools) schemas.push_back(s.schema);
    auto t0 = std::chrono::steady_clock::now();
    std::optional<double> ttft;
    double waited = 0;
    bool stopped = false, failed = false;
    std::string error_message;
    auto add_text = [&](const std::string& raw) {
        const std::string s = textv.empty() && !keep_ws ? std::string(detail::py_lstrip(raw)) : raw;
        if (s.empty()) return;
        if (!ttft) ttft = seconds_since(t0);
        textv += s;
        ctx.send(Json::object({{"type", "text"}, {"text", s}}));
    };
    app::ChatRequest request{messages, schemas.size() > 0 ? schemas : Json(), send_params};
    app::StreamOptions so;
    so.user = ctx.user_;
    so.context = ctx.context;
    so.shared_context = ctx.shared_context;
    so.on_wait = [&](const Json& w) {
        if (w["type"] == Json("ready")) {
            t0 = std::chrono::steady_clock::now();
            waited = w["waited"].double_or(0);
            ctx.send(Json::object({{"type", "ready"}, {"model", ctx.model_id_}, {"waited", w["waited"]}}));
        } else if (w.is_object() && w["type"].is_string()) {
            ctx.send(w);
        } else {
            Json e = w.is_object() ? w : Json::object();
            e.set("type", "loading");
            ctx.send(std::move(e));
        }
    };
    auto sink = [&](const app::ProviderEvent& ev) -> bool {
        if (ctx.stopped()) return false;
        using K = app::ProviderEvent::Kind;
        switch (ev.kind) {
        case K::reasoning: {
            const std::string s = think.empty() ? std::string(detail::py_lstrip(ev.text)) : ev.text;
            if (!s.empty()) {
                if (!ttft) ttft = seconds_since(t0);
                think += s;
                ctx.send(Json::object({{"type", "thinking"}, {"text", s}}));
            }
            break;
        }
        case K::text:
            add_text(cutter ? cutter->feed(ev.text) : ev.text);
            if (cutter && cutter->hit()) {
                stopped = true;
                return false;   // a stop string: end the reply here
            }
            break;
        case K::tool_call: {
            // C++ hardening: ids must be usable and unique within the run; arguments an object within a size cap.
            std::string id = ev.call_id;
            {
                std::scoped_lock l(*ctx.shared_mu);
                if (!valid_call_id(id) || ctx.seen_ids->contains(id)) id = detail::new_call_id();
                ctx.seen_ids->insert(id);
            }
            Json args = detail::parse_arguments(ev.arguments);
            if (const std::size_t size = args.dump().size(); size > kMaxArgumentBytes)
                args = Json::object({{"_oversized", static_cast<std::int64_t>(size)}});
            Json call = Json::object({{"id", id}, {"name", std::string(cp_head(ev.call_name, 256))}, {"arguments", args}});
            calls.push_back(call);
            Json e = Json::object({{"type", "tool_call"}});
            for (const auto& [k, v] : call.members()) e.set(k, v);
            ctx.send(std::move(e));
            break;
        }
        case K::progress:
            ctx.send(Json::object({{"type", "progress"}, {"tokens", ev.tokens}, {"tps", ev.tps},
                                   {"elapsed", round_to(seconds_since(t0), 1)}, {"ttft", ttft ? Json(round_to(*ttft, 2)) : Json()}}));
            break;
        case K::done:
            stats = detail::stats_json(ev.stats);
            break;
        case K::error:
            failed = true;
            error_message = ev.text;
            return false;
        }
        return !ctx.stopped();
    };
    if (ctx.guard) {   // the model-call observer (studiotest's manager.stream wrapper): exact request, observer only
        std::scoped_lock l(ctx.guard->mu);
        try {
            ctx.guard->filter->on_generate(ctx.model_id_, messages, schemas, send_params);
        } catch (...) {
        }
    }
    svc_->models().stream(ctx.model_id_, request, so, sink, ctx.stop_token());
    if (failed) {
        record_reply(ctx, Json::object({{"error", error_message}}), step, 0);
        if (looks_like_context_overflow(error_message)) ctx.unfinished = "context";
        ctx.send(Json::object({{"type", "error"}, {"message", error_message}}));
        return std::nullopt;
    }
    if (ctx.stopped()) return std::nullopt;
    if (cutter && !stopped) {
        if (auto tail = cutter->flush(); !tail.empty()) add_text(tail);
    }
    if (stopped) {
        stats.set("finish_reason", "stop");
        if (!stats["elapsed"].truthy()) stats.set("elapsed", round_to(seconds_since(t0), 2));
    }
    stats.set("model", ctx.model_id_);
    stats.set("provider", ctx.pid());
    auto cs = ctx.context ? std::optional<std::int64_t>(*ctx.context) : svc_->models().context_size(ctx.model_id_);
    stats.set("context_size", cs ? Json(*cs) : Json());
    const std::int64_t used = stats["prompt_tokens"].int_or(0) + stats["output_tokens"].int_or(0);
    stats.set("context_used", used ? Json(used) : Json());
    ctx.used_tokens = used;
    stats.set("memory_gb", Json());
    stats.set("queue_wait", waited);
    record_reply(ctx, stats, step, calls.size());
    Json sev = Json::object({{"type", "stats"}});
    for (const auto& [k, v] : stats.members()) sev.set(k, v);
    ctx.send(std::move(sev));
    const std::string full = first_turn && ctx.prefix_mode == "continue" ? ctx.prefix.value_or("") + textv : textv;
    Json assistant = Json::object({{"role", "assistant"}, {"content", std::string(py_strip(full))}});
    if (!py_strip(think).empty()) assistant.set("reasoning_content", std::string(py_strip(think)));
    if (!calls.empty()) {
        Json tc = Json::array();
        for (const auto& c : calls)
            tc.push_back(Json::object({{"id", c["id"]}, {"type", "function"},
                                       {"function", Json::object({{"name", c["name"]}, {"arguments", c["arguments"]}})}}));
        assistant.set("tool_calls", std::move(tc));
    }
    return Generated{std::move(assistant), std::move(calls), std::move(stats)};
}

void AgentService::record_reply(RunCtx& ctx, const Json& stats, std::int64_t step, std::size_t n_calls) {
    db::NamedParams row = owner_params(ctx);
    auto add = [&](std::string k, db::Value v) { row.emplace_back(std::move(k), std::move(v)); };
    add("session_id", opt_text(ctx.session_id_));
    add("ts", detail::now());
    add("agent_id", ctx.agent_id_);
    add("agent_name", ctx.agent_name);
    add("model", ctx.model_id_);
    add("provider", ctx.pid());
    add("subagent", opt_text(ctx.subagent));
    add("step", static_cast<long long>(step));
    for (std::string_view k : {"prompt_tokens", "cached_tokens", "output_tokens", "tps", "prompt_tps", "ttft", "elapsed",
                               "context_size", "context_used", "memory_gb"})
        add(std::string(k), json_num(stats[k]));
    add("finish_reason", stats["finish_reason"].is_string() && !stats["finish_reason"].str().empty() ? db::Value(stats["finish_reason"].str()) : db::Value());
    add("tool_calls", static_cast<long long>(n_calls));
    add("error", stats["error"].is_string() ? db::Value(stats["error"].str()) : db::Value());
    add("queue_wait", json_num(stats["queue_wait"]));
    (void)svc_->db().insert("replies", row);
}

std::string AgentService::loop(RunCtx& ctx, Json& messages, const Specs& tools) {
    std::string final;
    int length_continues = 0;
    const std::int64_t max_out = ctx.params["max_tokens"].int_or(0);
    const std::string limit_text = max_out > 0 ? std::format("{} tokens", max_out) : std::string("the model's maximum");
    std::string carried;   // text of replies cut off by the output limit, continued in the next step
    std::string last_sig;
    int repeats = 0;
    // A parallel subagent stays inside its part of the context pool: what a step may write, how long a tool result may
    // be, and when it has to report. What was added since the last reply is estimated at 3 bytes a token.
    std::size_t counted = 0;            // messages that ctx.used_tokens covers
    const std::int64_t reserve = ctx.token_limit / 8;
    const auto in_use = [&]() -> std::int64_t {
        std::size_t bytes = 0;
        for (std::size_t i = counted; i < messages.size(); ++i) bytes += messages[i].dump().size();
        if (counted == 0) {
            for (const auto& [n, s] : tools) bytes += s.schema.dump().size();
        }
        return (counted == 0 ? 0 : ctx.used_tokens) + static_cast<std::int64_t>(bytes / 3);
    };
    for (std::int64_t step = 0;; ++step) {
        if (step >= ctx.max_steps) {
            ctx.unfinished = "steps";
            ctx.send(Json::object({{"type", "notice"}, {"message", std::format("Stopped after {} steps (raise the step limit in Settings).", ctx.max_steps)}}));
            break;
        }
        if (ctx.stopped()) return final;
        if (step) {
            auto t = ensure_model(ctx, ctx.model_id_);
            if (!t) {
                ctx.send(Json::object({{"type", "error"}, {"message", t.error().message}}));
                return final;
            }
        }
        const bool first_turn = step == 0 && !ctx.prefix_mode.empty() && ctx.depth_ == 0;
        const std::size_t base_len = messages.size();
        const Json system0 = messages.size() > 0 ? messages[0] : Json();
        std::optional<Json> limited;    // the parameters, with what is left as the output limit
        bool last = false;
        if (ctx.token_limit > 0) {
            const std::int64_t left = ctx.token_limit - in_use();
            last = step > 0 && left <= reserve;
            if (last) messages.push_back(Json::object({{"role", "user"}, {"content", std::string(kReportNow)}}));
            limited = ctx.params;
            const std::int64_t room = std::max<std::int64_t>(left - 128, 512);
            limited->set("max_tokens", max_out > 0 ? std::min(max_out, room) : room);
        }
        auto got = generate(ctx, messages, last ? Specs{} : tools, step, {}, limited ? &*limited : nullptr);
        if (!got) return final;
        auto& [assistant, calls, stats] = *got;
        if (first_turn) {
            // _settle_prefix
            const bool fallback = ctx.params.erase("_fallback");
            ctx.params.erase("continue_final");
            auto* items = messages.mutable_items();
            if (ctx.prefix_mode == "continue") {
                if (fallback && !items->empty() && items->back()["role"] == Json("user")) items->pop_back();
                if (!items->empty() && items->back()["role"] == Json("assistant")) items->pop_back();
            } else if (!fallback && !items->empty() && items->back()["role"] == Json("assistant")) {
                items->pop_back();
            } else if (fallback && system0.is_object() && !items->empty() && (*items)[0]["role"] == Json("system")) {
                const std::string c = (*items)[0]["content"].str();
                if (system0["content"].truthy() && ctx.prefix && c.find(*ctx.prefix) != std::string::npos && system0 != (*items)[0])
                    (*items)[0].set("content", c.substr(0, c.find("\n\n# Reply already begun")));
            }
            (void)base_len;
        }
        messages.push_back(assistant);
        counted = ctx.used_tokens > 0 ? messages.size() : 0;
        if (last) {
            const std::string report(assistant["content"].string_or(""));
            return report.empty() ? final : carried + report;
        }
        const bool cut = stats["finish_reason"] == Json("length");
        const std::string said(assistant["content"].string_or(""));
        if (cut && calls.empty()) {
            // The reply reached the output limit (max_tokens) before the model finished: measured 2026-12-10 with
            // reasoning "max", 8,192 tokens of thinking and no answer at all, and the turn simply ended. Continue,
            // at most kMaxLengthContinues times a turn: "finish what you were writing" when text was written, or
            // "think less and answer" when the limit was spent thinking.
            carried += said;
            final = carried;
            if (length_continues >= kMaxLengthContinues) {
                ctx.unfinished = "length";
                ctx.send(Json::object({{"type", "notice"}, {"message", std::format(
                    "Stopped: the reply kept reaching the output limit ({}). Raise \"Max output tokens\" in "
                    "Settings > Generation or lower the reasoning effort, then say \"continue\".", limit_text)}}));
                return final;
            }
            ++length_continues;
            ctx.send(Json::object({{"type", "notice"}, {"message", std::format(
                "The reply reached the output limit ({}){}; continuing automatically.", limit_text,
                said.empty() ? " while the model was still thinking" : "")}}));
            messages.push_back(Json::object({{"role", "user"}, {"content", said.empty() ? std::string(kContinueAfterThinking)
                                                                                        : std::string(kContinueAfterText)}}));
            continue;
        }
        if (!said.empty() || !carried.empty()) final = carried + said;   // a reply continued after a cut-off is one text
        carried.clear();
        if (calls.empty()) break;
        if (cut)
            ctx.send(Json::object({{"type", "notice"}, {"message", "Output hit the max-token limit; tool calls may be incomplete."}}));
        Json sig_list = Json::array();
        for (const auto& c : calls) sig_list.push_back(Json(Json::Array{c["name"], c["arguments"]}));
        const std::string sig = detail::sorted_dump(sig_list);
        repeats = sig == last_sig ? repeats + 1 : 0;
        last_sig = sig;
        if (repeats >= 4) {
            for (const auto& call : calls)
                ctx.send(Json::object({{"type", "tool_result"}, {"id", call["id"]}, {"name", call["name"]},
                                       {"content", "Stopped: this exact call was repeated several times without progress."}, {"is_error", true}}));
            ctx.send(Json::object({{"type", "notice"}, {"message", "Stopped because the model kept repeating the same tool call."}}));
            return final;
        }
        const auto finish = [&](const Json& call, CallResult r) {
            if (ctx.token_limit > 0) {
                const std::int64_t bytes = std::max<std::int64_t>((ctx.token_limit - reserve - in_use()) * 3, 1500);
                if (std::cmp_greater(r.text.size(), bytes)) {
                    const std::size_t chars = detail::cp_len(r.text);
                    const std::size_t keep = chars * static_cast<std::size_t>(bytes) / r.text.size();
                    r.text = std::string(cp_head(r.text, keep)) + std::format("\n[truncated {} characters: little context is left]", chars - keep);
                }
            }
            Json ev = Json::object({{"type", "tool_result"}, {"id", call["id"]}, {"name", call["name"]}, {"content", r.text},
                                    {"is_error", r.is_error}});
            if (r.meta.truthy()) ev.set("meta", r.meta);
            ctx.send(std::move(ev));
            messages.push_back(Json::object({{"role", "tool"}, {"tool_call_id", call["id"]}, {"content", r.text}}));
        };
        // Several subagents asked for in one reply run at the same time. Not in a guarded run: the guard screens one
        // stream of events.
        const bool can_share = ctx.depth_ == 0 && !ctx.guard && repeats < 2 &&
                               std::ranges::any_of(tools, [](const auto& t) { return t.first == "delegate" && t.second.kind == "internal"; });
        std::size_t index = 0;
        for (std::size_t at = 0; at < calls.size(); ++at) {
            const Json& call = calls[at];
            if (ctx.stopped()) return final;
            if (can_share) {
                std::size_t end = at;
                while (end < std::min(calls.size(), kMaxCallsPerTurn) && calls[end]["name"] == Json("delegate")) ++end;
                if (end > at + 1) {
                    // Not subspan(): with C++26's span(initializer_list) its {pointer, count} becomes a list of two Json.
                    const std::span<const Json> group(calls.data() + at, end - at);
                    if (!run_delegates(ctx, group, tools, finish)) return final;
                    index += end - at;
                    at = end - 1;
                    continue;
                }
            }
            CallResult r;
            if (++index > kMaxCallsPerTurn) {
                r = {std::format("Refused: more than {} tool calls in one reply.", kMaxCallsPerTurn), true, Json()};
            } else if (repeats >= 2) {
                r = {"You already made this exact call and got its result above. Do not repeat it: use the result, try something "
                     "different, or answer the user.", true, Json()};
            } else {
                r = run_call(ctx, call, tools);
            }
            if (ctx.stopped()) return final;
            finish(call, std::move(r));
        }
    }
    return final;
}

// ------------------------------------------------------------------------------------------------- tool calls

void AgentService::audit(RunCtx& ctx, std::string_view name, std::string_view source, const Json& args, std::string_view decision,
                         std::string_view how, bool ok, double duration, std::size_t size) {
    {
        svc_->audit().write(app::AuditEntry{"audit_log", Json::object({{"ts", detail::now()}, {"user_id", ctx.user_.empty() ? std::string("owner") : ctx.user_},
                               {"session_id", ctx.session_id_.empty() ? Json() : Json(ctx.session_id_)},
                               {"agent_id", ctx.agent_id_}, {"tool", std::string(name)}, {"source", std::string(source)},
                               {"arguments", summarize_args(args)}, {"decision", std::string(decision)}, {"how", std::string(how)},
                               {"ok", ok ? 1 : 0}, {"duration", round_to(duration, 3)}, {"result_size", size}, {"cwd", ctx.cwd_}})});
    }
}

std::string AgentService::ask(RunCtx& ctx, const Json& call, const Json& suggestions) {
    Json rules_offered = Json::array();
    for (const auto& s : suggestions.items()) rules_offered.push_back(s["rule"]);
    const std::string id(call["id"].string_or(""));
    ApprovalBroker::Ticket t{id, ctx.user_, ctx.run_token, args_digest(call["arguments"]), rules_offered};
    if (!broker_.open(std::move(t))) return "deny";   // another run waits on this id, or too many waiting: fail closed
    Json card = Json::object({{"type", "permission"}, {"id", id}, {"name", call["name"]}, {"arguments", call["arguments"]},
                              {"suggest", suggestions}});
    // Extra card fields of self-asking tools (mcpx / selftools): "always" is not remembered for them; a summary line.
    if (call.contains("every_time")) card.set("every_time", call["every_time"].truthy());
    if (call["summary"].is_string()) card.set("summary", std::string(cp_head(call["summary"].str(), kMaxCardSummaryChars)));
    if (!ctx.send(std::move(card))) {
        (void)broker_.wait(id, ctx.run_token, ctx.stop_token(), std::chrono::milliseconds(0));
        return "deny";
    }
    // The model may be unloaded if the answer takes a while (hold paused; resumed and touched afterwards).
    if (ctx.hold_) ctx.hold_->pause(true);
    std::string how = broker_.wait(id, ctx.run_token, ctx.stop_token(), kApprovalTimeout);
    if (ctx.hold_) ctx.hold_->pause(false);
    return how;
}

std::pair<std::string, std::string> AgentService::approve(RunCtx& ctx, const Json& call, const Spec& spec, bool every_time) {
    const std::string name(call["name"].string_or(""));
    const Json args = call["arguments"].is_object() ? call["arguments"] : Json::object();
    PermissionRules* r = rules();
    const std::string effect = r != nullptr ? r->evaluate(ctx.user_, name, args, ctx.cwd_) : std::string();
    std::string decision, how;
    if (effect == "deny") {
        decision = "deny", how = "deny_rule";
    } else if (ctx.mode_ == "auto") {
        decision = "allow", how = "auto";
    } else if (!spec.needs_approval) {
        return {"allow", "not_required"};
    } else if ([&] { std::scoped_lock l(*ctx.shared_mu); return ctx.auto_allow->contains(name); }()) {
        decision = "allow", how = "preapproved";
    } else if (!ctx.policy_json.is_null() && ctx.policy_.no_approval) {
        // A published / unattended run has nobody to ask: only tools an admin enabled for it run.
        bool ok = false;
        for (const auto& p : ctx.policy_json["preapproved"].items()) ok = ok || (p.is_string() && p.str() == name);
        decision = ok ? "allow" : "deny";
        how = ok ? "preapproved" : "deny";
    } else if (effect == "allow") {
        decision = "allow", how = "rule";
    } else {
        const Json suggest = r != nullptr ? r->suggestions(name, args, ctx.cwd_) : Json::array();
        const std::string digest = args_digest(call["arguments"]);
        Json card = call;
        if (every_time) card.set("every_time", true);
        how = ask(ctx, card, suggest);
        // The answer is bound to these exact arguments (the call object is immutable while it waits).
        if (args_digest(call["arguments"]) != digest) how = "deny";
        if (how == "always" && !every_time) {
            {
                std::scoped_lock l(*ctx.shared_mu);
                ctx.auto_allow->insert(name);
            }
            (void)ctx.emit_plain(Json::object({{"type", "auto_allow"}, {"name", name}}));
        }
        decision = how == "deny" ? "deny" : "allow";
        if (how == "rule") how = "rule_added";
    }
    if (spec.needs_approval || how == "deny_rule") {
        db::NamedParams row = owner_params(ctx);
        row.emplace_back("session_id", opt_text(ctx.session_id_));
        row.emplace_back("ts", detail::now());
        row.emplace_back("agent_id", ctx.agent_id_);
        row.emplace_back("model", ctx.model_id_);
        row.emplace_back("tool", name);
        row.emplace_back("decision", how);
        row.emplace_back("mode", ctx.mode_);
        (void)svc_->db().insert("approvals", row);
    }
    return {decision, how};
}

ToolEnv AgentService::tool_env(RunCtx& ctx) const {
    ToolEnv env;
    env.cwd = ctx.cwd_;
    env.data_dir = svc_->paths().data;
    env.db = &svc_->db();
    env.session_id = ctx.session_id_;
    env.user = ctx.user_;
    env.ssrf_guard = !ctx.policy_json.is_null() && ctx.policy_.ssrf_guard;
    env.stop = ctx.stop_token();
    env.sandbox_dir = svc_->paths().runtime;
    if (PermissionRules* r = rules()) {
        const std::string user = ctx.user_;
        env.command_verdict = [r, user](std::string_view cmd) { return r->command_verdict(user, cmd); };
    }
    if (auto net = svc_->find<ToolNetwork>()) {
        env.resolver = net->resolver;
        env.net_test = net->test;
        if (!net->search_url.empty()) env.search_url = net->search_url;
    }
    return env;
}

AgentService::CallResult AgentService::run_call(RunCtx& ctx, const Json& call, const Specs& tools, const SubagentPlan* plan) {
    const std::string name(call["name"].string_or(""));
    const Json args = call["arguments"].is_object() ? call["arguments"] : Json::object();
    const Spec* spec = nullptr;
    for (const auto& [n, s] : tools) {
        if (n == name) spec = &s;
    }
    if (spec == nullptr || (offline() && offline_blocked(name, spec))) {
        std::string msg, how;
        if (offline() && offline_blocked(name, spec)) {
            msg = "'" + name + "' is turned off: Astrala is in offline mode (no web search, web fetch or remote MCP tools).";
            how = "offline";
        } else if (ctx.mode_ == "plan" && (builtin(name) != nullptr || name.starts_with("mcp__"))) {
            msg = "'" + name + "' is not available in Plan mode (read-only). Describe the change in your plan instead.";
            how = "plan";
        } else {
            std::string avail;
            for (const auto& [n, s] : tools) avail += (avail.empty() ? "" : ", ") + n;
            msg = "Unknown tool: " + name + ". Available: " + (avail.empty() ? std::string("none") : avail);
            how = "unavailable";
        }
        audit(ctx, name, spec != nullptr ? spec->source : "", args, "deny", how, false);
        return {msg, true, Json()};
    }
    if (args.contains("_oversized")) {
        audit(ctx, name, spec->source, Json::object(), "deny", "invalid", false);
        return {std::format("The tool arguments are too large ({} bytes). Send smaller arguments.", args["_oversized"].int_or(0)), true, Json()};
    }
    auto [decision, how] = approve(ctx, call, *spec);
    if (ctx.stopped()) return {"The run was stopped.", true, Json()};
    if (decision == "deny") {
        audit(ctx, name, spec->source, args, "deny", how, false);
        if (how == "deny_rule")
            return {"Refused by a permission rule: '" + name + "' with these arguments is denied in this workspace. "
                    "Do not retry it or work around it; tell the user what you wanted to do.", true, Json()};
        return {"The user declined this tool call. Do not retry it; ask what they would like instead.", true, Json()};
    }
    for (const auto& hook : hooks().pre_tool) {
        if (auto reason = hook(ctx, name, args); reason && !reason->empty()) {
            audit(ctx, name, spec->source, args, "deny", "hook", false);
            return {"Blocked by a hook: " + *reason + "\nDo not retry it or work around it; tell the user.", true, Json()};
        }
    }
    ctx.send(Json::object({{"type", "tool_running"}, {"id", call["id"]}}));
    const auto t0 = std::chrono::steady_clock::now();
    CallResult out;
    if (spec->kind == "builtin") {
        auto r = run_builtin(name, args, tool_env(ctx));
        if (r) out = {r->text, r->is_error, r->meta};
        else out = {r.error().message, true, Json()};
    } else if (spec->kind == "mcp") {
        // As Python: only built-in tools are checked here; MCP, custom and package tools get the arguments object
        // as the model sent it (missing, extra or wrongly typed keys included) and validate their own input.
        auto r = svc_->mcp().call(name, args, ctx);
        if (r) {
            out = {r->text, r->is_error, Json()};
            const std::size_t n = detail::cp_len(out.text);
            if (n > kMaxResultChars)
                out.text = std::string(cp_head(out.text, kMaxResultChars)) + std::format("\n[truncated {} characters]", n - kMaxResultChars);
        } else {
            out = {"Error: " + r.error().message, true, Json()};
        }
    } else if (spec->kind == "custom") {
        auto runner = svc_->find<CustomToolRunner>();
        std::shared_ptr<CustomToolRunner> fallback;
        if (!runner) runner = fallback = helper_tool_runner(*svc_);
        const Json res = runner->run(spec->custom["code"].string_or(""), args,
                                     spec->custom["timeout"].truthy() ? spec->custom["timeout"].double_or(30) : 30.0, ctx.cwd_,
                                     ctx.stop_token());
        auto [t, e] = custom_tool_result_text(res);
        out = {t, e, Json()};
    } else if (spec->kind == "extra") {
        // The handler may ask on this call's card and start nested runs under it (RunBridge, run_seams.hpp).
        struct CallScope {
            RunCtx& c;
            std::string id;
            bool pkg;
            const Specs* tools;
            CallScope(RunCtx& ctx_, std::string call_id, const Specs* t) : c(ctx_), id(std::move(c.current_call)), pkg(c.in_package_call), tools(c.tools_now) {
                c.current_call = std::move(call_id);
                c.in_package_call = true;
                c.tools_now = t;
            }
            CallScope(const CallScope&) = delete;
            CallScope& operator=(const CallScope&) = delete;
            ~CallScope() {
                c.current_call = std::move(id);
                c.in_package_call = pkg;
                c.tools_now = tools;
            }
        } scope(ctx, std::string(call["id"].string_or("")), &tools);
        auto r = spec->extra->handler(args, ctx);
        if (r) out = {std::string(cp_head(r->text, kMaxResultChars)), r->is_error, r->meta};
        else out = {(r.error().code == "invalid" ? "ValueError: " : "Error: ") + r.error().message, true, Json()};
    } else if (name == "todo_write") {
        out = {todo(ctx, args), false, Json()};
    } else if (name == "knowledge_search") {
        out = {knowledge_tool(ctx, args), false, Json()};
    } else if (name == "delegate") {
        out = delegate(ctx, call, args, plan);
    } else {
        out = {"Unknown tool: " + name, true, Json()};
    }
    if (ctx.stopped()) return out;
    const double duration = seconds_since(t0);
    db::NamedParams row = owner_params(ctx);
    row.emplace_back("session_id", opt_text(ctx.session_id_));
    row.emplace_back("ts", detail::now());
    row.emplace_back("agent_id", ctx.agent_id_);
    row.emplace_back("model", ctx.model_id_);
    row.emplace_back("name", name);
    row.emplace_back("source", spec->source);
    row.emplace_back("ok", out.is_error ? 0 : 1);
    row.emplace_back("duration", round_to(duration, 3));
    row.emplace_back("subagent", opt_text(ctx.subagent));
    (void)svc_->db().insert("tool_events", row);
    audit(ctx, name, spec->source, args, "allow", how, !out.is_error, duration, detail::cp_len(out.text));
    for (const auto& hook : hooks().post_tool) {
        if (auto replaced = hook(ctx, name, args, app::ToolResult{out.text, out.meta, out.is_error})) out.text = *replaced;
    }
    return out;
}

std::string AgentService::todo(RunCtx& ctx, const Json& args) {
    Json todos = Json::array();
    for (const auto& t : args["todos"].items()) {
        if (todos.size() >= kMaxTodos) break;
        if (!t.is_object() || py_strip(py_str(t["content"].truthy() ? t["content"] : Json(""))).empty()) continue;
        const std::string st(t["status"].string_or(""));
        todos.push_back(Json::object({{"content", std::string(cp_head(py_strip(py_str(t["content"])), kMaxTodoChars))},
                                      {"status", (st == "pending" || st == "in_progress" || st == "completed") ? st : std::string("pending")}}));
    }
    {
        std::scoped_lock l(*ctx.shared_mu);
        *ctx.todos = todos;
    }
    (void)ctx.emit_plain(Json::object({{"type", "todos"}, {"todos", todos}}));
    std::size_t done = 0;
    for (const auto& t : todos.items()) done += t["status"] == Json("completed") ? 1 : 0;
    return todos.size() > 0 ? std::format("Todo list updated: {} of {} completed.", done, todos.size()) : "Todo list cleared.";
}

std::string AgentService::knowledge_tool(RunCtx& ctx, const Json& args) {
    Json results = retrieve(ctx, py_str(args["query"].truthy() ? args["query"] : Json("")));
    if (results.size() == 0) return "No relevant excerpts were found in the knowledge base.";
    const auto offset = static_cast<std::int64_t>(ctx.add_sources(results));
    Json pub = public_sources(results);
    for (auto& p : *pub.mutable_items()) p.set("n", p["n"].int_or(0) + offset);
    ctx.send(Json::object({{"type", "sources"}, {"sources", pub}}));
    std::string textv = format_context(results);
    if (offset) {
        static const auto rx = textlib::Regex::compile(R"(^\[(\d+)\])", {textlib::kMultiline});
        textv = rx->sub([&](const textlib::Match& m) {
            return std::format("[{}]", text::parse_int<std::int64_t>(m.group(1).value_or("0")).value_or(0) + offset);
        }, textv).value_or(textv);
    }
    return textv + "\n\nCite the excerpts you use as [n].";
}

std::string AgentService::subagent_model(const RunCtx& ctx, const Json& sub) const {
    if (!sub["model"].truthy()) return ctx.model_id_;
    const std::string id = svc_->models().resolve(py_str(sub["model"]));
    return id.empty() ? py_str(sub["model"]) : id;
}

std::unique_ptr<PoolLedger::Share> AgentService::reserve_subagents(RunCtx& ctx, const std::string& model, int want, const Json& first_call) {
    const auto serial = [] { return std::make_unique<PoolLedger::Share>(); };
    const auto limits = subagent_limits(ctx.settings_);
    const auto sep = model.find("::");
    if (limits.parallel == 1 || want < 2 || sep == std::string::npos) return serial();
    const auto provider = svc_->models().provider(model.substr(0, sep));
    if (!provider) return serial();
    const std::string name = model.substr(sep + 2);
    const auto most = concurrency_limits(*svc_);
    if (most.per_user > 0) want = std::min(want, most.per_user);
    const bool same = model == ctx.model_id_;
    auto pool = provider->context_pool(name);
    if (!pool && provider->managed() && !same) {
        // Another local model: load it first (the notices go to the first card), then its pool is known.
        app::StreamOptions so;
        so.user = ctx.user_;
        so.on_wait = [&](const Json& w) {
            Json e = w.is_object() ? w : Json::object();
            if (!e["type"].is_string()) e.set("type", "loading");
            e.set("parent", first_call["id"]);
            ctx.send(std::move(e));
        };
        if (auto lease = svc_->models().acquire(model, so, ctx.stop_token())) pool = provider->context_pool(name);
    }
    const int local = provider->concurrency(name).value_or(most.local);
    if (pool) {
        // Beside the group, `local - 1` ordinary requests of others may run: their context stays out of the plan.
        const std::int64_t others = pool->shared ? std::max(0, local - 1) * pool->per_conversation : 0;
        if (!pool->shared) want = std::min(want, local);
        return pools_.reserve(model, *pool, (same ? ctx.used_tokens : 0) + others, limits, want);
    }
    if (provider->managed()) return serial();
    // Ollama, a cloud provider, ...: its own limit decides, and it manages its own memory.
    SubagentPlan plan;
    plan.count = std::max(1, std::min({want, limits.most(), provider->concurrency(name).value_or(most.remote)}));
    return std::make_unique<PoolLedger::Share>(nullptr, std::string(), plan);
}

bool AgentService::run_delegates(RunCtx& ctx, std::span<const Json> calls, const Specs& tools,
                                 const std::function<void(const Json& call, CallResult result)>& finish) {
    // The calls on one model run together; other models follow, so that two local models never take turns in memory.
    const Json subs = subagents_for(ctx);
    std::vector<std::pair<std::string, std::vector<std::size_t>>> groups;
    for (std::size_t i = 0; i < calls.size(); ++i) {
        const Json& agent = calls[i]["arguments"]["agent"];
        const std::string wanted(py_strip(py_str(agent.truthy() ? agent : Json(""))));
        std::string model;   // "" = no such subagent: delegate() says so
        for (const auto& s : subs.items()) {
            if (py_str(s["name"]) == wanted) model = subagent_model(ctx, s);
        }
        auto it = std::ranges::find_if(groups, [&](const auto& g) { return g.first == model; });
        if (it == groups.end()) it = groups.insert(groups.end(), {model, {}});
        it->second.push_back(i);
    }
    // The subagents send events at the same time: one at a time leaves the run.
    struct Serial {
        RunCtx& c;
        std::function<bool(app::Event)> inner;
        std::mutex mu;
        explicit Serial(RunCtx& run) : c(run), inner(run.emit_raw) {
            c.emit_raw = [this](app::Event ev) {
                std::scoped_lock l(mu);
                return inner(std::move(ev));
            };
        }
        Serial(const Serial&) = delete;
        Serial& operator=(const Serial&) = delete;
        ~Serial() { c.emit_raw = std::move(inner); }
    } serial(ctx);

    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::optional<CallResult>> results(calls.size());   // guarded by mu
    std::size_t sent = 0;
    // Hands on every result whose turn has come (`finish` runs without mu, on this thread only).
    const auto flush = [&] {
        while (sent < calls.size()) {
            std::optional<CallResult> r;
            {
                std::scoped_lock l(mu);
                r.swap(results[sent]);
            }
            if (!r) return;
            finish(calls[sent++], std::move(*r));
        }
    };
    for (const auto& group : groups) {
        const std::string& model = group.first;
        const std::vector<std::size_t>& members = group.second;
        if (ctx.stopped()) return false;
        const auto share = reserve_subagents(ctx, model, static_cast<int>(members.size()), calls[members.front()]);
        const SubagentPlan plan = share->plan();
        std::size_t next = 0, done = 0;   // guarded by mu
        const auto work = [&] {
            for (;;) {
                std::size_t i = 0;
                {
                    std::scoped_lock l(mu);
                    if (next == members.size() || ctx.stopped()) return;
                    i = members[next++];
                }
                CallResult r;
                try {
                    r = run_call(ctx, calls[i], tools, &plan);
                } catch (const std::exception& e) {
                    r = {std::string("The subagent failed: ") + e.what(), true, Json()};
                } catch (...) {
                    r = {"The subagent failed.", true, Json()};
                }
                {
                    std::scoped_lock l(mu);
                    results[i] = std::move(r);
                    ++done;
                }
                cv.notify_all();
            }
        };
        std::vector<std::jthread> threads;
        for (int t = 0; t < plan.count; ++t) threads.emplace_back(work);
        for (std::size_t seen = 0; seen < members.size() && !ctx.stopped();) {
            {
                std::unique_lock l(mu);
                cv.wait_for(l, std::chrono::milliseconds(200), [&] { return done > seen; });
                seen = done;
            }
            if (!ctx.stopped()) flush();
        }
        threads.clear();   // joined before the reserved context is given back
    }
    if (ctx.stopped()) return false;
    flush();
    return true;
}

AgentService::CallResult AgentService::delegate(RunCtx& ctx, const Json& call, const Json& args, const SubagentPlan* plan) {
    const Json subs = subagents_for(ctx);
    const std::string wanted(py_strip(py_str(args["agent"].truthy() ? args["agent"] : Json(""))));
    const Json* sub = nullptr;
    std::string names;
    for (const auto& s : subs.items()) {
        names += (names.empty() ? "" : ", ") + py_str(s["name"]);
        if (py_str(s["name"]) == wanted) sub = &s;
    }
    const std::string task(py_strip(py_str(args["task"].truthy() ? args["task"] : Json(""))));
    if (sub == nullptr) return {"No subagent named '" + py_str(args["agent"]) + "'. Available: " + (names.empty() ? "none" : names) + ".", true, Json()};
    if (task.empty()) return {"The task for the subagent is empty.", true, Json()};
    const std::string model_id = subagent_model(ctx, *sub);
    RunCtx sc;
    if (plan != nullptr) {
        sc.token_limit = plan->tokens;
        sc.shared_context = plan->shared;
    }
    sc.owner_svc = this;
    sc.emit_raw = ctx.emit_raw;
    sc.guard = ctx.guard;
    sc.chain = ctx.chain;
    sc.tool_ceiling = ctx.tool_ceiling;
    sc.stop_src = ctx.stop_src;
    sc.session_id_ = ctx.session_id_;
    sc.agent_ = ctx.agent_;
    sc.agent_id_ = ctx.agent_id_;
    sc.agent_name = ctx.agent_name;
    sc.settings_ = ctx.settings_;
    sc.mode_ = ctx.mode_;                       // never more than the parent: same mode, same policy
    sc.auto_allow = ctx.auto_allow;
    sc.cwd_ = ctx.cwd_;
    sc.model_id_ = model_id;
    for (const auto& [k, v] : ctx.params.members()) {
        if (!k.starts_with("_") && std::ranges::find(kOptionParams, k) == std::end(kOptionParams)) sc.params.set(k, v);
    }
    sc.max_steps = std::min<std::int64_t>(ctx.max_steps, kSubagentMaxSteps);
    sc.todos = ctx.todos;
    sc.depth_ = ctx.depth_ + 1;
    sc.parent_ = call["id"].string_or("").data();
    sc.subagent = py_str((*sub)["name"]);
    sc.user_ = ctx.user_;
    sc.principal_ = ctx.principal_;
    sc.channel_ = ctx.channel_;
    sc.context = model_id == ctx.model_id_ ? ctx.context : std::nullopt;
    sc.policy_json = ctx.policy_json;
    sc.policy_ = ctx.policy_;
    sc.run_token = ctx.run_token;
    sc.seen_ids = ctx.seen_ids;
    sc.shared_mu = ctx.shared_mu;
    Specs tools = build_tools(sc, &(*sub)["tools"]);
    std::erase_if(tools, [](const auto& p) { return p.first == "delegate"; });
    std::string system(py_strip((*sub)["system_prompt"].string_or("")));
    if (system.empty()) system = "You are a focused assistant. Complete the task and report back.";
    system += "\n\n# Environment\n- Working directory: " + ctx.cwd_ + "\n- Platform: macOS on Apple Silicon\n- Date: " + today_iso();
    if (ctx.mode_ == "plan") system += kPlanNotice;
    Json tool_names = Json::array();
    for (const auto& [n, s] : tools) tool_names.push_back(n);
    sc.send(Json::object({{"type", "subagent_start"}, {"name", (*sub)["name"]}, {"model", model_id}, {"tools", tool_names}}));
    auto t = ensure_model(sc, model_id);
    if (!t) return {"The subagent's model could not be loaded: " + t.error().message, true, Json()};
    sc.model_id_ = *t;
    Json messages = Json(Json::Array{Json::object({{"role", "system"}, {"content", system}}), Json::object({{"role", "user"}, {"content", task}})});
    const std::string final = loop(sc, messages, tools);
    sc.hold_.reset();   // manager.unhold(sub_ctx.hold)
    sc.send(Json::object({{"type", "subagent_end"}, {"name", (*sub)["name"]}}));
    return {final.empty() ? std::string("[The subagent finished without a written report.]") : final, false, Json()};
}

void AgentService::run_script(RunCtx& ctx, const Json& topic, const Json& state, const std::string& user_text) {
    Json vars = state["vars"].is_object() ? state["vars"] : Json::object();
    std::int64_t start = state["step"].truthy() ? detail::py_int(state["step"]).value_or(0) : 0;
    if (state.truthy() && state["awaiting"].truthy()) vars.set(py_str(state["awaiting"]), user_text);
    else vars.set("input", user_text);
    if (!vars.contains("last")) vars.set("last", "");
    const Json& steps = topic["steps"];
    const Specs tools = build_tools(ctx);
    const std::string label = py_str(topic["name"]);
    for (std::int64_t i = std::max<std::int64_t>(start, 0); std::cmp_less(i, steps.size()); ++i) {
        if (ctx.stopped()) return;
        const Json& step = steps[static_cast<std::size_t>(i)];
        const std::string kind(step["type"].string_or(""));
        if (kind == "say" || kind == "ask") {
            ctx.send(Json::object({{"type", "assistant_start"}, {"topic", label}}));
            ctx.send(Json::object({{"type", "text"}, {"text", render_template(step["text"].string_or(""), vars)}}));
            if (kind == "ask") {
                ctx.send(Json::object({{"type", "topic_state"},
                                       {"state", Json::object({{"topic", topic["id"]}, {"step", i + 1}, {"vars", vars},
                                                               {"awaiting", step["var"].truthy() ? step["var"] : Json("answer")}})}}));
                return;
            }
        } else if (kind == "tool") {
            const std::string name(step["tool"].string_or(""));
            Json call = Json::object({{"id", "call_" + ids::uuid4_hex().substr(0, 12)}, {"name", name},
                                      {"arguments", render_args(step["args"].is_object() ? step["args"] : Json::object(), vars)}});
            ctx.send(Json::object({{"type", "assistant_start"}, {"topic", label}}));
            Json ev = Json::object({{"type", "tool_call"}});
            for (const auto& [k, v] : call.members()) ev.set(k, v);
            ctx.send(std::move(ev));
            CallResult r = run_call(ctx, call, tools);
            Json res = Json::object({{"type", "tool_result"}, {"id", call["id"]}, {"name", name}, {"content", r.text}, {"is_error", r.is_error}});
            if (r.meta.truthy()) res.set("meta", r.meta);
            ctx.send(std::move(res));
            vars.set("last", r.text);
            if (step["var"].truthy()) vars.set(py_str(step["var"]), r.text);
        } else if (kind == "model") {
            std::string system(py_strip(ctx.agent_["instructions"].truthy() ? ctx.agent_["instructions"].string_or("")
                                                                             : ctx.settings_["system_prompt"].string_or("")));
            const std::string prompt = render_template(step["text"].truthy() ? step["text"].string_or("") : "{{input}}", vars);
            Json msgs = Json::array();
            if (!system.empty()) msgs.push_back(Json::object({{"role", "system"}, {"content", system}}));
            msgs.push_back(Json::object({{"role", "user"}, {"content", prompt}}));
            auto got = generate(ctx, msgs, {}, i, label);
            if (!got) break;
            vars.set("last", got->assistant["content"]);
            if (step["var"].truthy()) vars.set(py_str(step["var"]), got->assistant["content"]);
        }
    }
    ctx.send(Json::object({{"type", "topic_state"}, {"state", Json()}}));
}

Status AgentService::compact(const Json& req, const app::EmitFn& emit, std::stop_token stop) {
    if (auto st = before_start(req); !st) return st;
    // As Python, no input check for compaction; the emit filter and the model-call observer apply.
    auto guard = begin_guard(req);
    if (!guard) {
        send_refusal(emit, std::string(kGuardRefusedText));
        return {};
    }
    auto ctx = context(req, *guard ? guarded_emit(*guard, emit) : emit, stop);
    ctx->guard = *guard;
    std::stop_callback link(stop, [src = ctx->stop_src] { src->request_stop(); });
    auto t = ensure_model(*ctx, ctx->model_id_);
    if (!t) {
        (void)ctx->emit_raw(Json::object({{"type", "error"}, {"message", t.error().message}}));
        if (*guard) guard_finish(**guard, emit);
        (void)emit(Json::object({{"type", "done"}}));
        return {};
    }
    ctx->model_id_ = *t;
    const Json msgs = req["messages"].is_array() ? req["messages"] : Json::array();
    Json history = msgs;
    std::string summary;
    for (std::size_t i = msgs.size(); i-- > 0;) {
        if (msgs[i]["role"] == Json("summary")) {
            Json rest = Json::array();
            for (std::size_t k = i + 1; k < msgs.size(); ++k) rest.push_back(msgs[k]);
            history = std::move(rest);
            summary = msgs[i]["content"].truthy() ? py_str(msgs[i]["content"]) : std::string();
            break;
        }
    }
    ctx->settings_.set("tools_enabled", false);
    std::string system = "You compress conversations into faithful working summaries.";
    if (!summary.empty()) system += "\n\n# Summary of the earlier conversation\n" + summary;
    auto [messages, info] = build_messages(history, system, *ctx, false, false);
    std::string flat;
    for (std::size_t i = 1; i < messages.size(); ++i) {
        const Json& m = messages[i];
        std::string part;
        if (m["role"] == Json("tool")) {
            part = "[tool result]\n" + std::string(cp_head(m["content"].string_or(""), 2000));
        } else if (m["role"] == Json("assistant")) {
            std::string calls;
            for (const auto& c : m["tool_calls"].items()) calls += "\n[called " + py_str(c["function"]["name"]) + "]";
            part = "Assistant: " + std::string(m["content"].string_or("")) + calls;
        } else {
            part = "User: " + std::string(m["content"].string_or(""));
        }
        flat += (flat.empty() ? "" : "\n\n") + part;
    }
    const std::string prompt = "Conversation:\n\n" + flat + "\n\n---\n" + std::string(kCompactPrompt);
    ctx->subagent = "compact";
    Json params = ctx->params;
    params.set("reasoning", "off");
    std::int64_t mt = 2048;
    if (params["max_tokens"].truthy()) mt = detail::py_int(params["max_tokens"]).value_or(2048);
    params.set("max_tokens", std::min<std::int64_t>(mt, 2048));
    Json two = Json(Json::Array{messages[0], Json::object({{"role", "user"}, {"content", prompt}})});
    (void)generate(*ctx, two, {}, 0, {}, &params);
    ctx->hold_.reset();
    if (*guard) guard_finish(**guard, emit);
    if (ctx->stopped()) return {};
    (void)emit(Json::object({{"type", "done"}}));
    return {};
}

bool AgentService::resolve_permission(std::string_view call_id, std::string_view decision, const app::Principal& caller,
                                      const Json& rule) {
    return broker_.resolve(call_id, decision, caller.id, rule.is_null() ? nullptr : &rule, rules());
}

void AgentService::save_session(RunCtx& ctx, const Json& req, const Recorder& recorder) {
    if (ctx.temporary_ || ctx.session_id_.empty() || !valid_id(ctx.session_id_)) return;
    SessionSink* sink = sessions();
    if (sink == nullptr) return;
    auto old_r = sink->get(ctx.session_id_);
    if (!old_r) return;
    Json old = old_r->value_or(Json::object());
    const std::string me = ctx.user_.empty() ? std::string("owner") : ctx.user_;
    if (old.size() > 0 && std::string(old["user_id"].string_or("owner")) != me) return;   // never another account's conversation
    Json chat = old;
    for (const auto& [k, v] : req["chat"].members()) {
        if (k != "user_id" && k != "channel" && k != "id") chat.set(k, v);
    }
    chat.set("messages", recorder.result());
    chat.set("agent_id", ctx.agent_id_);
    chat.set("agent_name", ctx.agent_name);
    chat.set("model", ctx.model_id_);
    Json allow = Json::array();
    for (const auto& a : *ctx.auto_allow) allow.push_back(a);
    chat.set("auto_allow", allow);
    chat.set("todos", *ctx.todos);
    chat.set("context", ctx.context ? Json(*ctx.context) : Json());
    chat.set("user_id", old["user_id"].truthy() ? old["user_id"] : Json(me));
    if (ctx.channel_.truthy()) chat.set("channel", ctx.channel_);
    if (!ctx.cwd_set.empty()) chat.set("cwd", ctx.cwd_set);
    if (!chat["title"].truthy()) {
        std::string first;
        for (const auto& m : chat["messages"].items()) {
            if (m["role"] == Json("user")) {
                first = m["content"].is_string() ? m["content"].str() : std::string();
                break;
            }
        }
        std::string title(cp_head(py_strip(first), 60));
        chat.set("title", title.empty() ? std::string("New chat") : title);
    }
    (void)sink->put(ctx.session_id_, chat);
}

// ------------------------------------------------------------------------------------------------- RunBridge

Approval AgentService::approve_package(RunCtx& ctx, std::string_view name, const Json& args, bool every_time) {
    // A package names its own actions ("action:create_order"): it cannot borrow a tool's name, so a chat's "always"
    // for a built-in tool or a published pre-approval of one never answers a package's question.
    if (name.find(':') == std::string_view::npos || name.size() > 256) return {false, "invalid"};
    if (ctx.current_call.empty()) return {false, "no_card"};
    const Json call = Json::object({{"id", ctx.current_call}, {"name", std::string(name)}, {"arguments", args.is_object() ? args : Json::object()}});
    if (!ctx.policy_json.is_null() && ctx.policy_.no_approval) {
        // Unattended / published: nobody to ask and nothing the request carried ("auto_allow") counts; only the
        // names an admin pre-approved for this run, and a deny rule still refuses.
        PermissionRules* r = rules();
        const std::string effect = r != nullptr ? r->evaluate(ctx.user_, name, call["arguments"], ctx.cwd_) : std::string();
        bool ok = false;
        for (const auto& p : ctx.policy_json["preapproved"].items()) ok = ok || (p.is_string() && p.str() == name);
        const std::string how = effect == "deny" ? "deny_rule" : ok ? "preapproved" : "deny";
        db::NamedParams row = owner_params(ctx);
        row.emplace_back("session_id", opt_text(ctx.session_id_));
        row.emplace_back("ts", detail::now());
        row.emplace_back("agent_id", ctx.agent_id_);
        row.emplace_back("model", ctx.model_id_);
        row.emplace_back("tool", std::string(name));
        row.emplace_back("decision", how);
        row.emplace_back("mode", ctx.mode_);
        (void)svc_->db().insert("approvals", row);
        return {how == "preapproved", how};
    }
    Spec spec;
    spec.needs_approval = true;
    spec.source = "astrala";
    spec.kind = "extra";
    auto [decision, how] = approve(ctx, call, spec, every_time);
    return {decision == "allow", how};
}

Result<NestedResult> AgentService::run_nested(RunCtx& ctx, const NestedRun& spec) {
    if (ctx.current_call.empty() || !ctx.in_package_call) return fail("invalid", "No tool call is running.");
    const std::string question(py_strip(spec.question));
    if (question.empty()) return fail("invalid", "The question for the other agent is empty.");
    if (ctx.depth_ >= kMaxNestedDepth) return fail("limit", "Handoff depth limit reached: answer with what you have.");
    const bool server = svc_->config().is_server();
    auto target = studio_->find(spec.agent_id);
    if (!target || !target->is_object() || (server && (ctx.principal_ == std::nullopt || !app::can_view_agent(*target, *ctx.principal_))))
        return fail("not_found", "No such agent.");
    const std::string tid(py_str((*target)["id"]));
    const std::string tname = (*target).contains("name") ? py_str((*target)["name"]) : tid;
    std::vector<std::string> chain = ctx.chain.empty() ? std::vector<std::string>{ctx.agent_id_} : ctx.chain;
    if (std::ranges::find(chain, tid) != chain.end())
        return fail("loop", "'" + tname + "' is already working on this conversation (handoff loop refused).");
    if (chain.size() >= kMaxNestedChain) return fail("limit", "Handoff depth limit reached: answer with what you have.");
    // Only what BOTH the caller's run and a direct chat with the callee may do; the stricter permission mode.
    Json pol = ctx.policy_json;
    if (ctx.principal_ && server) pol = narrow_policy(pol, policy_for(*svc_, *ctx.principal_, *target));
    auto rank = [](std::string_view m) { return m == "plan" ? 0 : m == "auto" ? 2 : 1; };
    const std::string tmode((*target)["permission_mode"].is_string() ? (*target)["permission_mode"].str() : std::string("ask"));
    std::string mode = rank(ctx.mode_) <= rank(tmode) ? ctx.mode_ : (tmode == "plan" || tmode == "auto" ? tmode : std::string("ask"));
    if (mode == "auto" && ((!pol.is_null() && !pol["auto_mode"].truthy()) || pol["no_approval"].truthy())) mode = "ask";
    Json settings = ctx.settings_;
    for (const auto& [k, v] : (*target)["settings"].members()) settings.set(k, v);
    settings.set("permission_mode", mode);
    settings.set("tools_enabled", (*target).contains("tools_enabled") ? (*target)["tools_enabled"] : Json(true));
    std::string want_model = ctx.model_id_;
    if ((*target)["model"].truthy()) {
        want_model = svc_->models().resolve(py_str((*target)["model"]));
        if (want_model.empty()) want_model = py_str((*target)["model"]);
    }
    RunCtx sc;
    sc.owner_svc = this;
    sc.emit_raw = ctx.emit_raw;   // already through the guard filter
    sc.guard = ctx.guard;
    sc.tool_ceiling = ctx.tool_ceiling;
    sc.stop_src = ctx.stop_src;
    sc.session_id_ = ctx.session_id_;
    sc.agent_ = *target;
    sc.agent_id_ = tid;
    sc.agent_name = tname;
    sc.settings_ = settings;
    sc.mode_ = mode;
    sc.cwd_ = ctx.cwd_;
    sc.model_id_ = want_model;
    sc.max_steps = std::min<std::int64_t>(ctx.max_steps > 0 ? ctx.max_steps : kNestedMaxSteps, kNestedMaxSteps);
    sc.depth_ = ctx.depth_ + 1;
    sc.parent_ = ctx.current_call;
    sc.subagent = spec.label.empty() ? tname : spec.label;
    sc.user_ = ctx.user_;           // the same account, always
    sc.principal_ = ctx.principal_;
    sc.channel_ = ctx.channel_;
    sc.policy_json = pol;
    sc.policy_ = detail::policy_from_json(pol);
    sc.run_token = ctx.run_token;
    sc.seen_ids = ctx.seen_ids;
    sc.shared_mu = ctx.shared_mu;
    chain.push_back(tid);
    sc.chain = std::move(chain);
    Specs tools = build_tools(sc);
    std::erase_if(tools, [&](const auto& p) {
        if (p.first == "delegate") return true;
        if (ctx.tools_now == nullptr) return true;   // no parent tool list known: no tools
        return std::ranges::none_of(*ctx.tools_now, [&](const auto& q) { return q.first == p.first; });
    });
    auto [system, info] = system_prompt(sc, Json::object(), !tools.empty(), nullptr);
    (void)info;
    Json tool_names = Json::array();
    for (const auto& [n, s] : tools) tool_names.push_back(n);
    sc.send(Json::object({{"type", "subagent_start"}, {"name", tname}, {"model", want_model}, {"tools", tool_names}}));
    auto t = ensure_model(sc, want_model);
    if (!t) {
        sc.send(Json::object({{"type", "subagent_end"}, {"name", tname}}));
        return fail("model", "The other agent's model could not be loaded: " + t.error().message);
    }
    sc.model_id_ = *t;
    Json messages = Json(Json::Array{Json::object({{"role", "system"}, {"content", system}}), Json::object({{"role", "user"}, {"content", question}})});
    std::string final = loop(sc, messages, tools);
    sc.hold_.reset();
    sc.send(Json::object({{"type", "subagent_end"}, {"name", tname}}));
    return NestedResult{std::move(final), tname};
}

namespace {
class BridgeImpl final : public RunBridge {
public:
    explicit BridgeImpl(AgentService& a) : agent_(&a) {}
    std::string current_call_id(const app::RunContext& run) const override {
        const auto* c = dynamic_cast<const RunCtx*>(&run);
        return c != nullptr ? c->current_call : std::string();
    }
    Approval approve(app::RunContext& run, std::string_view name, const Json& arguments, bool every_time) override {
        auto* c = dynamic_cast<RunCtx*>(&run);
        if (c == nullptr) return {false, "no_card"};
        return agent_->approve_package(*c, name, arguments, every_time);
    }
    Result<NestedResult> run_nested(app::RunContext& run, const NestedRun& spec) override {
        auto* c = dynamic_cast<RunCtx*>(&run);
        if (c == nullptr) return fail("invalid", "Not an agent run.");
        return agent_->run_nested(*c, spec);
    }

private:
    AgentService* agent_;   // owned by Services, lives as long as the bridge
};
}   // namespace

std::shared_ptr<RunBridge> make_run_bridge(AgentService& agent) { return std::make_shared<BridgeImpl>(agent); }

// ------------------------------------------------------------------------------------------------- flows bridge

// feat_flows::FlowAgentBridge (feat_flows/bridge.hpp): a flow turn's tool, model, knowledge and hand-off steps, each
// through the same member a model-driven step of this run uses, so no step is a second path around a check.
class FlowBridge final : public feat_flows::FlowAgentBridge {
public:
    explicit FlowBridge(AgentService& a) : agent_(&a) {}

    std::vector<std::string> tool_names(app::RunContext& run) override {
        std::vector<std::string> out;
        if (auto* c = dynamic_cast<RunCtx*>(&run)) {
            for (const auto& [n, s] : agent_->build_tools(*c)) out.push_back(n);
        }
        return out;
    }

    CallResult run_call(app::RunContext& run, const Json& call) override {
        auto* c = dynamic_cast<RunCtx*>(&run);
        if (c == nullptr) return {"This tool is not available here.", true, Json()};
        // The call as the model's own calls are taken in (generate's tool_call case): a usable id that is unique in the
        // run (the approval card and the recorder key on it), a name, an arguments object within the size cap.
        const std::string id(call["id"].string_or(""));
        {
            std::scoped_lock l(*c->shared_mu);
            if (!valid_call_id(id) || c->seen_ids->contains(id)) return {"The tool call has no usable id.", true, Json()};
            c->seen_ids->insert(id);
        }
        Json args = call["arguments"].is_object() ? call["arguments"] : Json::object();
        if (const std::size_t size = args.dump().size(); size > kMaxArgumentBytes)
            args = Json::object({{"_oversized", static_cast<std::int64_t>(size)}});
        const Json taken = Json::object({{"id", id}, {"name", std::string(cp_head(call["name"].string_or(""), 256))}, {"arguments", args}});
        const Specs tools = agent_->build_tools(*c);
        auto r = agent_->run_call(*c, taken, tools);
        return {std::move(r.text), r.is_error, std::move(r.meta)};
    }

    std::optional<Json> generate(app::RunContext& run, const Json& messages, std::int64_t step, std::string_view topic) override {
        auto* c = dynamic_cast<RunCtx*>(&run);
        if (c == nullptr || !messages.is_array()) return std::nullopt;
        Json msgs = messages;
        if (c->guard) {
            std::scoped_lock l(c->guard->mu);
            c->guard->capture.emplace();
        }
        auto got = agent_->generate(*c, msgs, Specs{}, step, std::string(topic));
        if (c->guard) {
            // The flow gets the reply as the guard let it out (held text not yet released counts as not said).
            std::scoped_lock l(c->guard->mu);
            std::string seen = std::move(c->guard->capture).value_or(std::string());
            c->guard->capture.reset();
            if (c->guard->failed) return std::nullopt;
            if (got) got->assistant.set("content", std::string(py_strip(seen)));
        }
        if (!got) return std::nullopt;
        return std::move(got->assistant);
    }

    Json knowledge(app::RunContext& run, std::string_view query) override {
        auto* c = dynamic_cast<RunCtx*>(&run);
        if (c == nullptr || !c->agent_["knowledge"].truthy()) return Json();
        Json results = agent_->retrieve(*c, std::string(query));
        if (results.size() == 0) return Json();
        {
            std::scoped_lock l(c->sources_mu_);
            c->sources_ = results;
        }
        return Json::object({{"sources", public_sources(results)}, {"context", format_context(results)}});
    }

    std::string quiet(app::RunContext& run, const Json& messages) override {
        auto* c = dynamic_cast<RunCtx*>(&run);
        if (c == nullptr || !messages.is_array() || c->stopped()) return {};
        return agent_->quiet(*c, messages);
    }

    bool switch_agent(app::RunContext& run, const Json& target, const Json& policy, std::string_view mode, bool tools_enabled) override {
        auto* c = dynamic_cast<RunCtx*>(&run);
        if (c == nullptr) return false;
        return agent_->switch_agent(*c, target, policy, mode, tools_enabled);
    }

    void forget_topic_state(app::RunContext& run) override {
        if (auto* c = dynamic_cast<RunCtx*>(&run)) c->topic_state_forgotten = true;
    }

private:
    AgentService* agent_;   // owned by Services, lives as long as the bridge
};

std::shared_ptr<feat_flows::FlowAgentBridge> make_flow_bridge(AgentService& agent) { return std::make_shared<FlowBridge>(agent); }

// manager.stream(ctx.model_id, messages, None, {"temperature": 0, "max_tokens": 60}, user=..., context=...) of flows'
// intent recognition: the run's model, account and context, the guard's model-call observer; nothing reaches the
// client. The text, cut after 2000 characters; "" on an error event.
std::string AgentService::quiet(RunCtx& ctx, const Json& messages) {
    const Json params = Json::object({{"temperature", 0}, {"max_tokens", 60}});
    if (ctx.guard) {
        std::scoped_lock l(ctx.guard->mu);
        try {
            ctx.guard->filter->on_generate(ctx.model_id_, messages, Json(), params);
        } catch (...) {
        }
    }
    std::string out;
    bool failed = false;
    app::ChatRequest request{messages, Json(), params};
    app::StreamOptions so;
    so.user = ctx.user_;
    so.context = ctx.context;
    auto sink = [&](const app::ProviderEvent& ev) -> bool {
        if (ev.kind == app::ProviderEvent::Kind::text) {
            out += ev.text;
            if (detail::cp_len(out) > 2000) return false;
        } else if (ev.kind == app::ProviderEvent::Kind::error) {
            failed = true;
            return false;
        }
        return !ctx.stopped();
    };
    svc_->models().stream(ctx.model_id_, request, so, sink, ctx.stop_token());
    return failed ? std::string() : out;
}

// FlowRun._switch_agent's writes, re-checked here rather than taken as given: the agent must be one this account may
// use (another account's agent reads as missing, as run_nested), the policy only narrows the run's, the stricter mode
// wins, tools stay off once off, and the tools the run had before become a ceiling (never a tool the run lacked, even
// one the policy would allow). "Always allow" answers were given to the first agent and are dropped.
bool AgentService::switch_agent(RunCtx& ctx, const Json& target, const Json& policy, std::string_view mode, bool tools_enabled) {
    if (!target.is_object() || !target["id"].is_string() || ctx.depth_ != 0) return false;
    const std::string tid = target["id"].str();
    if (tid == ctx.agent_id_) return false;
    auto draft = studio_->find(tid);
    if (!draft || !draft->is_object()) return false;
    if (svc_->config().is_server()) {
        if (!ctx.principal_ || !app::can_view_agent(*draft, *ctx.principal_)) return false;
        const std::string owner = (*draft)["owner_id"].truthy() ? py_str((*draft)["owner_id"]) : std::string("owner");
        if (ctx.channel_.truthy() && owner != (ctx.user_.empty() ? std::string("owner") : ctx.user_)) return false;
    }
    // The ceiling: what this run may call now (before anything changes).
    auto ceiling = std::make_shared<std::set<std::string>>();
    for (const auto& [n, s] : build_tools(ctx)) ceiling->insert(tool_key(n, s));
    Json pol = ctx.policy_json;
    if (pol.is_null()) pol = policy;
    else if (!policy.is_null()) pol = narrow_policy(pol, policy);
    auto rank = [](std::string_view m) { return m == "plan" ? 0 : m == "auto" ? 2 : 1; };
    auto stricter = [&](std::string_view a, std::string_view b) { return std::string(rank(a) <= rank(b) ? a : b); };
    const std::string tmode((target)["permission_mode"].is_string() ? target["permission_mode"].str() : std::string("ask"));
    std::string m = stricter(stricter(ctx.mode_, mode == "plan" || mode == "auto" ? mode : std::string_view("ask")),
                             tmode == "plan" || tmode == "auto" ? std::string_view(tmode) : std::string_view("ask"));
    if (m == "auto" && !pol.is_null() && (!pol["auto_mode"].truthy() || pol["no_approval"].truthy())) m = "ask";
    const bool was_on = ctx.settings_.contains("tools_enabled") ? ctx.settings_["tools_enabled"].truthy() : true;
    const bool target_on = target.contains("tools_enabled") ? target["tools_enabled"].truthy() : true;
    ctx.policy_json = pol;
    ctx.policy_ = detail::policy_from_json(pol);
    ctx.mode_ = m;
    ctx.settings_.set("permission_mode", m);
    ctx.settings_.set("tools_enabled", was_on && tools_enabled && target_on);
    ctx.auto_allow = std::make_shared<std::set<std::string>>();
    if (ctx.tool_ceiling) std::erase_if(*ceiling, [&](const std::string& k) { return !ctx.tool_ceiling->contains(k); });
    ctx.tool_ceiling = std::move(ceiling);
    ctx.agent_ = target;
    if (target["name"].truthy()) ctx.agent_name = py_str(target["name"]);
    return true;
}

}   // namespace astrala::feat_agent
