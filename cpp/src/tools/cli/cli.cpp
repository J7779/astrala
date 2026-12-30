// `astrala` command-line client. Port of tools/astrala_cli.py (commands run/models/chats/status, flags, output
// formats text/json/stream-json, exit codes 0/1/2/3/4/130, ASTRALA_URL / ASTRALA_API_KEY / key file).
//
// Deliberate differences from the Python program (all refusals that Python did not make, or crashes it had):
//   * a 3xx answer is never followed and is a refusal (exit 1), in API calls and in the event stream;
//   * an answer that is not a JSON object, a run id that is not [A-Za-z0-9_-]{1,128}, an event that is not a JSON
//     object, an answer over 16 MB or an event line over 4 MB end the program with exit 1 instead of a traceback;
//   * a buffered API call stalls out after 4 x --timeout without a byte and ends after 10 x --timeout (at least
//     5 s); the event stream reconnects after max(4 x --timeout, 45 s) without a byte (the server sends a
//     keep-alive every 15 s). Python waited forever (read=None);
//   * user info in the server URL (user:password@) and a URL with '?' or '#' are refused (exit 2);
//   * a key file must be a regular file of at most 64 KB; a key that cannot be sent as a header is refused (exit 2);
//   * --key-file cannot be abbreviated, and an unrecognised option is echoed without its value;
//   * text from the server written to stderr (and to stdout when it is a terminal) has control characters replaced.
#include "astrala/clitools/cli.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <expected>
#include <filesystem>
#include <format>
#include <mutex>
#if ASTRALA_WINDOWS
#include <io.h>

#include "astrala/base/fs.hpp"
#include "fileio.hpp"   // cpp/src/http
#else
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "fdio.hpp"

#include "args.hpp"
#include "astrala/base/text.hpp"
#include "astrala/netclient/sse.hpp"

