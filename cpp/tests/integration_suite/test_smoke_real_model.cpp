// Port of tests/integration/test_smoke_real_model.py (slice I5).
// One end-to-end pass on a real model (the small LFM GGUF on llama.cpp): chat with an approved tool call in Ask mode,
// the OpenAI-compatible API, and the model leaving memory after the idle time.
// real_model: skipped unless ASTRALA_REAL_MODEL=1 (the "real" stage, under the GPU lock), and, as in Python, when the
// small GGUF test model is not downloaded.
#include <string>
#include <vector>

#include "i5_util.hpp"

using namespace astrala::kit;
using namespace i5;

namespace {

// The custom tool's code is data for the server (the tool runs inside Astrala), not Python run by this test.
const Json TOOL = J(R"({"name": "moon_distance", "description": "Distance from a planet to its moon in km.",
        "parameters": {"type": "object", "properties": {"moon": {"type": "string"}}, "required": ["moon"]},
        "code": "def run(moon: str):\n    return {'moon': moon, 'km': {'titan': 1221870}.get(moon.lower(), 0)}\n"})");

std::string strip(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

TEST(test_real_model_chat_tool_api_and_idle_unload) {
    require_real_model_stage();
    if (!lfm_files()) skip("the small GGUF test model is not downloaded");
    const auto data = make_data("smoke-real", {.settings = J(R"({"idle_unload_seconds": 3, "permission_mode": "ask"})")});
    {
        Server srv(data);
        srv.start();
        Client c(srv.base());
        const Json a = c.post("/api/agents", obj({{"name", Json("Moon")}, {"instructions", Json("Always use your tools to answer. Be brief.")},
                                                  {"model", Json(LFM)}, {"tools", Json::array()}, {"custom_tools", arr({TOOL})},
                                                  {"permission_mode", Json("ask")}}));
        std::vector<std::string> asked;
        auto decide = [&](const Json& ev) {
            asked.push_back(key(ev, "name").str());
            return std::string(ev["name"] == Json("moon_distance") ? "allow" : "deny");
        };
        auto r = c.chat(user_msg("Use the moon_distance tool for Titan and tell me the distance."),
                        obj({{"agent_id", a["id"]}, {"session_id", Json("real-1")}, {"settings", J(R"({"reasoning": "off", "max_tokens": 200})")}}),
                        {.decide = decide});
        ASSERT_MSG(r.errors.empty(), r.errors.front());
        ASSERT_MSG(!asked.empty() && asked[0] == "moon_distance", "the model did not call the tool (Ask mode must ask first)");
        bool found = false;
        for (const auto& x : r.results)
            if (has(key(x, "content").str(), "1221870")) found = true;
        PY_ASSERT(found);
        PY_ASSERT(!r.stats.empty() && key(r.stats.back(), "output_tokens").truthy());
        const Json o = c.post("/v1/chat/completions",
                              obj({{"model", Json(LFM)}, {"messages", user_msg("Reply with the single word: pong")}, {"max_tokens", Json(50)},
                                   {"reasoning_effort", Json("none")}}));
        const Json& content = key(key(nth(key(o, "choices"), 0), "message"), "content");
        PY_ASSERT(!strip(content.is_string() ? content.str() : std::string()).empty() &&
                  key(key(o, "usage"), "completion_tokens").int_or(0) > 0);
        ASSERT_MSG(!llama_pids(data).empty(), "the model should be loaded right after a reply");
        ASSERT_MSG(wait_for([&] { return llama_pids(data).empty(); }, 30), "the llama.cpp process outlived the idle time");
        // The process is gone; the registry may report "unloading" for a moment while stop() finishes.
        ASSERT_MSG(wait_for([&] { return key(c.get("/api/models/loaded"), "loaded") == J("[]"); }, 10), "the model is still listed as loaded");
        srv.stop();
    }
    PY_ASSERT(llama_pids(data).empty());
}

}   // namespace

KIT_MAIN
