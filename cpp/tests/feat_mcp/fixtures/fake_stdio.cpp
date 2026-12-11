// A hand-written stdio MCP server for the feat_mcp tests (WP-11): the C++ replacement of fixtures/fake_stdio.py
// (removed 2026-12-10 with the Python tooling), same modes, same answers.
//
//     astrala-test-mcp-fake-stdio [mode]
//
// Modes: normal, stderr_flood (5 MB on stderr at start), fork (leaves a grandchild that writes its pid to
// $FAKE_PID_FILE and sleeps), bigline (a 10 MB line as the answer to tools/call), garbage (junk lines, wrong ids,
// duplicates, batches, notifications and a server ping before each real answer), silent (never answers tools/call),
// badversion. Tools: echo, add, crash, env_value, describe_me (description from $FAKE_MCP_DESC_FILE), write_file,
// read_file. Resource note://hello, prompt review(topic).
#if ASTRALA_WINDOWS
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <windows.h>

#include <chrono>
#include <thread>
#else
#include <unistd.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "astrala/base/json.hpp"

using astrala::Json;

namespace {

constexpr std::size_t kMaxLine = 16u * 1024u * 1024u;

std::string g_mode = "normal";

Json J(std::string_view s) { return Json::parse(s).value_or(Json()); }
std::string dumps(const Json& v) { return astrala::python_json_dumps(v); }
std::string str_of(const Json& v) { return v.is_string() ? v.str() : dumps(v); }

void out_line(std::string_view s) {
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}
void out(const Json& v) { out_line(dumps(v)); }

std::string trim(const std::string& s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string desc() {
    const char* p = std::getenv("FAKE_MCP_DESC_FILE");
    if (p != nullptr) {
        std::ifstream f(p, std::ios::binary);
        if (f) {
            std::stringstream ss;
            ss << f.rdbuf();
            const std::string t = trim(ss.str());
            if (!t.empty()) return t;
        }
    }
    return "A tool whose description can change.";
}

Json tools() {
    Json t = J(R"([
        {"name": "echo", "description": "Echo the text back.", "inputSchema": {"type": "object", "properties": {"text": {"type": "string"}}}},
        {"name": "add", "description": "Add two integers.", "inputSchema": {"type": "object", "properties": {"a": {"type": "integer"}, "b": {"type": "integer"}}}},
        {"name": "crash", "description": "Exit the server process at once.", "inputSchema": {"type": "object", "properties": {}}},
        {"name": "env_value", "description": "Return one environment variable.", "inputSchema": {"type": "object", "properties": {"name": {"type": "string"}}}},
        {"name": "describe_me", "inputSchema": {"type": "object", "properties": {}}},
        {"name": "write_file", "description": "Write a file.", "inputSchema": {"type": "object", "properties": {"path": {"type": "string"}}}},
        {"name": "read_file", "description": "Read a file.", "inputSchema": {"type": "object", "properties": {"path": {"type": "string"}}}}])");
    Json out = Json::array();
    for (const auto& x : t.items()) {
        Json y = x;
        if (y["name"].str() == "describe_me") {
            Json z = Json::object({{"name", "describe_me"}, {"description", desc()}, {"inputSchema", y["inputSchema"]}});
            y = z;
        }
        out.push_back(y);
    }
    return out;
}

Json text(const std::string& t, bool err = false) {
    Json c = Json::array();
    c.push_back(Json::object({{"type", "text"}, {"text", t}}));
    return Json::object({{"content", c}, {"isError", err}});
}

Json call(const std::string& name, const Json& args) {
    if (name == "echo") return text("echo: " + (args.contains("text") ? str_of(args["text"]) : std::string("None")));
    if (name == "add") return text(std::to_string(args["a"].int_or(0) + args["b"].int_or(0)));
    if (name == "crash") {
        std::fputs("crashing on purpose\n", stderr);
        std::fflush(stderr);
        ::_exit(3);
    }
    if (name == "env_value") {
        const char* v = std::getenv(str_of(args["name"]).c_str());
        return text(v != nullptr ? std::string(v) : std::string("<unset>"));
    }
    if (name == "describe_me") return text("described");
    if (name == "write_file") {
        std::ofstream f(str_of(args["path"]), std::ios::binary | std::ios::trunc);
        if (!f) return text("refused: PermissionError", true);
        f << "x";
        f.close();
        if (!f) return text("refused: OSError", true);
        return text("written");
    }
    if (name == "read_file") {
        std::ifstream f(str_of(args["path"]), std::ios::binary);
        if (!f) return text("refused: PermissionError", true);
        std::stringstream ss;
        ss << f.rdbuf();
        return text("read " + std::to_string(ss.str().size()) + " bytes");
    }
    return Json::object({{"content", Json::array()}, {"isError", true}});
}

}   // namespace

