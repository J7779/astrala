// `astrala-mcp-stdio`: port of tools/astrala_mcp_stdio.py (stdin lines -> POST <ASTRALA_URL>/v1/mcp -> stdout).
//
// Same as Python: ASTRALA_URL (default http://127.0.0.1:8080, trailing '/' removed), ASTRALA_API_KEY must start with
// "ak_" (else exit 2 with the same message), blank lines and lines that are not JSON are skipped, every JSON line is
// POSTed as sent (stripped), messages without "id" (notifications) get no answer, an answer that is not a JSON-RPC
// 2.0 object becomes {"jsonrpc": "2.0", "id": <id>, "error": {"code": -32000, "message": "Astrala answered HTTP
// <status>: <error or detail>[:300]"}}, unreachable server -> status 0 and a diagnostic on stderr, answers written
// as json.dumps (", " / ": " separators, ASCII escapes), exit 0 when stdin ends.
//
// Deliberate differences (refusals Python did not make):
//   * a URL that is not http(s), carries user info, or is plain http to a host that is not loopback is refused
//     (exit 2) before anything is sent: Python sent the key over plain http to any host;
//   * redirects are never followed (urllib followed 301/302/303 to any host WITH the Authorization header); a 3xx
//     answer is handled like any other non-JSON-RPC answer;
//   * a stdin line over 16 MB is skipped (with a note on stderr), an answer over 16 MB becomes an error answer;
//   * invalid UTF-8 on stdin skips that line (Python stopped with a UnicodeDecodeError);
//   * stdout closed by the client ends the bridge with exit 0 (Python: BrokenPipeError traceback).
#include "astrala/clitools/mcp_stdio.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <format>
#include "fdio.hpp"

#include "astrala/base/text.hpp"
#include "astrala/netclient/client.hpp"

