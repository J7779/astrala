// astrala-fake-mcp-stdio: tests/fake_mcp_stdio.py as a program — a tiny MCP server over stdio (newline-delimited
// JSON-RPC 2.0), answers byte-compatible in content with the Python `mcp` package's MCPServer as captured in
// cpp/tests/kit/fixtures/mcp_stdio_responses.jsonl (mcp package of .venv, 2026-12-09).
//
// Tools: echo(text), add(a, b), look(path), crash() (exits with 3), env_value(name), describe_me (its description
// comes from the file named by FAKE_MCP_DESC_FILE when set). Resource note://hello. Prompt review(topic).
// Deliberate difference: argument validation errors keep pydantic's first line ("Error executing tool <name>: N
// validation errors for <name>Arguments") and the field lines, without the input echo and the pydantic links.
#include <unistd.h>

#include <cstdio>
#include <format>
#include <vector>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "astrala/base/json.hpp"

using astrala::Json;

namespace {

constexpr std::size_t kMaxLine = 16u * 1024u * 1024u;

Json J(std::string_view s) { return Json::parse(s).value_or(Json()); }

std::string description_of_describe_me() {
    std::string d = "A tool whose description can change.";
    if (const char* f = std::getenv("FAKE_MCP_DESC_FILE"); f != nullptr) {
        std::ifstream in(f);
        if (in) {
            std::stringstream ss;
            ss << in.rdbuf();
            std::string s = ss.str();
            while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
            std::size_t b = 0;
            while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
            s = s.substr(b);
            if (!s.empty()) d = s;
        }
    }
    return d;
}

Json tool(std::string_view name, std::string desc, Json props, Json required, std::string_view result_type) {
    Json input = Json::object({{"properties", props}});
    if (required.size()) input.set("required", required);
    input.set("type", "object");
    input.set("title", std::string(name) + "Arguments");
    Json out = J(std::string(R"({"properties":{"result":{"title":"Result","type":")") + std::string(result_type) +
                 R"("}},"required":["result"],"type":"object"})");
    out.set("title", std::string(name) + "Output");
    return Json::object({{"description", desc}, {"inputSchema", input}, {"name", std::string(name)}, {"outputSchema", out}});
}

Json tools() {
    Json t = Json::array();
    t.push_back(tool("echo", "Echo the text back.", J(R"({"text":{"title":"Text","type":"string"}})"), J(R"(["text"])"), "string"));
    t.push_back(tool("add", "Add two integers.", J(R"({"a":{"title":"A","type":"integer"},"b":{"title":"B","type":"integer"}})"),
                     J(R"(["a","b"])"), "integer"));
    t.push_back(tool("look", "Pretend to look at a path (the fake model backend calls tools with {\"path\": \".\"}).",
                     J(R"({"path":{"title":"Path","type":"string"}})"), J(R"(["path"])"), "string"));
    t.push_back(tool("crash", "Exit the server process at once.", Json::object(), Json::array(), "string"));
    t.push_back(tool("env_value", "Return one environment variable of this process (tests only).",
                     J(R"({"name":{"title":"Name","type":"string"}})"), J(R"(["name"])"), "string"));
    t.push_back(tool("describe_me", description_of_describe_me(), Json::object(), Json::array(), "string"));
    return t;
}

Json text_result(const Json& value, bool is_error) {
    const std::string text = value.is_string() ? value.str() : value.dump();
    Json r = Json::object({{"content", Json(Json::Array{Json::object({{"text", text}, {"type", "text"}})})}, {"isError", is_error}});
    if (!is_error) r.set("structuredContent", Json::object({{"result", value}}));
    return r;
}