namespace astrala::clitools::cli {

namespace {

using namespace std::chrono_literals;
using Ms = std::chrono::milliseconds;

constexpr std::string_view kProg = "astrala-cli";
constexpr std::string_view kUserAgent = "astrala-cli/1";
constexpr double kMinBufferedTotalSeconds = 5;
constexpr Ms kCancelTimeout{10'000};
constexpr std::size_t kStdinChunk = 64 * 1024;

struct Failure {
    std::string message;
    int code = kExitFail;
};
template <class T>
using Out = std::expected<T, Failure>;

Failure interrupted() { return Failure{"", kExitCancel}; }
Failure broken_pipe() { return Failure{"", -1}; }   // stdout's reader went away: exit 0 (Python BrokenPipeError)

Ms seconds(double s) { return Ms(static_cast<long long>(std::ceil(s * 1000.0))); }

std::string lower(std::string_view s) {
    std::string o;
    o.reserve(s.size());
    for (const char c : s) o.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
    return o;
}

struct Output {
    const Io& io;
    bool out_is_tty;
    // stdout; false = the reader is gone
    [[nodiscard]] bool out(std::string_view s) const { return write_fd(io.out, out_is_tty ? terminal_safe(s) : std::string(s)); }
    // stderr diagnostics: always terminal-safe; a failing stderr is ignored (Python would not notice either)
    void err(std::string_view s) const { (void)write_fd(io.err, terminal_safe(s)); }
};

// ------------------------------------------------------------------ key and URL

std::string home_dir(const Env& env) {
#if ASTRALA_WINDOWS
    // ntpath.expanduser: USERPROFILE, else HOMEDRIVE + HOMEPATH.
    if (auto h = env.get("USERPROFILE"); h && !h->empty()) return *h;
    const auto drive = env.get("HOMEDRIVE"), path = env.get("HOMEPATH");
    if (path && !path->empty()) return drive.value_or("") + *path;
    return "~";
#else
    if (auto h = env.get("HOME"); h && !h->empty()) return *h;
    std::array<char, 4096> buf{};
    passwd pw{};
    passwd* res = nullptr;
    if (getpwuid_r(getuid(), &pw, buf.data(), buf.size(), &res) == 0 && res != nullptr && res->pw_dir != nullptr)
        return std::string(res->pw_dir);
    return "~";
#endif
}

// os.path.expanduser
std::string expand_user(std::string_view p, const Env& env) {
    if (!p.starts_with('~')) return std::string(p);
#if ASTRALA_WINDOWS
    // ntpath.expanduser: "~" up to the first '/' or '\\'; "~user" is the profile folder's sibling of that name.
    const auto sep = p.find_first_of("/\\");
    const std::string_view user = p.substr(1, sep == std::string_view::npos ? std::string_view::npos : sep - 1);
    std::string home = home_dir(env);
    if (home == "~") return std::string(p);
    if (!user.empty()) {
        const auto cut = home.find_last_of("/\\");
        home = (cut == std::string::npos ? std::string() : home.substr(0, cut + 1)) + std::string(user);
    }
    return sep == std::string_view::npos ? home : home + std::string(p.substr(sep));
#else
    const auto slash = p.find('/');
    const std::string_view user = p.substr(1, slash == std::string_view::npos ? std::string_view::npos : slash - 1);
    std::string home;
    if (user.empty()) {
        home = home_dir(env);
    } else {
        std::array<char, 4096> buf{};
        passwd pw{};
        passwd* res = nullptr;
        const std::string name(user);
        if (getpwnam_r(name.c_str(), &pw, buf.data(), buf.size(), &res) != 0 || res == nullptr || res->pw_dir == nullptr)
            return std::string(p);
        home = res->pw_dir;
    }
    while (home.size() > 1 && home.ends_with('/')) home.pop_back();
    return slash == std::string_view::npos ? home : home + std::string(p.substr(slash));
#endif
}

// os.path.abspath(os.path.expanduser(p))
std::string absolute_path(std::string_view p, const Env& env) {
#if ASTRALA_WINDOWS
    const std::string expanded = expand_user(p, env);
    std::filesystem::path path(std::u8string(expanded.begin(), expanded.end()));   // UTF-8, not the ANSI code page
    if (path.is_relative()) {
        std::error_code ec;
        path = std::filesystem::current_path(ec) / path;
    }
    const auto u8 = path.lexically_normal().u8string();
    std::string s(u8.begin(), u8.end());
    while (s.size() > 3 && (s.ends_with('/') || s.ends_with('\\'))) s.pop_back();
    return s;
#else
    std::filesystem::path path(expand_user(p, env));
    if (path.is_relative()) {
        std::error_code ec;
        path = std::filesystem::current_path(ec) / path;
    }
    std::string s = path.lexically_normal().string();
    while (s.size() > 1 && s.ends_with('/')) s.pop_back();
    return s;
#endif
}

// read_key(): $ASTRALA_API_KEY (stripped), else the key file. nullopt = no key.
Out<std::optional<Secret>> read_key(const std::optional<std::string>& key_file, const Env& env) {
    if (auto e = env.get("ASTRALA_API_KEY")) {
        Secret s(std::string(py_strip(*e)));
        wipe_string(*e);
        if (!s.empty()) {
            if (!header_safe_secret(s.value()))
                return std::unexpected(Failure{"The API key in ASTRALA_API_KEY contains characters that cannot be sent.", kExitUsage});
            return std::optional<Secret>(std::move(s));
        }
    }
    const std::string path = key_file ? expand_user(*key_file, env) : expand_user("~/.config/astrala/api_key", env);
    const std::string shown = terminal_safe(path);
#if ASTRALA_WINDOWS
    // The same checks: a regular file (links followed, as stat does), not readable by other accounts (the permission
    // bits astrala::fs reads back from the DACL), at most kMaxKeyFileBytes.
    const std::filesystem::path wpath(std::u8string(path.begin(), path.end()));
    std::error_code exists_ec;
    if (!std::filesystem::exists(wpath, exists_ec)) {
        if (key_file) return std::unexpected(Failure{std::format("Key file not found: {}", shown), kExitUsage});
        return std::optional<Secret>();
    }
    if (std::filesystem::is_directory(wpath, exists_ec))   // cannot even be opened as a file
        return std::unexpected(Failure{std::format("{} is not a regular file.", shown), kExitUsage});
    const int fd = fileio::open_read(wpath, false);
    if (fd < 0) return std::unexpected(Failure{std::format("Cannot read the key file {}.", shown), kExitUsage});
    struct Closer {
        int fd;
        ~Closer() { ::_close(fd); }
    } closer{fd};
    fileio::FileStat fst;
    if (!fileio::stat_fd(fd, fst) || !fst.regular)
        return std::unexpected(Failure{std::format("{} is not a regular file.", shown), kExitUsage});
    const auto final_path = fileio::final_path(fd);
    const auto mode = fs::get_mode(final_path.value_or(wpath));
    if (!mode || (*mode & 077) != 0)
        return std::unexpected(Failure{std::format("{} can be read by other users. Run: chmod 600 {}", shown, shown), kExitUsage});
    if (fst.size > kMaxKeyFileBytes)
#else
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
        if (key_file) return std::unexpected(Failure{std::format("Key file not found: {}", shown), kExitUsage});
        return std::optional<Secret>();
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return std::unexpected(Failure{std::format("Cannot read the key file {}.", shown), kExitUsage});
    struct Closer {
        int fd;
        ~Closer() { ::close(fd); }
    } closer{fd};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
        return std::unexpected(Failure{std::format("{} is not a regular file.", shown), kExitUsage});
    if ((st.st_mode & (S_IRWXG | S_IRWXO)) != 0)
        return std::unexpected(Failure{std::format("{} can be read by other users. Run: chmod 600 {}", shown, shown), kExitUsage});
    if (st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) > kMaxKeyFileBytes)
#endif
        return std::unexpected(Failure{std::format("{} is larger than {} KB.", shown, kMaxKeyFileBytes / 1024), kExitUsage});
    std::string text(kMaxKeyFileBytes + 1, '\0');
    std::size_t got = 0;
    while (got < text.size()) {
        const auto n = fdio::read_fd(fd, text.data() + got, text.size() - got);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            wipe_string(text);
            return std::unexpected(Failure{std::format("Cannot read the key file {}.", shown), kExitUsage});
        }
        if (n == 0) break;
        got += static_cast<std::size_t>(n);
    }
    if (got > kMaxKeyFileBytes) {
        wipe_string(text);
        return std::unexpected(Failure{std::format("{} is larger than {} KB.", shown, kMaxKeyFileBytes / 1024), kExitUsage});
    }
    Secret key(std::string(py_strip(std::string_view(text).substr(0, got))));
    wipe_string(text);
    if (key.empty()) return std::optional<Secret>();
    if (!header_safe_secret(key.value()))
        return std::unexpected(Failure{std::format("The API key in {} contains characters that cannot be sent.", shown), kExitUsage});
    return std::optional<Secret>(std::move(key));
}

// ------------------------------------------------------------------ HTTP

class Conn {
public:
    Conn(std::string base, std::optional<Secret> key, double timeout, std::stop_token stop, const Seams& seams)
        : base_(std::move(base)), key_(std::move(key)), timeout_(timeout), stop_(std::move(stop)),
          client_(netclient::Policy::local_owner(), options(seams)) {}

