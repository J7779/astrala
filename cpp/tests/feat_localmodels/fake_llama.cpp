// Fake llama-server for the feat_localmodels tests (never a real model; C++ port of the former fake_llama.py).
// Accepts llama-server's command line, needs the key from --api-key-file, answers /health, /props, a streamed
// /v1/chat/completions and /v1/embeddings.
//
// Misbehaviour comes from FAKE_LLAMA_MODE (environment) or a file "<model>.mode" next to the model file:
//   slow_start      /health answers 503 for 1.5 s
//   crash_start     exits with code 3 after writing an error line
//   crash_stream    dies after the first streamed chunk
//   hang_shutdown   ignores SIGTERM
//   wrong_port      listens on another port (never becomes healthy)
//   help            (argv has --help) prints an option table
//   grandchild      starts a `sleep` grandchild (pid printed as "grandchild <pid>") and ignores SIGTERM
//   probe           tries to write next to the runtime folder (the data folder) and to connect to 192.0.2.1:80,
//                   printing "probe write <ok|denied>" / "probe net <ok|denied|timeout>"
// With --rerank, POST /v1/rerank answers {"results": [{"index", "relevance_score"}]} in reverse input order with
// score = len(document) / 100 + (0.5 if the query occurs in the document).
#if !ASTRALA_WINDOWS
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "astrala/base/json.hpp"
#if !ASTRALA_WINDOWS
#include <sys/socket.h>
#ifndef SO_NOSIGPIPE
// Linux has no per-socket SIGPIPE switch (main() ignores SIGPIPE instead). mini_http.hpp (shared, not this
// library's) still asks for it; an unknown option number makes that one setsockopt fail harmlessly.
#define SO_NOSIGPIPE (-1)
#endif
#endif
#include "binary_stdio.hpp"
#include "mini_http.hpp"   // cpp/tests/mini_http.hpp (Windows: Winsock through tests/http/tsock.hpp)

#if !ASTRALA_WINDOWS
extern char** environ;
#endif

using astrala::Json;
namespace stdfs = std::filesystem;

namespace {

std::vector<std::string> g_argv;

// The last occurrence wins, as in llama.cpp's argument parser (never the last word as a name).
std::string arg(std::string_view name, std::string def = {}) {
    std::string out = std::move(def);
    for (std::size_t i = 1; i + 1 < g_argv.size(); ++i)
        if (g_argv[i] == name) out = g_argv[i + 1];
    return out;
}
bool has(std::string_view word) {
    for (std::size_t i = 1; i < g_argv.size(); ++i)
        if (g_argv[i] == word) return true;
    return false;
}

void say(const std::string& line) {
    const std::string s = line + "\n";
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fflush(stdout);
}

std::string read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string strip(std::string s) {
    const char* ws = " \t\r\n\f\v";
    s.erase(0, s.find_first_not_of(ws) == std::string::npos ? s.size() : s.find_first_not_of(ws));
    while (!s.empty() && std::string_view(ws).find(s.back()) != std::string_view::npos) s.pop_back();
    return s;
}

std::size_t py_len(std::string_view s) {   // code points of UTF-8 text
    std::size_t n = 0;
    for (char c : s) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    return n;
}

std::string dumps(const Json& v) { return astrala::python_json_dumps(v); }

#if !ASTRALA_WINDOWS
void ignoring_sigterm(int) {
    static const char msg[] = "ignoring SIGTERM\n";
    (void)!::write(1, msg, sizeof msg - 1);
}
#endif

std::string probe_net() {
    const int s = tsock::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return "denied";
#if ASTRALA_WINDOWS
    (void)tsock::set_nonblocking(s);
    constexpr int kPending = EAGAIN;   // a non-blocking Winsock connect in progress (WSAEWOULDBLOCK)
#else
    ::fcntl(s, F_SETFL, ::fcntl(s, F_GETFL) | O_NONBLOCK);
    constexpr int kPending = EINPROGRESS;
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(80);
    ::inet_pton(AF_INET, "192.0.2.1", &a.sin_addr);
    std::string out;
    if (tsock::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) {
        out = "ok";
    } else if (errno != kPending) {
        out = "denied";
    } else {
        tsock::PollFd p{s, POLLOUT, 0};
        if (tsock::poll(&p, 1, 1000) == 0) {
            out = "timeout";
        } else {
            int err = 0;
            tsock::socklen_type len = sizeof err;
            tsock::getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len);
            out = err == 0 ? "ok" : "denied";
        }
    }
    tsock::close(s);
    return out;
}

Json error_body(int code, std::string_view message, std::string_view type = {}) {
    Json e = Json::object({{"code", code}, {"message", std::string(message)}});
    if (!type.empty()) e.mutable_members()->emplace_back("type", std::string(type));
    return Json::object({{"error", e}});
}