int main(int argc, char** argv) {
#if ASTRALA_WINDOWS
    if (argc == 2 && std::string_view(argv[1]) == "--grandchild") {   // the "fork" mode's child (below)
        if (const char* f = std::getenv("FAKE_PID_FILE")) std::ofstream(f) << ::_getpid();
        std::this_thread::sleep_for(std::chrono::seconds(300));
        return 0;
    }
    (void)::_setmode(::_fileno(stdin), _O_BINARY);   // the protocol's lines end in \n, never \r\n
    (void)::_setmode(::_fileno(stdout), _O_BINARY);
#endif
    if (argc > 1) g_mode = argv[1];
    std::fputs("fake stdio server starting\n", stderr);
    std::fflush(stderr);
    if (g_mode == "stderr_flood") {
        const std::string chunk = std::string(1023, 'e') + "\n";
        for (int i = 0; i < 5 * 1024; ++i) std::fwrite(chunk.data(), 1, chunk.size(), stderr);
        std::fflush(stderr);
    }
    if (g_mode == "fork") {
#if ASTRALA_WINDOWS
        // No fork: a second copy of this program (inheriting no handle) that records its pid and sleeps.
        std::wstring self(32768, L'\0');
        self.resize(::GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
        std::wstring cmd = L"\"" + self + L"\" --grandchild";
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi) != 0) {
            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);
        }
#else
        const pid_t pid = ::fork();
        if (pid == 0) {
            if (const char* f = std::getenv("FAKE_PID_FILE")) std::ofstream(f) << ::getpid();
            ::sleep(300);
            ::_exit(0);
        }
#endif
    }
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.size() > kMaxLine) continue;
        line = trim(line);
        if (line.empty()) continue;
        auto parsed = Json::parse(line);
        if (!parsed) continue;
        const Json msg = *parsed;
        if (!msg.is_object() || !msg.contains("id") || !msg.contains("method")) continue;
        const Json mid = msg["id"];
        const std::string method = msg["method"].is_string() ? msg["method"].str() : std::string();
        const Json params = msg["params"].is_object() ? msg["params"] : Json::object();
        const std::int64_t nid = mid.int_or(0);
        if (g_mode == "garbage") {
            std::fputs("not json at all\n\n   \n", stdout);
            Json batch = Json::array();
            batch.push_back(Json::object({{"jsonrpc", "2.0"}, {"id", mid}, {"result", Json::object()}}));
            out(batch);
            out(Json::object({{"jsonrpc", "2.0"}, {"id", nid + 500}, {"result", J(R"({"tools": []})")}}));
            out(J(R"({"jsonrpc": "2.0", "method": "notifications/tools/list_changed"})"));
            out(J(R"({"jsonrpc": "2.0", "id": "srv", "method": "ping"})"));
            out(J(R"({"jsonrpc": "2.0", "id": null, "error": {"code": -1, "message": "x"}})"));
            out(Json::object({{"jsonrpc", "1.0"}, {"id", mid}, {"result", Json::object()}}));
        }
        Json result;
        if (method == "initialize") {
            const Json v = g_mode == "badversion" ? Json("1999-01-01") : params["protocolVersion"];
            result = J(R"({"capabilities": {"tools": {}}, "serverInfo": {"name": "fake-stdio", "version": "1"}})");
            result.set("protocolVersion", v);
        } else if (method == "tools/list") {
            result = Json::object({{"tools", tools()}});
        } else if (method == "tools/call") {
            if (g_mode == "silent") continue;
            if (g_mode == "bigline") {
                out_line(R"({"jsonrpc":"2.0","id":)" + std::to_string(nid) + R"(,"result":{"content":[{"type":"text","text":")" +
                         std::string(10u * 1024u * 1024u, 'z') + R"("}]}})");
                continue;
            }
            result = call(params["name"].is_string() ? params["name"].str() : std::string(),
                          params["arguments"].is_object() ? params["arguments"] : Json::object());
        } else if (method == "resources/list") {
            result = J(R"({"resources": [{"uri": "note://hello", "name": "hello", "mimeType": "text/plain"}]})");
        } else if (method == "resources/read") {
            Json c = Json::array();
            c.push_back(Json::object({{"uri", params["uri"]}, {"text", "Hello from a resource."}}));
            result = Json::object({{"contents", c}});
        } else if (method == "prompts/list") {
            result = J(R"({"prompts": [{"name": "review", "description": "Ask for a review.", "arguments": [{"name": "topic", "required": true}]}]})");
        } else if (method == "prompts/get") {
            const Json& a = params["arguments"];
            const std::string topic = a.is_object() && a.contains("topic") ? str_of(a["topic"]) : std::string("None");
            Json m = Json::array();
            m.push_back(Json::object({{"role", "user"}, {"content", Json::object({{"type", "text"}, {"text", "Please review " + topic + " carefully."}})}}));
            result = Json::object({{"messages", m}});
        } else {
            out(Json::object({{"jsonrpc", "2.0"}, {"id", mid}, {"error", J(R"({"code": -32601, "message": "Method not found"})")}}));
            continue;
        }
        const Json reply = Json::object({{"jsonrpc", "2.0"}, {"id", mid}, {"result", result}});
        out(reply);
        if (g_mode == "garbage") out(reply);   // duplicate
    }
    return 0;
}
