// WP-14 feat_studiotest: per-agent guardrails, pure checks without I/O (astrala/guardrails.py).
//
// Every user-configured regular expression is refused by textlib::regex_problem (Python's texts) and runs on textlib's
// linear engine with IGNORECASE and a step budget that plays the role of Python's DEADLINE (a match that exhausts it is
// "no match"). User patterns never get look-around. The built-in PII detectors are Python's patterns, compiled once with
// `allow_char_lookaround` (their look-arounds test one character). Lengths, slices and finding offsets are counted in
// code points as Python does (each invalid UTF-8 byte is one character).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_studiotest::guard {

inline constexpr std::size_t kMaxScan = 200'000;            // guardrails.MAX_SCAN (code points)
inline constexpr std::size_t kMaxInput = 2'000'000;         // guardrails.MAX_INPUT
inline constexpr std::size_t kModerationChars = 20'000;     // guardrails.MODERATION_CHARS
inline constexpr std::size_t kMaxList = 100;                // guardrails.MAX_LIST
inline constexpr std::size_t kMaxTopics = 50, kMaxCustom = 20;
inline constexpr std::int64_t kMaxInputLimit = 1'000'000;   // max_input_chars upper bound
inline constexpr std::size_t kWindowOverlap = 1'000;
inline constexpr std::size_t kMaxReplyJson = 2'000'000;     // parse_json_reply
inline constexpr int kMaxSchemaDepth = 20, kMaxValidateDepth = 30;
inline constexpr std::size_t kMaxValidateItems = 1000;
// DEADLINE = 0.05 s in Python. Each user pattern call gets this many VM steps (about 50 ms on this engine for a
// pattern of a few hundred instructions); a call that exhausts it counts as no match, as Python's TimeoutError.
inline constexpr std::uint64_t kStepBudget = 40'000'000;
inline constexpr std::string_view kDefaultRefusal = "I can't help with that request.";
inline constexpr std::string_view kDefaultOutputMessage =
    "The reply was withheld because it did not meet this agent's output rules.";

// guardrails.PII_TYPES.
[[nodiscard]] const std::vector<std::string>& pii_types();
// guardrails.DEFAULTS (as stored; normalize(defaults()) is the clean default configuration).
[[nodiscard]] const Json& defaults();

// guardrails.normalize: a clean configuration (same keys, same order) or Error{"invalid", Python's message, 400}.
[[nodiscard]] Result<Json> normalize(const Json& raw);
// guardrails.output_active.
[[nodiscard]] bool output_active(const Json& cfg);

// guardrails.search: the matched text of a user pattern (IGNORECASE, first MAX_SCAN characters), or nullopt when the
// pattern is refused, does not match, or exhausts the step budget.
[[nodiscard]] std::optional<std::string> search(std::string_view pattern, std::string_view text);
// guardrails.phrase_in: whole-word, case- and punctuation-insensitive containment.
[[nodiscard]] bool phrase_in(std::string_view phrase, std::string_view text);
// guardrails.blocked_match: {rule, value} of the first blocked phrase / topic / pattern, or null.
[[nodiscard]] Json blocked_match(const Json& cfg, std::string_view text);

// PII detection. Offsets are Python's (code points into the text); byte offsets are kept for slicing.
struct Finding {
    std::string type;
    std::size_t start = 0, end = 0;            // code points
    std::size_t byte_start = 0, byte_end = 0;  // bytes
};
[[nodiscard]] bool luhn_ok(std::string_view digits);
[[nodiscard]] bool iban_ok(std::string_view raw);
// guardrails.detect_pii(text, types, custom): non-overlapping findings in the first MAX_SCAN characters, sorted by
// start; earlier detectors win overlaps. `custom` = [{name, pattern}].
[[nodiscard]] std::vector<Finding> detect_pii(std::string_view text, const std::vector<std::string>& types,
                                              const Json& custom = Json::array());
// guardrails.redact_pii: (text with [REDACTED:<type>] for each finding, findings).
[[nodiscard]] std::pair<std::string, std::vector<Finding>> redact_pii(std::string_view text,
                                                                      const std::vector<std::string>& types,
                                                                      const Json& custom = Json::array());
// guardrails.pii_summary: "1 card, 2 email" (types sorted).
[[nodiscard]] std::string pii_summary(const std::vector<Finding>& found);
// The types list of a normalized configuration (cfg.pii.types).
[[nodiscard]] std::vector<std::string> types_of(const Json& cfg);

// guardrails.split_content: (text, data:image/ URLs) of a message's content (text or OpenAI parts).
[[nodiscard]] std::pair<std::string, std::vector<std::string>> split_content(const Json& content);
// guardrails.windows(text, size, overlap): overlapping pieces of at most `size` code points.
[[nodiscard]] std::vector<std::string_view> windows(std::string_view text, std::size_t size = kMaxScan,
                                                    std::size_t overlap = kWindowOverlap);
// guardrails.redact_input: redact_pii over the whole text in pieces cut at white space.
[[nodiscard]] std::pair<std::string, std::vector<Finding>> redact_input(const Json& cfg, std::string_view text);
// guardrails.check_input: {action, text, events, refusal}. Never stores or returns unmasked PII in events.
[[nodiscard]] Json check_input(const Json& cfg, std::string_view text);
// guardrails.check_output: {text, blocked, events}.
[[nodiscard]] Json check_output(const Json& cfg, std::string_view text, bool used_knowledge = false);
// guardrails.screen_side_text: {text, events} for shown model text that is not the reply (reasoning, a subagent's
// text, a flow variable): blocked content and blocking patterns remove the text, PII is redacted; no schema/citation.
[[nodiscard]] Json screen_side_text(const Json& cfg, std::string_view text);

// guardrails.injection_signals / wrap_untrusted.
[[nodiscard]] std::vector<std::string> injection_signals(std::string_view text);
[[nodiscard]] std::string wrap_untrusted(std::string_view text, std::string_view source,
                                         const std::vector<std::string>& signals);

// guardrails.moderation_messages / parse_verdict ((true | false | nullopt), reason).
[[nodiscard]] Json moderation_messages(std::string_view policy, std::string_view text);
[[nodiscard]] std::pair<std::optional<bool>, std::string> parse_verdict(std::string_view reply, std::string_view yes = "ALLOW",
                                                                        std::string_view no = "BLOCK");

// guardrails.schema_problem / validate_schema / parse_json_reply (value, error).
[[nodiscard]] std::optional<std::string> schema_problem(const Json& schema, int depth = 0);
[[nodiscard]] std::vector<std::string> validate_schema(const Json& value, const Json& schema, const std::string& path = "$",
                                                       int depth = 0);
[[nodiscard]] std::pair<Json, std::optional<std::string>> parse_json_reply(std::string_view text);
// guardrails.CITATION_RE.search(text) and the cited numbers (findall).
[[nodiscard]] bool has_citation(std::string_view text);
[[nodiscard]] std::vector<std::int64_t> citations(std::string_view text);
// int(s) for a run of Unicode decimal digits (Python's int() of \d+ text); saturates instead of overflowing.
[[nodiscard]] std::int64_t decimal_value(std::string_view digits);

}   // namespace astrala::feat_studiotest::guard