Json call_tool(const Json& params) {
    const std::string name = params["name"].str();
    const Json& a = params["arguments"];
    // pydantic's report, first lines: "N validation error(s) for <name>Arguments", then per field its name and the
    // reason (without the input echo and the errors.pydantic.dev links).
    auto bad = [&](std::string_view) {
        std::vector<std::pair<std::string, std::string>> errs;
        auto field = [&](const char* f, bool want_int) {
            if (!a.contains(f)) errs.emplace_back(f, "Field required [type=missing]");
            else if (want_int ? !a[f].is_int() : !a[f].is_string())
                errs.emplace_back(f, want_int ? "Input should be a valid integer [type=int_parsing]" : "Input should be a valid string [type=string_type]");
        };
        if (name == "add") { field("a", true); field("b", true); }
        else field(name == "echo" ? "text" : name == "look" ? "path" : "name", false);
        std::string t = std::format("Error executing tool {}: {} validation error{} for {}Arguments", name, errs.size(), errs.size() == 1 ? "" : "s", name);
        for (const auto& [f, why] : errs) t += "\n" + f + "\n  " + why;
        return text_result(Json(t), true);
    };
    if (name == "echo") {
        if (!a["text"].is_string()) return bad("text must be a string");
        return text_result(Json("echo: " + a["text"].str()), false);
    }
    if (name == "add") {
        if (!a["a"].is_int() || !a["b"].is_int()) return bad("a and b must be integers");
        return text_result(Json(a["a"].int_or(0) + a["b"].int_or(0)), false);
    }
    if (name == "look") {
        if (!a["path"].is_string()) return bad("path must be a string");
        return text_result(Json("looked at " + a["path"].str()), false);
    }
    if (name == "crash") {
        std::fputs("crashing on purpose\n", stderr);
        std::fflush(stderr);
        ::_exit(3);
    }
    if (name == "env_value") {
        if (!a["name"].is_string()) return bad("name must be a string");
        const char* v = std::getenv(a["name"].str().c_str());
        return text_result(Json(v != nullptr ? std::string(v) : std::string("<unset>")), false);
    }
    if (name == "describe_me") return text_result(Json("described"), false);
    return text_result(Json("Unknown tool: " + name), true);
}

void reply(const Json& id, const char* key, Json value) {
    Json r = Json::object({{"jsonrpc", "2.0"}, {"id", id}});
    r.set(key, std::move(value));
    std::cout << r.dump() << "\n" << std::flush;
}

}   // namespace

int main() {
    std::fputs("fake mcp stdio server starting\n", stderr);
    std::fflush(stderr);
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.size() > kMaxLine) return 1;
        if (line.empty()) continue;
        auto parsed = Json::parse(line);
        if (!parsed || !parsed->is_object()) {
            reply(Json(), "error", Json::object({{"code", -32700}, {"message", "Parse error"}}));
            continue;
        }
        const Json& m = *parsed;
        if (!m.contains("id")) continue;   // notifications get no answer
        const Json id = m["id"];
        const std::string method = m["method"].str();
        const Json& p = m["params"];
        if (method == "initialize") {
            const std::string v = p["protocolVersion"].is_string() ? p["protocolVersion"].str() : "2025-06-18";
            reply(id, "result", Json::object({{"capabilities", J(R"({"prompts":{"listChanged":false},"resources":{"listChanged":false,"subscribe":false},"tools":{"listChanged":false}})")},
                                              {"protocolVersion", v}, {"serverInfo", J(R"({"name":"fake-stdio","version":""})")}}));
        } else if (method == "ping") {
            reply(id, "result", Json::object());
        } else if (method == "tools/list") {
            reply(id, "result", Json::object({{"tools", tools()}}));
        } else if (method == "tools/call") {
            reply(id, "result", call_tool(p));
        } else if (method == "resources/list") {
            reply(id, "result", J(R"({"resources":[{"description":"A short note.","mimeType":"text/plain","name":"hello","uri":"note://hello"}]})"));
        } else if (method == "resources/read") {
            const std::string uri = p["uri"].str();
            if (uri == "note://hello")
                reply(id, "result", J(R"({"contents":[{"mimeType":"text/plain","text":"Hello from a resource.","uri":"note://hello"}]})"));
            else
                reply(id, "error", Json::object({{"code", -32602}, {"message", "Unknown resource: " + uri}, {"data", Json::object({{"uri", uri}})}}));
        } else if (method == "prompts/list") {
            reply(id, "result", J(R"({"prompts":[{"arguments":[{"name":"topic","required":true}],"description":"Ask for a review of a topic.","name":"review"}]})"));
        } else if (method == "prompts/get" && p["name"].str() == "review") {
            const Json& topic = p["arguments"]["topic"];
            const std::string t = topic.is_string() ? topic.str() : topic.dump();
            reply(id, "result", Json::object({{"description", "Ask for a review of a topic."},
                                              {"messages", Json(Json::Array{Json::object({{"content", Json::object({{"text", "Please review " + t + " carefully."}, {"type", "text"}})},
                                                                                          {"role", "user"}})})}}));
        } else if (method == "prompts/get") {
            reply(id, "error", Json::object({{"code", -32602}, {"message", "Unknown prompt: " + p["name"].str()}}));
        } else {
            reply(id, "error", Json::object({{"code", -32601}, {"message", "Method not found"}, {"data", method}}));
        }
    }
    return 0;
}