    [[nodiscard]] const std::string& base() const noexcept { return base_; }
    [[nodiscard]] std::stop_token stop() const { return stop_; }

    // call(): one buffered request; the answer must be a JSON object.
    Out<Json> call(std::string_view method, std::string_view path, const std::optional<Json>& body,
                   std::optional<std::stop_token> stop = std::nullopt, std::optional<Ms> total = std::nullopt) const {
        netclient::Request req;
        req.method = std::string(method);
        req.url = base_ + std::string(path);
        req.headers = headers();
        if (body) {
            req.headers.push_back({"Content-Type", "application/json"});
            req.body = body->dump();
        }
        netclient::Limits lim;
        lim.max_body = kMaxResponseBytes;
        lim.truncate_oversize = false;
        lim.follow_redirects = false;
        lim.max_redirects = 0;
        lim.connect_timeout = seconds(timeout_);
        lim.total_timeout = total.value_or(seconds(std::max(10 * timeout_, kMinBufferedTotalSeconds)));
        lim.stall = {1, seconds(std::max(4 * timeout_, 1.0))};
        auto r = client_.fetch(req, lim, stop.value_or(stop_));
        if (!r) return std::unexpected(transport(r.error()));
        return check(r->status, r->body);
    }

    // check(): 401 -> exit 4; >= 400 -> "Server refused"; 3xx -> refused (never followed); else a JSON object.
    static Out<Json> check(int status, std::string_view body) {
        if (status == 401) return std::unexpected(Failure{"Not signed in: set ASTRALA_API_KEY or a key file (see --help).", kExitAuth});
        if (status >= 400) {
            std::string detail;
            auto j = Json::parse(body);
            if (j && j->is_object()) detail = py_str((*j)["detail"]);
            else detail = std::string(first_code_points(astrala::text::repair_utf8(body), kMaxErrorDetail));
            const int code = status == 403 && lower(detail).find("key") != std::string::npos ? kExitAuth : kExitFail;
            return std::unexpected(Failure{std::format("Server refused ({}): {}", status, detail), code});
        }
        if (status >= 300)
            return std::unexpected(Failure{std::format("The server answered with a redirect ({}); it is not followed.", status), kExitFail});
        auto j = Json::parse(body);
        if (!j || !j->is_object()) return std::unexpected(Failure{"The server's answer is not a JSON object.", kExitFail});
        return std::move(*j);
    }

