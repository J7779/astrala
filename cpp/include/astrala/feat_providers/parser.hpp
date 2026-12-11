// Streaming model-output parsing (WP-04). Ports astrala/parser.py (StreamParser, parse_tool_call, StopCutter) and
// astrala/providers/base.py TagParser. Used by every provider whose backend does not separate reasoning and tool
// calls itself (OpenAI-compatible servers, llama.cpp WP-05, the MLX helper WP-25). Positions are bytes; tags are
// ASCII, so a split inside a multi-byte UTF-8 character never produces a tag match. Not thread-safe (one per stream).
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/provider.hpp"
#include "astrala/base/json.hpp"

namespace astrala::feat_providers {

// Upper bound of text StreamParser / StopCutter hold back while waiting for a closing tag. A tool call body larger
// than this is emitted as text (Python has no bound; a never-closed <tool_call> would grow without limit).
inline constexpr std::size_t kMaxTagBuffer = 4 * 1024 * 1024;

// parser.StreamParser: feed() chunks, get ("think"|"text", text) and ("tool_call", raw body) pieces.
class StreamParser {
public:
    enum class Kind : std::uint8_t { think, text, tool_call };
    struct Piece {
        Kind kind;
        std::string text;
    };
    explicit StreamParser(bool starts_in_think = false) : mode_(starts_in_think ? Mode::think : Mode::text) {}
    // Pieces completed by this chunk; a tail that may begin a tag is held back.
    [[nodiscard]] std::vector<Piece> feed(std::string_view chunk);
    // End of stream: what is held back (an unterminated tool call is returned as a tool_call piece).
    [[nodiscard]] std::vector<Piece> flush();

private:
    enum class Mode : std::uint8_t { text, think, tool };
    Mode mode_;
    std::string buf_;
};

// tool name -> JSON-schema "parameters" object (used to coerce Qwen XML parameter strings).
using ToolSchemas = std::map<std::string, Json, std::less<>>;
// Builds ToolSchemas from an OpenAI tools array ([{type, function:{name, parameters}}]); other entries skipped.
[[nodiscard]] ToolSchemas tool_schemas(const Json& tools);

// parser.parse_tool_call: Qwen XML (<function=name><parameter=k>v</parameter>) or Hermes JSON ({"name","arguments"}).
// nullopt when neither form parses.
[[nodiscard]] std::optional<std::pair<std::string, Json>> parse_tool_call(std::string_view raw, const ToolSchemas& schemas);

// providers.base.TagParser: StreamParser output as normalized ProviderEvents (reasoning / text / tool_call).
// One parser understands every tool-call format Python's does, with no per-model setting: <tool_call>{json}</tool_call>
// (Hermes / Qwen), <tool_call><function=NAME><parameter=K>V</parameter></function></tool_call> (Qwen3-Coder XML,
// values typed from the tool schemas), and the reasoning tags <think>...</think>. Construct one per generation:
// TagParser(tools /* the request's OpenAI tool array or null */, starts_in_think /* template opens <think> */).
// Link target: astrala_feat_providers_parser (no network code).
class TagParser {
public:
    explicit TagParser(const Json& tools, bool starts_in_think = false)
        : parser_(starts_in_think), schemas_(tool_schemas(tools)) {}
    // Events for this chunk of model text (any split, even inside a tag).
    [[nodiscard]] std::vector<app::ProviderEvent> feed(std::string_view text);
    [[nodiscard]] std::vector<app::ProviderEvent> flush();
    // Tool calls recognised so far.
    [[nodiscard]] int calls() const noexcept { return n_calls_; }
    // Same count as std::size_t (the shape feat_helpers' TagEvents::tool_calls() wants).
    [[nodiscard]] std::size_t tool_calls() const noexcept { return static_cast<std::size_t>(n_calls_); }

private:
    std::vector<app::ProviderEvent> convert(std::vector<StreamParser::Piece> pieces);
    StreamParser parser_;
    ToolSchemas schemas_;
    int n_calls_ = 0;
};

// parser.StopCutter: cuts streamed text at the first stop string, holding back a possible stop-string prefix.
class StopCutter {
public:
    explicit StopCutter(const std::vector<std::string>& stops);
    // Text safe to emit now ("" once a stop string was hit).
    [[nodiscard]] std::string feed(std::string_view text);
    // End of stream: the held-back tail unless a stop string was hit.
    [[nodiscard]] std::string flush();
    [[nodiscard]] bool hit() const noexcept { return hit_; }

private:
    std::vector<std::string> stops_;
    std::string buf_;
    bool hit_ = false;
};

}   // namespace astrala::feat_providers