void reply(mini_http::Conn& c, int code, const Json& obj) {
    c.send(code, dumps(obj), {{"Content-Type", "application/json"}});
}

}   // namespace

int main(int argc, char** argv) {
    g_argv.assign(argv, argv + argc);
    astrala::testing::binary_stdio();
    if (argc > 1 && std::string_view(argv[argc - 1]) == "--version") {   // as the llama-server of astrala-engine answers
        say("version: 1.1.1 (fake)");
        return 0;
    }
#if ASTRALA_WINDOWS   // no SIGPIPE; the "grandchild" mode's child (below) only waits to be killed
    if (argc == 2 && std::string_view(argv[1]) == "--sleep-forever")
        for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
#else
    ::signal(SIGPIPE, SIG_IGN);
#endif
#if !ASTRALA_WINDOWS
    {   // As llama.cpp b13805 does on every start: the config file of older builds is moved to the new folder.
        const char* xdg = std::getenv("XDG_CONFIG_HOME");
        const char* home = std::getenv("HOME");
        const stdfs::path config = xdg != nullptr && *xdg != '\0' ? stdfs::path(xdg) : stdfs::path(home != nullptr ? home : "") / ".config";
        std::error_code ec;
        if (stdfs::exists(config / "llama.cpp" / "config.ini", ec)) {
            stdfs::create_directories(config / "llama", ec);
            stdfs::rename(config / "llama.cpp" / "config.ini", config / "llama" / "config.ini", ec);
        }
    }
#endif
    if (has("--help")) {
        std::fputs("----- common params -----\n"
                   "-c,    --ctx-size N                     size of the prompt context\n"
                   "-np,   --parallel N                     number of parallel sequences\n"
                   "--kv-unified-per-slot N                 context limit per parallel slot\n"
                   "-kvu,  --kv-unified, -no-kvu, --no-kv-unified\n"
                   "                                        use single unified KV buffer\n"
                   "--kv-unified-preempt, --no-kv-unified-preempt\n"
                   "                                        pause the newest request when the KV cache is full\n"
                   "--mlock                                  force system to keep model in RAM\n"
                   "--mmproj FILE                            path to a multimodal projector file\n"
                   "-m,    --model FNAME                     model path\n"
                   "--offline                                Offline mode\n"
                   "--no-webui                               Disable the Web UI\n"
                   "--jinja, --no-jinja                      use jinja template\n\n",
                   stdout);
        std::fflush(stdout);
        return 0;
    }
    std::string model = arg("--model");
    if (model.empty()) model = arg("-m");
    std::string mode;
    if (const char* m = std::getenv("FAKE_LLAMA_MODE")) mode = m;
    if (stdfs::exists(model + ".mode")) {
        const std::string m = strip(read_file(model + ".mode"));
        if (!m.empty()) mode = m;
    }
    const std::string key_file = arg("--api-key-file");
    const std::string key = strip(read_file(key_file));
    int port = std::atoi(arg("--port", "0").c_str());
    const std::string alias = arg("--alias");
    bool alias_given = false;   // Python: arg("--alias") is None when absent
    for (std::size_t i = 1; i + 1 < g_argv.size(); ++i) alias_given = alias_given || g_argv[i] == "--alias";
    // As llama-server: /props reports what one slot may use.
    long long ctx = std::atoll(arg("--ctx-size", "4096").c_str());
    if (has("--kv-unified-per-slot")) ctx = std::min(ctx, std::atoll(arg("--kv-unified-per-slot").c_str()));
    const long long slots = std::atoll(arg("--parallel", "4").c_str());
    Json args = Json::array();
    for (std::size_t i = 1; i < g_argv.size(); ++i) args.mutable_items()->push_back(Json(g_argv[i]));
    say("fake llama-server model=" + model + " mode=" + mode + " argv=" + dumps(args));
    if (mode == "crash_start") {
        say("E main: failed to load model 'broken.gguf'");
        return 3;
    }
    if (mode.find("probe") != std::string::npos) {
        const stdfs::path target = stdfs::absolute(key_file).parent_path().parent_path() / "probe.txt";
        {
            std::ofstream f(target);
            f << "x";
            f.flush();
            say(f ? "probe write ok" : "probe write denied");
        }
        say("probe net " + probe_net());
    }
    if (mode.find("grandchild") != std::string::npos) {
#if ASTRALA_WINDOWS
        // No /bin/sleep: a second copy of this program that sleeps until it is killed. No SIGTERM to ignore.
        std::wstring self(32768, L'\0');
        self.resize(::GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
        std::wstring cmd = L"\"" + self + L"\" --sleep-forever";
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi) != 0) {
            say("grandchild " + std::to_string(pi.dwProcessId));
            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);
        }
    }