    [[nodiscard]] Failure transport(const Error& e) const {
        if (e.code == "cancelled") return interrupted();
        if (e.code == "limit") return Failure{std::format("The server's answer is larger than {} MB.", kMaxResponseBytes / (1024 * 1024)), kExitFail};
        std::string_view cls = "ConnectError";
        if (e.code == "timeout" || e.code == "stalled") cls = "ReadTimeout";
        else if (e.code == "invalid") cls = "RemoteProtocolError";
        return Failure{std::format("Cannot reach Astrala at {}/: {}", terminal_safe(url_for_message(base_)), cls), kExitConn};
    }

    [[nodiscard]] std::vector<netclient::Header> headers() const {
        std::vector<netclient::Header> h{{"Accept", "application/json"}};
        if (key_) h.push_back({"Authorization", "Bearer " + key_->value()});
        return h;
    }

    [[nodiscard]] const netclient::Client& client() const noexcept { return client_; }
    [[nodiscard]] double timeout() const noexcept { return timeout_; }

private:
    static netclient::ClientOptions options(const Seams& seams) {
        netclient::ClientOptions o;
        o.user_agent = std::string(kUserAgent);
        o.resolver = seams.resolver;
        o.test = seams.net;
        return o;
    }
    std::string base_;
    std::optional<Secret> key_;
    double timeout_;
    std::stop_token stop_;
    netclient::Client client_;
};

// ------------------------------------------------------------------ commands

Out<int> cmd_models(const Conn& c, const Args& a, const Output& o) {
    auto r = c.call("GET", "/api/models", std::nullopt);
    if (!r) return std::unexpected(r.error());
    Json rows = Json::array();
    for (const auto& m : (*r)["models"].items())
        if (!m["embedding"].truthy()) rows.push_back(m);
    std::string text;
    if (a.output_format == "text") {
        for (const auto& m : rows.items()) text += py_str(m["id"]) + (m["loaded"].truthy() ? "  (loaded)" : "") + "\n";
    } else {
        text = python_json_dumps(rows, {.ensure_ascii = false}) + "\n";
    }
    if (!o.out(text)) return std::unexpected(broken_pipe());
    return kExitOk;
}

std::string local_time(double t) {
    if (!std::isfinite(t) || std::fabs(t) > 1e11) t = 0;
    const auto secs = static_cast<std::time_t>(std::floor(t));
    std::tm tm{};
#if ASTRALA_WINDOWS
    if (localtime_s(&tm, &secs) != 0) return "1970-01-01 00:00";
#else
    if (localtime_r(&secs, &tm) == nullptr) return "1970-01-01 00:00";
#endif
    std::array<char, 64> buf{};
    const std::size_t n = std::strftime(buf.data(), buf.size(), "%Y-%m-%d %H:%M", &tm);
    return std::string(buf.data(), n);
}

Out<int> cmd_chats(const Conn& c, const Args& a, const Output& o) {
    const long long limit = std::clamp(a.limit, 1LL, 500LL);
    auto r = c.call("GET", std::format("/api/chats?limit={}", limit), std::nullopt);
    if (!r) return std::unexpected(r.error());
    const Json& rows = (*r)["chats"];
    std::string text;
    if (a.output_format == "text") {
        for (const auto& ch : rows.items()) {
            const Json& title = ch["title"];
            text += std::format("{}  {}  {}\n", py_str(ch["id"]), local_time(ch["updated"].double_or(0)),
                                title.truthy() ? py_str(title) : std::string());
        }
    } else {
        text = python_json_dumps(rows.is_null() ? Json::array() : rows, {.ensure_ascii = false}) + "\n";
    }
    if (!o.out(text)) return std::unexpected(broken_pipe());
    return kExitOk;
}

Out<int> cmd_status(const Conn& c, const Args& a, const Output& o) {
    auto r = c.call("GET", "/api/status", std::nullopt);
    if (!r) return std::unexpected(r.error());
    Json st = std::move(*r);
    auto runs = c.call("GET", "/api/runs/updates?since=0", std::nullopt);
    if (!runs && runs.error().code == kExitCancel && runs.error().message.empty()) return std::unexpected(runs.error());
    if (runs) st.set("runs", Json::object({{"active", (*runs)["active"]}, {"pending_approvals", (*runs)["pending"]}}));
    std::string text;
    if (a.output_format == "text") {
        for (const std::string_view k : {"version", "mode", "default_model", "model"}) {
            const Json& v = st[k];
            if (v.is_null()) continue;
            text += std::format("{}: {}\n", k, v.is_object() ? python_json_dumps(v) : py_str(v));
        }
        if (st.contains("runs"))
            text += std::format("runs: {} active, {} waiting for approval\n", py_str(st["runs"]["active"]),
                                py_str(st["runs"]["pending_approvals"]));
    } else {
        text = python_json_dumps(st, {.ensure_ascii = false}) + "\n";
    }
    if (!o.out(text)) return std::unexpected(broken_pipe());
    return kExitOk;
}

Out<std::string> build_prompt(const Args& a, const Io& io, std::stop_token stop) {
    std::string words;
    for (const auto& w : a.prompt) words += (words.empty() ? "" : " ") + w;
    const std::string prompt(py_strip(words));
    std::string piped;
    if (!fdio::is_tty(io.in)) {
        std::string data;
        std::array<char, kStdinChunk> buf{};
        while (data.size() <= kMaxStdin) {
            const auto n = fdio::read_fd(io.in, buf.data(), std::min(buf.size(), kMaxStdin + 1 - data.size()));
            if (n < 0 && errno == EINTR) {
                if (stop.stop_requested()) return std::unexpected(interrupted());
                continue;
            }
            if (n <= 0) break;
            data.append(buf.data(), static_cast<std::size_t>(n));
        }
        if (data.size() > kMaxStdin)
            return std::unexpected(Failure{std::format("Standard input is larger than {} KB.", kMaxStdin / 1000), kExitUsage});
        piped = std::string(py_strip(astrala::text::repair_utf8(data)));
    }
    if (!piped.empty() && !prompt.empty()) return std::format("{}\n\n```\n{}\n```", prompt, piped);
    if (prompt.empty() && piped.empty()) return std::unexpected(Failure{"Give a prompt as an argument or on standard input.", kExitUsage});
    return prompt.empty() ? piped : prompt;
}

struct FollowResult {
    Json status;
    bool wrote = false;
};

// Waits `d` or until the stop token fires. False = interrupted.
bool pause(Ms d, std::stop_token stop) {
    std::mutex m;
    std::condition_variable_any cv;
    std::unique_lock lock(m);
    return !cv.wait_for(lock, stop, d, [] { return false; }) && !stop.stop_requested();
}

// follow(): streams the run's events; reconnects with Last-Event-ID when the connection drops.
Out<FollowResult> follow(const Conn& c, const std::string& rid, const Args& a, const Output& o) {
    long long last = 0;
    int tries = 0;
    FollowResult res;
    const std::string& fmt = a.output_format;
    while (true) {
        netclient::Request req;
        req.url = c.base() + "/api/runs/" + rid + "/events";
        req.headers = c.headers();
        req.headers.push_back({"Last-Event-ID", std::to_string(last)});
        netclient::Limits lim;
        lim.follow_redirects = false;
        lim.max_redirects = 0;
        lim.connect_timeout = seconds(c.timeout());
        lim.total_timeout = Ms(0);
        lim.stall = {1, seconds(std::max(4 * c.timeout(), kStreamStallFloorSeconds))};

        int status = 0;
        std::string error_body;
        std::optional<Failure> fatal;
        std::optional<Json> end_status;
        std::optional<long long> cur;
        netclient::LineSplitter lines(kMaxEventLineBytes);
        auto on_line = [&](std::string_view line) -> bool {
            if (line.starts_with("id: ")) {
                const std::string_view v = line.substr(4);
                const bool digits = !v.empty() && v.size() <= 18 && std::ranges::all_of(v, [](char ch) { return ch >= '0' && ch <= '9'; });
                cur = digits ? std::optional<long long>(std::stoll(std::string(v))) : std::nullopt;
                return true;
            }
            if (!line.starts_with("data: ")) return true;
            auto ev = Json::parse(line.substr(6));
            if (!ev || !ev->is_object()) {
                fatal = Failure{"The server sent an event that is not a JSON object.", kExitFail};
                return false;
            }
            if (cur && *cur != 0) last = *cur;
            cur.reset();
            const std::string t = (*ev)["type"].is_string() ? (*ev)["type"].str() : std::string();
            if (t == "end") {
                end_status = (*ev)["status"];
                return false;
            }
            if (fmt == "stream-json") {
                if (!write_fd(o.io.out, python_json_dumps(*ev, {.ensure_ascii = false}) + "\n")) {
                    fatal = broken_pipe();
                    return false;
                }
                return true;
            }
            if (fmt != "text" || (*ev)["parent"].truthy()) return true;
            if (t == "text") {
                const Json& tx = (*ev)["text"];
                if (!o.out(tx.truthy() ? py_str(tx) : std::string())) {
                    fatal = broken_pipe();
                    return false;
                }
                res.wrote = true;
            } else if (a.quiet) {
                return true;
            } else if (t == "tool_call") {
                const std::string args = python_json_dumps((*ev)["arguments"], {.ensure_ascii = false});
                o.err(std::format("[tool] {} {}\n", py_str((*ev)["name"]), first_code_points(args, 200)));
            } else if (t == "permission") {
                const std::string name = py_str((*ev)["name"]);
                o.err(std::format("[approval] {}: refused (headless; use --allow {})\n", name, name));
            } else if (t == "notice" || t == "error") {
                o.err(std::format("[{}] {}\n", t, py_str((*ev)["message"])));
            } else if (t == "run_status" && (*ev)["status"].is_string() && (*ev)["status"].str() == "queued") {
                o.err("[queued] waiting for a free slot…\n");
            }
            return true;
        };
        netclient::StreamHandlers h;
        h.on_head = [&](const netclient::ResponseHead& head) {
            status = head.status;
            return true;
        };
        h.on_data = [&](std::span<const char> chunk) {
            if (status >= 300) {
                if (error_body.size() + chunk.size() > kMaxResponseBytes) return false;
                error_body.append(chunk.data(), chunk.size());
                return true;
            }
            auto r = lines.feed(std::string_view(chunk.data(), chunk.size()), on_line);
            if (!r) {
                fatal = Failure{std::format("The server sent an event line longer than {} MB.", kMaxEventLineBytes / (1024 * 1024)), kExitFail};
                return false;
            }
            return *r;
        };
        auto r = c.client().stream(req, lim, h, c.stop());
        if (r && status < 300 && !fatal && !end_status) {
            (void)lines.finish(on_line);   // a last line without a terminator (httpx iter_lines delivers it)
        }
        if (fatal) return std::unexpected(*fatal);
        if (end_status) {
            res.status = *end_status;
            return res;
        }
        if (!r && r.error().code == "cancelled") return std::unexpected(interrupted());
        if (r && status >= 300) {
            auto chk = Conn::check(status, error_body);
            if (!chk) return std::unexpected(chk.error());
        }
        ++tries;
        if (tries > kMaxReconnects) return std::unexpected(Failure{"Lost the connection to the server.", kExitConn});
        const double wait = std::min(std::pow(2.0, tries) * 0.2, 3.0);
        if (!pause(seconds(wait), c.stop())) return std::unexpected(interrupted());
    }
}

Out<int> cmd_run(const Conn& c, const Args& a, const Io& io, const Output& o, const Env& env) {
    auto prompt = build_prompt(a, io, c.stop());
    if (!prompt) return std::unexpected(prompt.error());
    Json body = Json::object({{"prompt", std::move(*prompt)}, {"mode", a.mode}, {"interactive", false}, {"source", "cli"}});
    if (a.model && !a.model->empty()) body.set("model", *a.model);
    if (a.agent && !a.agent->empty()) body.set("agent_id", *a.agent);
    if (a.session && !a.session->empty()) body.set("session_id", *a.session);
    if (a.max_turns && *a.max_turns != 0) body.set("max_turns", *a.max_turns);
    if (a.cwd && !a.cwd->empty()) body.set("cwd", absolute_path(*a.cwd, env));
    if (a.no_tools) body.set("tools", false);
    if (a.allow && !a.allow->empty()) {
        Json list = Json::array();
        std::string_view rest = *a.allow;
        while (true) {
            const auto comma = rest.find(',');
            const std::string_view item = py_strip(rest.substr(0, comma));
            if (!item.empty()) list.push_back(std::string(item));
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
        body.set("allow", std::move(list));
    }
    auto started = c.call("POST", "/api/runs", body);
    if (!started) return std::unexpected(started.error());
    const Json& idj = (*started)["id"];
    if (!idj.is_string() || !valid_run_id(idj.str()))
        return std::unexpected(Failure{"The server did not return a usable run id.", kExitFail});
    const std::string rid = idj.str();
    if (a.detach) {
        if (!o.out(rid + "\n")) return std::unexpected(broken_pipe());
        return kExitOk;
    }
    auto followed = follow(c, rid, a, o);
    if (!followed) {
        if (followed.error().code == kExitCancel && followed.error().message.empty()) {
            std::stop_source fresh;   // the interrupt token has fired; the cancel call gets its own
            (void)c.call("POST", std::format("/api/runs/{}/cancel", rid), Json::object(), fresh.get_token(), kCancelTimeout);
            o.err("\nCancelled.\n");
            return kExitCancel;
        }
        return std::unexpected(followed.error());
    }
    auto row = c.call("GET", std::format("/api/runs/{}", rid), std::nullopt);
    if (!row) return std::unexpected(row.error());
    if (a.output_format == "json") {
        Json out = Json::object();
        for (const std::string_view k : {"id", "status", "result", "error", "session_id", "model", "prompt_tokens", "output_tokens"})
            out.set(k, (*row)[k]);
        if (!o.out(python_json_dumps(out, {.ensure_ascii = false}) + "\n")) return std::unexpected(broken_pipe());
    } else if (a.output_format == "text") {
        if (followed->wrote && !o.out("\n")) return std::unexpected(broken_pipe());
        if ((*row)["error"].truthy()) o.err(std::format("{}: {}\n", kProg, py_str((*row)["error"])));
    }
    const Json& st = (*row)["status"].truthy() ? (*row)["status"] : followed->status;
    if (st.is_string() && st.str() == "done") return kExitOk;
    if (st.is_string() && st.str() == "cancelled") return kExitCancel;
    return kExitFail;
}

}   // namespace

bool valid_run_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > kMaxRunIdBytes) return false;
    return std::ranges::all_of(id, [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
    });
}

