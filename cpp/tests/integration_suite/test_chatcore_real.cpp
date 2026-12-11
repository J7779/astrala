// Port of tests/integration/test_chatcore_real.py: chatcore request options on a real model (the small LFM GGUF on
// llama.cpp): JSON-schema output parses and validates, a seed reproduces a reply, and prefill / continue produce one
// coherent stored message. real_model: runs only with ASTRALA_REAL_MODEL=1 (run_all.sh's "real" stage).
#include "i2_common.hpp"

using namespace i2;

namespace {

bool busy_8080() {
    try {
        const auto st = http_get("http://127.0.0.1:8080/api/status", {.timeout = 3.0}).json().dump();
        return st.find("loading") != std::string::npos || st.find("ready") != std::string::npos;
    } catch (...) {
        return false;
    }
}

void pytestmark() {
    require_real_model_stage();
    if (!lfm_files()) skip("the small GGUF test model is not downloaded");
    if (busy_8080()) skip("another Astrala on port 8080 has a model loaded");
}

const Json SCHEMA = J(R"({"name": "planet", "strict": true, "schema": {
    "type": "object", "properties": {"name": {"type": "string"}, "moons": {"type": "integer"}},
    "required": ["name", "moons"], "additionalProperties": false}})");
const Json SET = J(R"({"reasoning": "off", "max_tokens": 120, "tools_enabled": false})");

}   // namespace

TEST(test_real_model_structured_seed_prefill_continue) {
    pytestmark();
    const auto data = make_data("chatcore-real", {.settings = J(R"({"idle_unload_seconds": 60})")});
    {
        Server srv(data);
        srv.start();
        Client c(srv.base(), {.timeout = 300});
        const Json ask = J(R"([{"role": "user", "content": "Describe the planet Mars as JSON with its name and number of moons."}])");
        auto r = c.chat(ask, obj({{"model", LFM}, {"settings", SET},
                                  {"options", obj({{"response_format", obj({{"type", "json_schema"}, {"json_schema", SCHEMA}})}})}}));
        ASSERT_MSG(r.errors.empty(), join(r.errors));
        const Json o = J(r.text);
        REQUIRE(o.size() == 2 && has_keys(o, {"name", "moons"}) && o["name"].is_string() && o["moons"].is_int());

        const Json story = J(R"([{"role": "user", "content": "Write one creative sentence about a lighthouse."}])");
        const Json hot = merged(SET, J(R"({"temperature": 1.0, "max_tokens": 40})"));
        const auto body = obj({{"model", LFM}, {"settings", hot}, {"options", J(R"({"seed": 1234})")}});
        const auto one = c.chat(story, body).text;
        const auto two = c.chat(story, body).text;
        REQUIRE(!one.empty() && one == two);

        r = c.chat(J(R"([{"role": "user", "content": "Name a primary colour."}])"),
                   obj({{"model", LFM}, {"settings", SET}, {"session_id", "cc-pre"}, {"prefill", "My answer is:"}}));
        REQUIRE(r.errors.empty() && starts_with(r.text, "My answer is:") && r.text.size() > std::string_view("My answer is:").size());
        for (const auto& e : r.events) REQUIRE(e["type"].str() != "notice");   // llama.cpp continues natively
        Json stored = c.get("/api/chats/cc-pre")["messages"];
        REQUIRE(col(stored, "role") == (std::vector<std::string>{"user", "assistant"}) &&
                stored[stored.size() - 1]["content"].str() == r.text);

        const std::string cut = "The three largest planets in the solar system are Jupiter,";
        const Json msgs = arr({obj({{"role", "user"}, {"content", "List the three largest planets in one sentence."}}),
                               obj({{"role", "assistant"}, {"content", cut}, {"id", "a-1"}})});
        r = c.chat(msgs, obj({{"model", LFM}, {"settings", SET}, {"session_id", "cc-cont"}, {"continue", true}}));
        bool nonblank = r.text.find_first_not_of(" \t\r\n") != std::string::npos;
        REQUIRE(r.errors.empty() && nonblank && !starts_with(r.text, cut));
        stored = c.get("/api/chats/cc-cont")["messages"];
        REQUIRE(stored.size() == 2 && stored[1]["id"] == Json("a-1") && stored[1]["content"].str() == cut + r.text);
        REQUIRE(stored[1]["content"].str().find("Saturn") != std::string::npos);
        srv.stop();
    }
    REQUIRE(llama_pids(data).empty());
}

KIT_MAIN