#else
        pid_t g = 0;
        char a0[] = "/bin/sleep";
        char a1[] = "300";
        char* gargv[] = {a0, a1, nullptr};
        if (::posix_spawn(&g, "/bin/sleep", nullptr, nullptr, gargv, environ) == 0) say("grandchild " + std::to_string(g));
        ::signal(SIGTERM, ignoring_sigterm);
    }
    if (mode == "hang_shutdown") ::signal(SIGTERM, ignoring_sigterm);
#endif
    if (mode == "wrong_port") port = 0;   // any free one: the next port up may belong to another program
    const auto started = std::chrono::steady_clock::now();
    const bool rerank = has("--rerank");
    const bool vision = has("--mmproj");

    mini_http::Server srv(static_cast<std::uint16_t>(port), [&](const mini_http::Request& q, mini_http::Conn& c) {
        auto authed = [&] {
            if (q.header("authorization") != "Bearer " + key) {
                reply(c, 401, error_body(401, "Invalid API Key", "authentication_error"));
                return false;
            }
            return true;
        };
        if (q.method == "GET") {
            if (q.target == "/health") {
                if (mode == "slow_start" && std::chrono::steady_clock::now() - started < std::chrono::milliseconds(1500))
                    return reply(c, 503, error_body(503, "Loading model"));
                return reply(c, 200, Json::object({{"status", "ok"}}));
            }
            if (!authed()) return;
            if (q.target == "/props")
                return reply(c, 200, Json::object({{"default_generation_settings", Json::object({{"n_ctx", ctx}})},
                                                   {"model_alias", alias_given ? Json(alias) : Json()},
                                                   {"total_slots", slots}, {"modalities", Json::object({{"vision", vision}})}}));
            return reply(c, 404, error_body(404, "File Not Found"));
        }
        if (q.method != "POST") return reply(c, 404, error_body(404, "File Not Found"));
        Json body = q.body.empty() ? Json::object() : Json::parse(q.body).value_or(Json::object());
        if (!authed()) return;
        if (q.target == "/v1/rerank" && rerank) {
            const std::string query = body["query"].str();
            Json res = Json::array();
            const auto& docs = body["documents"].items();
            for (std::size_t i = docs.size(); i-- > 0;) {
                const std::string d = docs[i].str();
                const double score = static_cast<double>(py_len(d)) / 100 + (d.find(query) != std::string::npos ? 0.5 : 0.0);
                res.mutable_items()->push_back(Json::object({{"index", static_cast<long long>(i)}, {"relevance_score", score}}));
            }
            return reply(c, 200, Json::object({{"results", res}}));
        }
        if (q.target == "/v1/embeddings") {
            Json data = Json::array();
            const auto& inp = body["input"].items();
            for (std::size_t i = 0; i < inp.size(); ++i)
                data.mutable_items()->push_back(Json::object({{"index", static_cast<long long>(i)},
                                                              {"embedding", Json(Json::Array{Json(static_cast<double>(py_len(inp[i].str()))), Json(1.0)})}}));
            return reply(c, 200, Json::object({{"data", data}}));
        }
        if (q.target != "/v1/chat/completions") return reply(c, 404, error_body(404, "File Not Found"));
        const Json& msgs = body["messages"].items().empty() ? Json() : body["messages"].items().back();
        const Json last = msgs["content"];
        c.head(200, {{"Content-Type", "text/event-stream"}}, std::nullopt);
        c.close_after();
        auto delta = [](Json d) { return Json::object({{"choices", Json(Json::Array{Json::object({{"index", 0}, {"delta", std::move(d)}})})}}); };
        auto ev = [&](const Json& obj) { return c.write("data: " + dumps(obj) + "\n\n"); };
        ev(delta(Json::object({{"reasoning_content", "hmm"}})));
        if (mode == "crash_stream") ::_exit(9);
        for (const Json& word : {Json("echo:"), Json(" "), last}) ev(delta(Json::object({{"content", word}})));
        if (!body["tools"].items().empty()) {
            ev(delta(Json::object({{"tool_calls", Json(Json::Array{Json::object({{"index", 0}, {"id", "c1"},
                                                                                  {"function", Json::object({{"name", "get"}, {"arguments", "{\"a\""}})}})})}})));
            ev(delta(Json::object({{"tool_calls", Json(Json::Array{Json::object({{"index", 0}, {"function", Json::object({{"arguments", ": 1}"}})}})})}})));
        }
        ev(Json::object({{"choices", Json(Json::Array{Json::object({{"index", 0}, {"delta", Json::object()}, {"finish_reason", "stop"}})})},
                         {"usage", Json::object({{"prompt_tokens", 5}, {"completion_tokens", 3}})},
                         {"timings", Json::object({{"predicted_per_second", 42.5}, {"cache_n", 2}})}}));
        c.write("data: [DONE]\n\n");
    });
    if (!srv.ok()) {
        say("E main: could not bind the port");
        return 1;
    }
    srv.start();
    for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
}