std::string help_text() {
    return usage_text() +
           "\nRun prompts on a running Astrala.\n\n"
           "positional arguments:\n"
           "  prompt                prompt words, or one of: run, models, chats, status\n\n"
           "options:\n"
           "  -h, --help            show this help message and exit\n"
           "  --url URL             server URL (default $ASTRALA_URL or http://127.0.0.1:8080)\n"
           "  --key-file KEY_FILE   file with a personal API key (mode 0600); default ~/.config/astrala/api_key\n"
           "  --timeout TIMEOUT     connect timeout in seconds\n"
           "  --output-format {text,json,stream-json}\n"
           "  --json                same as --output-format json\n"
           "  -q, --quiet           no tool activity on stderr\n"
           "  --model MODEL\n"
           "  --agent AGENT         agent id\n"
           "  --cwd CWD             working directory on the server (when your account may use host tools; not with an\n"
           "                        API key)\n"
           "  --mode {plan,ask,auto}\n"
           "                        auto is not available with an API key\n"
           "  --max-turns MAX_TURNS\n"
           "                        maximum agent steps (1-200)\n"
           "  --no-tools\n"
           "  --allow ALLOW         comma-separated tools that may run without approval\n"
           "  --session SESSION     continue this chat id\n"
           "  --detach              start the run in the background and print its id\n"
           "  --limit LIMIT         for `chats`\n\n"
           "Approvals: headless runs refuse every tool that needs approval unless named with --allow. With an API key: no\n"
           "host tools, no --cwd, no --mode auto, no schedules or approvals; the key's rate, token and model limits apply.\n"
           "The API key is read from $ASTRALA_API_KEY or the key file, never from the command line.\n";
}