namespace astrala::clitools::mcp_stdio {

namespace {

constexpr std::string_view kUserAgent = "astrala-mcp-stdio/1";
constexpr std::size_t kReadChunk = 64 * 1024;

constexpr std::string_view kHelp =
    "usage: astrala-mcp-stdio\n\n"
    "stdio shim for MCP clients that only launch local commands (e.g. Claude Desktop): proxies each JSON-RPC message\n"
    "read from stdin to Astrala's MCP endpoint (POST <ASTRALA_URL>/v1/mcp) and writes the answer to stdout.\n\n"
    "    ASTRALA_URL=http://127.0.0.1:8080 ASTRALA_API_KEY=ak_... astrala-mcp-stdio\n\n"
    "The key is read from the environment and never printed. Diagnostics go to stderr.\n";

// Splits stdin into lines at "\n", "\r\n" and "\r" (Python's universal newlines). A line longer than the limit is
// dropped whole (`on_line` is told with oversized = true once, at its end).
class Lines {
public:
    template <class F>
    void feed(std::string_view chunk, F&& on_line) {
        for (const char ch : chunk) {
            if (after_cr_ && ch == '\n') {
                after_cr_ = false;
                continue;
            }
            after_cr_ = false;
            if (ch == '\n' || ch == '\r') {
                after_cr_ = ch == '\r';
                emit(on_line);
                continue;
            }
            if (oversized_) continue;
            if (line_.size() >= kMaxMessageBytes) {
                oversized_ = true;
                wipe_string(line_);
                continue;
            }
            line_.push_back(ch);
        }
    }
    template <class F>
    void finish(F&& on_line) {
        if (!line_.empty() || oversized_) emit(on_line);
    }

private:
    template <class F>
    void emit(F&& on_line) {
        on_line(std::string_view(line_), oversized_);
        line_.clear();
        oversized_ = false;
    }
    std::string line_;
    bool oversized_ = false;
    bool after_cr_ = false;
};

struct Answer {
    int status = 0;
    std::string body;
    std::optional<std::string> local_error;   // our own error text (oversized answer)
};

}   // namespace

int run(std::span<const std::string> args, const Env& env, const Io& io, const Seams& seams) {
    for (const auto& a : args) {
        if (a == "-h" || a == "--help") {
            (void)write_fd(io.out, kHelp);
            return 0;
        }
    }
    std::string base = env.get("ASTRALA_URL").value_or("");
    if (base.empty()) base = std::string(kDefaultUrl);
    while (base.ends_with('/')) base.pop_back();
    Secret key(env.get("ASTRALA_API_KEY").value_or(""));
    if (!key.value().starts_with("ak_")) {
        (void)write_fd(io.err, "astrala-mcp: set ASTRALA_API_KEY to a personal API key (ak_...)\n");
        return 2;
    }
    const UrlParts u = parse_url(base);
    if ((u.scheme != "http" && u.scheme != "https") || u.hostname.empty() || base.find_first_of("?#") != std::string::npos ||
        u.netloc.find('@') != std::string::npos) {
        (void)write_fd(io.err, std::format("astrala-mcp: ASTRALA_URL is not a server URL: {}\n", terminal_safe(url_for_message(base))));
        return 2;
    }
    if (u.scheme != "https" && !is_loopback_host(u.hostname)) {
        (void)write_fd(io.err, "astrala-mcp: refusing to send the API key over plain http to a remote server. Use https.\n");
        return 2;
    }
    if (!header_safe_secret(key.value())) {
        (void)write_fd(io.err, "astrala-mcp: ASTRALA_API_KEY contains characters that cannot be sent.\n");
        return 2;
    }
    const std::string url = base + "/v1/mcp";
    netclient::ClientOptions copt;
    copt.user_agent = std::string(kUserAgent);
    copt.resolver = seams.resolver;
    copt.test = seams.net;
    const netclient::Client client(netclient::Policy::local_owner(), copt);
    netclient::Limits lim;
    lim.max_body = kMaxAnswerBytes;
    lim.truncate_oversize = false;
    lim.follow_redirects = false;
    lim.max_redirects = 0;
    lim.connect_timeout = std::chrono::seconds(kTimeoutSeconds);
    lim.total_timeout = std::chrono::milliseconds(0);
    lim.stall = {1, std::chrono::seconds(kTimeoutSeconds)};

    auto post = [&](std::string_view line) -> Answer {
        netclient::Request req;
        req.method = "POST";
        req.url = url;
        req.headers = {{"Content-Type", "application/json"},
                       {"Accept", "application/json, text/event-stream"},
                       {"Authorization", "Bearer " + key.value()}};
        req.body = std::string(line);
        auto r = client.fetch(req, lim);
        std::string auth = std::move(req.headers.back().value);
        wipe_string(auth);
        if (r) return Answer{r->status, std::move(r->body), std::nullopt};
        if (r.error().code == "limit")
            return Answer{0, {}, std::format("Astrala's answer is larger than {} MB.", kMaxAnswerBytes / (1024 * 1024))};
        (void)write_fd(io.err, std::format("astrala-mcp: cannot reach {}: {}\n", terminal_safe(url_for_message(url)),
                                           terminal_safe(r.error().message)));
        return Answer{};
    };

    bool out_open = true;
    auto handle = [&](std::string_view raw, bool oversized) {
        if (!out_open) return;
        if (oversized) {
            (void)write_fd(io.err, std::format("astrala-mcp: skipped a message larger than {} MB\n", kMaxMessageBytes / (1024 * 1024)));
            return;
        }
        const std::string_view line = py_strip(raw);
        if (line.empty()) return;
        auto msg = Json::parse(line);
        if (!msg) return;
        const Answer ans = post(line);
        if (!msg->is_object() || !msg->contains("id")) return;   // notifications get no answer
        std::optional<Json> out;
        if (!ans.body.empty()) {
            if (auto j = Json::parse(ans.body)) out = std::move(*j);
        }
        const bool rpc = out && out->is_object() && (*out)["jsonrpc"].is_string() && (*out)["jsonrpc"].str() == "2.0";
        if (!rpc) {
            std::string message;
            if (ans.local_error) {
                message = *ans.local_error;
            } else {
                std::string detail;
                if (out && out->is_object()) {
                    const Json& d = (*out)["error"].truthy() ? (*out)["error"] : (*out)["detail"];
                    if (d.truthy()) detail = py_str(d);
                }
                message = std::format("Astrala answered HTTP {}: {}", ans.status, first_code_points(detail, kMaxDetail));
            }
            out = Json::object({{"jsonrpc", "2.0"},
                                {"id", (*msg)["id"]},
                                {"error", Json::object({{"code", kRpcServerError}, {"message", std::move(message)}})}});
        }
        if (!write_fd(io.out, python_json_dumps(*out) + "\n")) out_open = false;
    };

    Lines lines;
    std::array<char, kReadChunk> buf{};
    while (out_open) {
        const auto n = fdio::read_fd(io.in, buf.data(), buf.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        lines.feed(std::string_view(buf.data(), static_cast<std::size_t>(n)), handle);
    }
    if (out_open) lines.finish(handle);
    return 0;
}

}   // namespace astrala::clitools::mcp_stdio
