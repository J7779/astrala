// WP-06 feat_agent: seams that let other packages take part in every agent run without a link dependency on them.
// Header only (interfaces and one small helper); everything is looked up per run through Services:
//
//   * RunGuard  (provided by the guardrails package, svc.provide<feat_agent::RunGuard>()): input check, per-run agent
//     copy, model-call and knowledge-search observers, excerpt rewrite, emit filter. Python reference:
//     astrala/features/studiotest.py install_enforcement (guarded_run, on_session_start, OutputFilter,
//     the manager.stream wrapper, install_search_observer).
//   * RunBridge (provided by feat_agent itself, svc.find<feat_agent::RunBridge>()): what a package tool needs from the
//     run that calls it: the current tool-call id, the approval path (Agent._approve) and in-loop nested runs
//     (astrala/features/actions.py _capture_call_id, _ask, tool_ask_agent).
//
// Exact signatures, rules and examples: cpp/docs/status/agent.md, "API for other packages".
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/tool.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_agent {

// ------------------------------------------------------------------------------------------------- guard limits

inline constexpr std::chrono::seconds kGuardInputTimeout{150};    // default time an input check may take (refused after)
inline constexpr std::chrono::seconds kGuardInputTimeoutMax{600}; // a guard cannot ask for longer than this
inline constexpr std::size_t kMaxGuardEvents = 256;               // events one filter call may return (the rest dropped)
inline constexpr std::size_t kMaxPhraseBytes = 64 * 1024;          // PhraseStream window cap

// What the input check decided (studiotest._check_request).
struct InputVerdict {
    // Set: the run is refused; the reply is exactly this text (assistant_start, text, done) and no model is called.
    std::optional<std::string> refusal;
    // Events to emit before the run (or the refusal); "type" is forced to "guardrail".
    std::vector<Json> events;
    // Replacement transcript (masked texts, refused pairs dropped). Only "messages" and "system_prompt" of the request
    // can be replaced: every other key (policy, account, principal, channel, agent, auto_allow) stays as prepared.
    std::optional<Json> messages;
    std::optional<std::string> system_prompt;
};

// The guard of one run, made by RunGuard::begin. All calls of one run are serialized by the agent (never two at once),
// in this order: check_input, on_session_start, then on_generate / on_search / rewrite_sources / filter as the run
// goes, finish at the end. The object is destroyed when the run ends.
class RunFilter {
public:
    RunFilter() = default;
    RunFilter(const RunFilter&) = delete;
    RunFilter& operator=(const RunFilter&) = delete;
    virtual ~RunFilter() = default;

    // a. Before any model sees the request. An Error, an exception, or a return after the deadline refuses the run
    // (fails closed). `stop` is triggered when the deadline passes or the run is stopped.
    [[nodiscard]] virtual Result<InputVerdict> check_input(const Json& prepared, std::stop_token stop) {
        (void)prepared;
        (void)stop;
        return InputVerdict{};
    }
    // d. Session start (top-level run only): `agent` is this run's own copy (never shared with another run; null when
    // the run has no agent, and then nothing is taken back). Only its
    // "instructions" are taken back ({{env.NAME}} substitution); other changes are ignored. An Error or exception
    // leaves the instructions unchanged.
    virtual Status on_session_start(Json& agent, const app::RunContext& run) {
        (void)agent;
        (void)run;
        return {};
    }
    // b. Each model call of the run (subagents and nested runs included), just before it is sent: the exact messages
    // (system prompt first), tool schemas and sampling parameters. Observers only: exceptions are swallowed.
    virtual void on_generate(std::string_view model, const Json& messages, const Json& tools, const Json& params) {
        (void)model, (void)messages, (void)tools, (void)params;
    }
    // c. Each knowledge search of the run: the knowledge definitions, the query, the result ({"results": [...]}) or the
    // error, and the time it took. Observer only.
    virtual void on_search(const Json& knowledge, std::string_view query, const Result<Json>& result, double seconds) {
        (void)knowledge, (void)query, (void)result, (void)seconds;
    }
    // c. The retrieved excerpts ([{title, text, score, ...}]) before the model or the client sees them. Return them
    // (rewritten, e.g. injected instructions wrapped as data). The result must keep the same number of excerpts; an
    // Error, an exception or a different count drops all of them (fails closed) with a notice.
    [[nodiscard]] virtual Result<Json> rewrite_sources(const Json& excerpts) { return excerpts; }
    // a. Every event the run emits (subagent and nested events too, with "parent"), before it is recorded, stored or
    // sent: returns the events to pass on instead (none = held or dropped). Returned events may be of the same type,
    // "guardrail", "text", "thinking", "notice" or "error"; others are dropped. An Error or exception drops the event, emits
    // {"type":"error","message":kGuardFailedText} and stops the run.
    [[nodiscard]] virtual Result<std::vector<Json>> filter(Json event) { return std::vector<Json>{std::move(event)}; }
    // a. End of the run (before "done", also when it was stopped): releases what filter() held back.
    [[nodiscard]] virtual Result<std::vector<Json>> finish() { return std::vector<Json>{}; }
};

inline constexpr std::string_view kGuardFailedText = "The reply was stopped: a safety check failed.";
inline constexpr std::string_view kGuardRefusedText = "This message could not be checked, so it was not sent.";

// Provided by at most one package (svc.provide<RunGuard>; a second provide is "conflict"). Looked up per run.
class RunGuard {
public:
    RunGuard() = default;
    RunGuard(const RunGuard&) = delete;
    RunGuard& operator=(const RunGuard&) = delete;
    virtual ~RunGuard() = default;
    // Called once per run of every kind and channel (chat, published, web key, /v1, flows, schedules, MCP, test runs,
    // compact) with the prepared request (read only; "_user", "_channel", "_agent", "temporary", "session_id" and
    // keys the caller added are there). nullptr = this run is not guarded. An Error or exception refuses the run.
    [[nodiscard]] virtual Result<std::unique_ptr<RunFilter>> begin(const Json& prepared) = 0;
    // How long check_input may take (clamped to kGuardInputTimeoutMax).
    [[nodiscard]] virtual std::chrono::milliseconds input_timeout() const { return kGuardInputTimeout; }
};

// ------------------------------------------------------------------------------------------------- PhraseStream

// One match a guard found in text: bytes [begin, end) are replaced by `replacement`, or `block` ends the reply.
struct PhraseHit {
    std::size_t begin = 0, end = 0;
    std::string replacement;
    bool block = false;
};
// Finds every match in `text` (whole phrases, sorted or not; overlapping hits are merged into the first).
using PhraseFinder = std::function<Result<std::vector<PhraseHit>>(std::string_view text)>;

// Streams reply text through a phrase finder with a bounded hold-back, so a phrase split across chunks is still
// caught: at most `window - 1` bytes (plus a phrase straddling the cut) are held. `window` must be at least the
// longest phrase the finder can match, in bytes. Never emits part of a match; cuts only at UTF-8 boundaries.
class PhraseStream {
public:
    struct Out {
        std::string text;       // what may be sent now (masked)
        bool blocked = false;   // a block hit was seen: nothing more is released
    };
    PhraseStream(PhraseFinder finder, std::size_t window)
        : finder_(std::move(finder)), window_(std::clamp<std::size_t>(window, 1, kMaxPhraseBytes)) {}

    // Adds a chunk; returns the masked text that can be released.
    [[nodiscard]] Result<Out> push(std::string_view chunk) { return step(chunk, false); }
    // End of the text: releases the rest (masked).
    [[nodiscard]] Result<Out> finish() { return step({}, true); }
    // Bytes currently held back.
    [[nodiscard]] std::size_t held() const noexcept { return buf_.size(); }

private:
    [[nodiscard]] Result<Out> step(std::string_view chunk, bool final) {
        if (blocked_) return Out{{}, true};
        buf_.append(chunk);
        auto hits = finder_(buf_);
        if (!hits) return std::unexpected(hits.error());
        std::vector<PhraseHit> hs;
        for (auto& h : *hits) {
            if (h.begin >= h.end || h.end > buf_.size()) continue;   // empty or out of range: ignored
            if (h.block) {
                blocked_ = true;
                buf_.clear();
                return Out{{}, true};
            }
            hs.push_back(std::move(h));
        }
        std::ranges::sort(hs, [](const PhraseHit& a, const PhraseHit& b) { return a.begin < b.begin; });
        std::size_t cut = buf_.size();
        if (!final) {
            cut = buf_.size() > window_ - 1 ? buf_.size() - (window_ - 1) : 0;
            for (bool moved = true; moved;) {   // never cut inside a match: hold the whole match back
                moved = false;
                for (const auto& h : hs) {
                    if (h.begin < cut && cut < h.end) {
                        cut = h.begin;
                        moved = true;
                    }
                }
            }
            while (cut > 0 && cut < buf_.size() && (static_cast<unsigned char>(buf_[cut]) & 0xC0U) == 0x80U) --cut;
        }
        Out out;
        std::size_t pos = 0;
        for (const auto& h : hs) {
            if (h.end > cut) break;
            if (h.begin < pos) continue;   // overlaps the previous hit
            out.text.append(buf_, pos, h.begin - pos);
            out.text += h.replacement;
            pos = h.end;
        }
        out.text.append(buf_, pos, cut - std::min(pos, cut));
        buf_.erase(0, cut);
        return out;
    }
    PhraseFinder finder_;
    std::size_t window_;
    std::string buf_;
    bool blocked_ = false;
};

// ------------------------------------------------------------------------------------------------- RunBridge

// Agent._approve's answer for a package action.
struct Approval {
    bool allowed = false;
    std::string how;   // auto | preapproved | rule | allow | always | deny | deny_rule | no_card | invalid
};

// An in-loop nested run (actions.tool_ask_agent): another agent answers `question` inside the calling run.
struct NestedRun {
    std::string agent_id;      // the agent to ask (must be one the calling account may view)
    std::string question;      // its only user message
    std::string label;         // optional: "subagent" label for metrics; default = the agent's name
};
struct NestedResult {
    std::string text;          // the nested run's final reply ("" when it wrote none)
    std::string agent_name;
};

inline constexpr int kMaxNestedDepth = 2;          // actions.MAX_HANDOFF_DEPTH: runs nested below the top-level run
inline constexpr std::size_t kMaxNestedChain = 8;  // agents in one hand-off chain (C++ only; loops are refused anyway)
inline constexpr std::int64_t kNestedMaxSteps = 15;
inline constexpr std::size_t kMaxCardSummaryChars = 2000;   // selftools: summary[:2000]

// Provided by feat_agent (svc.find<RunBridge>()). Every method takes the RunContext the tool handler was given; a
// RunContext that feat_agent did not make gets "" / a denial / an error.
//
// The raw card, RunContext::ask_permission(call, suggestions), is unchanged for callers, but inside a tool handler
// the card is always put on the running call: its "id" is replaced by the current call id (one mechanism for built-in
// and package tools); `call["every_time"]` (bool) and `call["summary"]` (text, 2000 characters at most) are shown on
// the card. ask_permission never remembers "always"; approve() does (unless every_time).
class RunBridge {
public:
    RunBridge() = default;
    RunBridge(const RunBridge&) = delete;
    RunBridge& operator=(const RunBridge&) = delete;
    virtual ~RunBridge() = default;
    // The id of the tool call whose handler is running in `run` ("" outside a handler).
    [[nodiscard]] virtual std::string current_call_id(const app::RunContext& run) const = 0;
    // Agent._approve for a package action `name` (must contain ':', e.g. "action:create_order"), on the card of the
    // current call (card id = call id). Deny rules, Auto mode, the chat's "always allow" names, rules and the
    // published/unattended pre-approved list apply exactly as for a tool; an unattended or published run is never
    // asked (pre-approved names only). "always" is remembered for this name in this chat only, unless `every_time`
    // (the card says so and the next call asks again).
    [[nodiscard]] virtual Approval approve(app::RunContext& run, std::string_view name, const Json& arguments,
                                           bool every_time) = 0;
    // Runs another agent inside `run` (events forwarded with "parent" = the current call id, "subagent_start" lists
    // its tools). Same account; policy narrowed by the parent's (and by policy_for the target in server mode);
    // stricter permission mode; never a tool the parent's run lacks; no "always allow" carried over; depth and chain
    // limits. Errors: "invalid" (no current call, empty question), "not_found" (no such agent / not visible),
    // "limit" (depth or chain), "loop" (agent already in the chain), "model" (model could not be loaded).
    [[nodiscard]] virtual Result<NestedResult> run_nested(app::RunContext& run, const NestedRun& spec) = 0;
};

}   // namespace astrala::feat_agent