int run(std::span<const std::string> args, const Env& env, const Io& io, std::stop_token interrupt, const Seams& seams) {
    const Output o{io, fdio::is_tty(io.out)};
    auto parsed = parse_args(args);
    if (!parsed) {
        o.err(usage_text() + std::format("{}: error: {}\n", kProg, parsed.error()));
        return kExitUsage;
    }
    Args a = std::move(*parsed);
    if (a.help) return write_fd(io.out, help_text()) ? kExitOk : kExitOk;
    std::string cmd = "run";
    if (!a.prompt.empty() && (a.prompt[0] == "run" || a.prompt[0] == "models" || a.prompt[0] == "chats" || a.prompt[0] == "status")) {
        cmd = a.prompt[0];
        a.prompt.erase(a.prompt.begin());
    }
    if (a.max_turns && (*a.max_turns < 1 || *a.max_turns > 200)) {
        o.err(std::format("{}: --max-turns must be between 1 and 200\n", kProg));
        return kExitUsage;
    }
    auto fail = [&](const Failure& f) {
        if (f.code == -1) return kExitOk;   // broken pipe
        if (!f.message.empty()) o.err(std::format("{}: {}\n", kProg, f.message));
        return f.code;
    };
    // client(): the URL and the key
    std::string url = a.url && !a.url->empty() ? *a.url : env.get("ASTRALA_URL").value_or("");
    if (url.empty()) url = std::string(kDefaultUrl);
    while (url.ends_with('/')) url.pop_back();
    const UrlParts u = parse_url(url);
    if ((u.scheme != "http" && u.scheme != "https") || u.hostname.empty() || url.find_first_of("?#") != std::string::npos)
        return fail(Failure{std::format("Not a server URL: {}", terminal_safe(url_for_message(url))), kExitUsage});
    if (u.netloc.find('@') != std::string::npos)
        return fail(Failure{"Put no user name or password in the server URL.", kExitUsage});
    auto key = read_key(a.key_file, env);
    if (!key) return fail(key.error());
    if (*key && u.scheme != "https" && !is_loopback_host(u.hostname))
        return fail(Failure{"Refusing to send an API key over plain http to a remote server. Use https.", kExitUsage});
    const Conn c(url, std::move(*key), a.timeout, interrupt, seams);
    Out<int> r;
    if (cmd == "models") r = cmd_models(c, a, o);
    else if (cmd == "chats") r = cmd_chats(c, a, o);
    else if (cmd == "status") r = cmd_status(c, a, o);
    else r = cmd_run(c, a, io, o, env);
    if (!r) return fail(r.error());
    return *r;
}

}   // namespace astrala::clitools::cli
