// Test kit (NP-08): stand-ins for Ollama, LM Studio and a strict OpenAI-compatible server — the C++ port of
// tests/fake_openai_server.py with the same models, behaviours and switches.
//
//   auto srv = fake::start("ollama", port);        // fake.start(kind, port); srv->shutdown()
//   const auto n0 = fake::bodies_size();           // len(fake.BODIES)
//   auto mine = fake::bodies_since(n0);            // fake.BODIES[n0:]
//   fake::set_delay(0.2);                          // fake.DELAY["token"] = 0.2
//   fake::set_has_unload_api(false);               // fake.HAS_UNLOAD_API["lmstudio"] = False
//   fake::loaded("ollama")                         // fake.LOADED["ollama"] as a JSON object {model: {...}}
//
// Models: fake-native (native reasoning / tool_calls deltas), fake-tags (<think> / <tool_call> in content),
// fake-embed. The custom kind requires "Authorization: Bearer test-key" and answers 400 to non-standard fields.
// "slowly" in the last user message slows the stream down; all state is shared by every fake in the process, as
// the Python module's globals are. Standalone: astrala-fake-openai [--ollama N] [--lmstudio N] [--custom N].
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "kit/fake_http.hpp"

namespace astrala::kit::fake {

inline constexpr std::string_view FAKE_PNG_B64 =
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==";
inline const std::vector<std::string> MODELS{"fake-native", "fake-tags", "fake-embed"};
inline const std::vector<std::string> STANDARD{"model", "messages", "stream", "tools", "temperature", "top_p", "max_tokens"};
inline constexpr std::size_t kMaxBodies = 200;   // del BODIES[:-200]

// A short silent 16-bit mono WAV (fake_wav).
[[nodiscard]] std::string fake_wav(double seconds = 0.2, int rate = 16000);

// One fake of `kind` ("ollama", "lmstudio", "custom") on 127.0.0.1:port (0 = any).
[[nodiscard]] std::unique_ptr<FakeHttpServer> start(std::string_view kind, std::uint16_t port);

// Shared state (thread-safe snapshots / setters).
[[nodiscard]] std::vector<Json> LOG();
[[nodiscard]] std::vector<Json> BODIES();
[[nodiscard]] std::size_t bodies_size();
[[nodiscard]] std::vector<Json> bodies_since(std::size_t n0);
[[nodiscard]] Json loaded(std::string_view kind);
void set_loaded(std::string_view kind, std::string_view model, const Json& state);   // LOADED[kind][model] = state
void clear_loaded(std::string_view kind);
void set_caps(std::string_view model, const Json& caps);                              // CAPS[model] = [...]
void set_delay(double seconds_per_chunk);                                             // DELAY["token"]
[[nodiscard]] double delay();
void set_has_unload_api(bool on);                                                     // HAS_UNLOAD_API["lmstudio"]
// Restores the module's initial values (CAPS, DELAY 0.01, HAS_UNLOAD_API true) and empties LOG/BODIES/LOADED.
void reset();

}   // namespace astrala::kit::fake
