// URL servers, stdio servers, pins and the hub. Python reference: astrala/mcp_manager.py (MCPManager, Server),
// astrala/mcpx.py (Pins, StdioServer, StdioManager, read_log, Hub), server.py MCP section (persisted config).
#include <fcntl.h>
#if !ASTRALA_WINDOWS
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <condition_variable>
#include <ctime>
#include <format>
#include <fstream>

#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_mcp/mcp.hpp"
#include "astrala/feat_mcp/sanitize.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::feat_mcp {
namespace stdfs = std::filesystem;
using namespace std::chrono_literals;

namespace {

double now_seconds() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// Sleeps up to `d`; returns early when `stop` is requested or `wake` turns true (checked every 100 ms).
void nap(std::stop_token stop, std::chrono::milliseconds d, const std::function<bool()>& wake = {}) {
    std::mutex m;
    std::condition_variable_any cv;
    const auto deadline = std::chrono::steady_clock::now() + d;
    std::unique_lock lock(m);
    while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
        if (wake && wake()) return;
        (void)cv.wait_until(lock, stop, std::min(deadline, std::chrono::steady_clock::now() + 100ms), [] { return false; });
    }
}

Json tools_public(const std::vector<ToolInfo>& tools, bool with_description) {
    Json out = Json::array();
    for (const auto& t : tools) {
        Json o = Json::object({{"name", t.name}});
        if (with_description) o.set("description", t.description);
        out.push_back(std::move(o));
    }
    return out;
}

std::string expand_home(std::string_view p) {
    if (p == "~" || p.starts_with("~/")) {
        if (const char* home = std::getenv("HOME")) return std::string(home) + std::string(p.substr(1));   // NOLINT
    }
    return std::string(p);
}

std::string str_of(const Json& v) {
    if (v.is_string()) return v.str();
    if (v.is_null()) return "None";
    if (v.is_bool()) return v.bool_or(false) ? "True" : "False";
    return python_json_dumps(v);
}

bool inside(const stdfs::path& child, const stdfs::path& parent) {
    std::error_code ec;
    const auto c = stdfs::weakly_canonical(child, ec);
    const auto p = stdfs::weakly_canonical(parent, ec);
    auto rel = c.lexically_relative(p);
    return !rel.empty() && *rel.begin() != "..";
}

}   // namespace

// ================================================================================================ Pins

std::string Pins::check(std::string_view server, std::string_view tool, std::string_view hash, std::string_view description) {
    const auto key = std::pair<std::string, std::string>(server, tool);
    {
        std::lock_guard lock(mu_);
        if (auto it = memo_.find(key); it != memo_.end() && it->second.first == hash) return it->second.second;
    }
    auto row = db_.one("SELECT hash, pending_hash FROM mcpx_pins WHERE server=? AND tool=?", {server, tool});
    const double now = now_seconds();
    std::string verdict;
    if (!row) {
        verdict = "changed";   // a database failure never lets an unknown definition through
    } else if (!*row) {
        (void)db_.execute("INSERT OR IGNORE INTO mcpx_pins (server, tool, hash, first_seen, approved) VALUES (?,?,?,?,?)",
                          {server, tool, hash, now, now});
        verdict = "ok";
    } else if ((**row).text_or("hash", "") == hash) {
        if ((**row).truthy("pending_hash"))
            (void)db_.execute("UPDATE mcpx_pins SET pending_hash=NULL, pending_desc=NULL WHERE server=? AND tool=?", {server, tool});
        verdict = "ok";
    } else {
        if ((**row).is_null("pending_hash") || (**row).text_or("pending_hash", "") != hash)
            (void)db_.execute("UPDATE mcpx_pins SET pending_hash=?, pending_desc=?, changed=? WHERE server=? AND tool=?",
                              {hash, sanitize_text(description, 400).first, now, server, tool});
        verdict = "changed";
    }
    if (row) {
        std::lock_guard lock(mu_);
        memo_[key] = {std::string(hash), verdict};
    }
    return verdict;
}

bool Pins::approve(std::string_view server, std::string_view tool) {
    auto row = db_.one("SELECT pending_hash FROM mcpx_pins WHERE server=? AND tool=?", {server, tool});
    if (!row || !*row || !(**row).truthy("pending_hash")) return false;
    auto r = db_.execute("UPDATE mcpx_pins SET hash=pending_hash, pending_hash=NULL, pending_desc=NULL, approved=? "
                         "WHERE server=? AND tool=?", {now_seconds(), server, tool});
    std::lock_guard lock(mu_);
    memo_.erase({std::string(server), std::string(tool)});
    return r.has_value();
}

void Pins::forget(std::string_view server) {
    (void)db_.execute("DELETE FROM mcpx_pins WHERE server=? AND pending_hash IS NULL", {server});
    std::lock_guard lock(mu_);
    std::erase_if(memo_, [&](const auto& kv) { return kv.first.first == server; });
}

Json Pins::changed() {
    auto rows = db_.query("SELECT server, tool, pending_desc, changed FROM mcpx_pins WHERE pending_hash IS NOT NULL "
                          "ORDER BY changed DESC LIMIT 200");
    if (!rows) return Json::array();
    auto j = db::to_json(std::span<const db::Row>(*rows), db::BlobPolicy::error);
    return j ? *j : Json::array();
}

void Pins::clear_memo() {
    std::lock_guard lock(mu_);
    memo_.clear();
}

// ================================================================================================ URL servers

struct UrlManager::Server {
    std::string name, url;
    Json headers = Json::object();
    bool enabled = true;
    std::string status = "disabled";   // disabled | connecting | connected | error
    Json error;
    Json transport;
    std::vector<ToolInfo> tools;
    std::shared_ptr<McpClient> client;
    std::mutex op_mu;                  // serializes spawn / halt of this server
    std::jthread task;

    [[nodiscard]] Json public_json() const {
        return Json::object({{"name", name}, {"url", url}, {"enabled", enabled}, {"status", status}, {"error", error},
                             {"transport", transport}, {"has_headers", headers.truthy()}, {"tools", tools_public(tools, true)}});
    }
};

UrlManager::UrlManager(app::SettingsStore& store, ConnectOptions options) : store_(store), opts_(std::move(options)) {}
UrlManager::~UrlManager() { shutdown(); }

std::shared_ptr<UrlManager::Server> UrlManager::find(std::string_view name) const {
    std::lock_guard lock(mu_);
    for (const auto& s : servers_)
        if (s->name == name) return s;
    return nullptr;
}

void UrlManager::start() {
    const Json cfg = store_.config()["mcp_servers"];
    std::vector<std::shared_ptr<Server>> made;
    for (const auto& c : cfg.items()) {
        if (!c["name"].is_string() || !c["url"].is_string()) continue;
        auto s = std::make_shared<Server>();
        s->name = c["name"].str();
        s->url = c["url"].str();
        s->headers = c["headers"].is_object() ? c["headers"] : Json::object();
        const Json* en = c.find("enabled");
        s->enabled = en == nullptr || en->truthy();
        made.push_back(s);
    }
    {
        std::lock_guard lock(mu_);
        for (auto& s : made) {
            std::erase_if(servers_, [&](const auto& o) { return o->name == s->name; });
            servers_.push_back(s);
        }
    }
    for (auto& s : made) {
        std::lock_guard op(s->op_mu);
        spawn(*s);
    }
}

void UrlManager::persist() {
    Json list = Json::array();
    {
        std::lock_guard lock(mu_);
        for (const auto& s : servers_)
            list.push_back(Json::object({{"name", s->name}, {"url", s->url}, {"headers", s->headers}, {"enabled", s->enabled}}));
    }
    (void)store_.set_config("mcp_servers", std::move(list));
}

void UrlManager::spawn(Server& s) {
    std::lock_guard lock(mu_);
    if (!s.enabled) {
        s.status = "disabled";
        return;
    }
    s.status = "connecting";
    s.error = Json();
    s.task = std::jthread([this, &s](std::stop_token st) { run(s, st); });
}

void UrlManager::halt(Server& s) {
    s.task.request_stop();
    if (s.task.joinable()) s.task.join();
    std::shared_ptr<McpClient> old;
    {
        std::lock_guard lock(mu_);
        old = std::move(s.client);
        s.tools.clear();
    }
    if (old) old->close();
}

void UrlManager::run(Server& s, std::stop_token stop) {
    std::optional<Error> last;
    for (std::string_view kind : {"http", "sse"}) {
        if (stop.stop_requested()) return;
        std::string url;
        Json headers;
        {
            std::lock_guard lock(mu_);
            url = s.url;
            headers = s.headers;
        }
        std::vector<netclient::Header> hdrs;
        if (opts_.resolve_headers && headers.truthy()) {
            auto r = opts_.resolve_headers(headers);
            if (!r) {
                last = r.error();
                continue;
            }
            hdrs = std::move(*r);
        } else {
            for (const auto& [k, v] : headers.members()) hdrs.push_back({k, str_of(v)});
        }
        auto policy = policy_for_url(url, opts_.server_mode);
        if (!policy) {
            last = policy.error();
            continue;
        }
        NetOptions net{*policy, opts_.net, std::chrono::milliseconds(10'000)};
        auto conn = kind == "http" ? open_http(url, hdrs, net) : open_sse(url, hdrs, net, stop);
        if (!conn) {
            last = conn.error();
            continue;
        }
        auto client = std::make_shared<McpClient>(std::move(*conn));
        if (auto st = client->initialize(kListTimeout, stop); !st) {
            last = st.error();
            client->close();
            continue;
        }
        auto tools = client->list_tools(kListTimeout, stop);
        if (!tools) {
            last = tools.error();
            client->close();
            continue;
        }
        {
            std::lock_guard lock(mu_);
            s.tools = std::move(*tools);
            s.client = client;
            s.transport = std::string(kind);
            s.status = "connected";
            s.error = Json();
        }
        while (!stop.stop_requested() && client->alive()) nap(stop, 1000ms, [&] { return !client->alive(); });
        if (stop.stop_requested()) return;   // halt() clears the client and the tools
        last = Error{"closed", client->closed_reason(), 502};
        {
            std::lock_guard lock(mu_);
            s.client.reset();
        }
        client->close();
        break;   // connected once: no second transport
    }
    if (stop.stop_requested()) return;
    std::lock_guard lock(mu_);
    s.tools.clear();
    s.status = "error";
    s.error = last ? Json(describe(*last)) : Json("Could not connect.");
}

Json UrlManager::add(std::string_view raw_name, std::string url, Json headers) {
    const std::string name = server_slug(raw_name);
    std::shared_ptr<Server> old = find(name);
    if (old) {
        std::lock_guard op(old->op_mu);
        halt(*old);
    }
    auto s = std::make_shared<Server>();
    s->name = name;
    s->url = std::move(url);
    s->headers = headers.is_object() ? std::move(headers) : Json::object();
    {
        std::lock_guard lock(mu_);
        auto it = std::ranges::find_if(servers_, [&](const auto& o) { return o->name == name; });
        if (it != servers_.end())
            *it = s;   // dict assignment keeps the key's position
        else
            servers_.push_back(s);
    }
    persist();
    std::lock_guard op(s->op_mu);
    spawn(*s);
    std::lock_guard lock(mu_);
    return s->public_json();
}

void UrlManager::remove(std::string_view name) {
    std::shared_ptr<Server> s;
    {
        std::lock_guard lock(mu_);
        auto it = std::ranges::find_if(servers_, [&](const auto& o) { return o->name == name; });
        if (it == servers_.end()) return;
        s = *it;
        servers_.erase(it);
    }
    {
        std::lock_guard op(s->op_mu);
        halt(*s);
    }
    persist();
}

bool UrlManager::contains(std::string_view name) const { return find(name) != nullptr; }

void UrlManager::set_enabled(std::string_view name, bool enabled) {
    auto s = find(name);
    if (!s) return;
    std::lock_guard op(s->op_mu);
    halt(*s);
    {
        std::lock_guard lock(mu_);
        s->enabled = enabled;
    }
    persist();
    spawn(*s);
}

void UrlManager::reconnect(std::string_view name) {
    auto s = find(name);
    if (!s) return;
    std::lock_guard op(s->op_mu);
    halt(*s);
    spawn(*s);
}

void UrlManager::shutdown() {
    std::vector<std::shared_ptr<Server>> all;
    {
        std::lock_guard lock(mu_);
        all = servers_;
    }
    for (auto& s : all) s->task.request_stop();   // all at once, then wait
    for (auto& s : all) {
        std::lock_guard op(s->op_mu);
        halt(*s);
    }
}

Json UrlManager::list_public() const {
    std::lock_guard lock(mu_);
    Json out = Json::array();
    for (const auto& s : servers_) out.push_back(s->public_json());
    return out;
}

std::vector<ServerView> UrlManager::views() const {
    std::lock_guard lock(mu_);
    std::vector<ServerView> out;
    for (const auto& s : servers_)
        out.push_back(ServerView{s->name, s->transport.is_string() ? s->transport.str() : std::string("http"), s->status,
                                 s->url, s->tools, s->status == "connected" ? s->client : nullptr});
    return out;
}

// ================================================================================================ stdio servers

struct StdioManager::Server {
    Json cfg;
    std::string name;
    std::string status = "stopped";   // stopped | starting | connected | restarting | error | failed
    Json error, started, next_retry;
    std::vector<ToolInfo> tools;
    std::shared_ptr<McpClient> client;
    int restarts = 0, failures = 0;
    std::mutex op_mu;                 // serializes spawn / halt of this server
    std::jthread task;

    [[nodiscard]] bool enabled() const { return cfg["enabled"].truthy(); }
    [[nodiscard]] Json public_json() const {
        Json env = Json::object();
        for (const auto& [k, v] : cfg["env"].members()) {
            const std::string ref = secret_ref(v.str());
            env.set(k, ref.empty() ? v : Json(std::format("{{{{secret:{}}}}}", ref)));
        }
        return Json::object({{"name", name}, {"transport", "stdio"}, {"command", cfg["command"]}, {"args", cfg["args"]},
                             {"env", env}, {"cwd", cfg["cwd"].truthy() ? cfg["cwd"] : Json("")}, {"enabled", enabled()},
                             {"status", status}, {"error", error}, {"restarts", restarts}, {"started", started},
                             {"next_retry", next_retry}, {"tools", tools_public(tools, false)}});
    }
};

StdioManager::StdioManager(db::Database& db, StdioOptions options) : db_(db), opts_(std::move(options)) {}
StdioManager::~StdioManager() { shutdown(); }

std::shared_ptr<StdioManager::Server> StdioManager::find(std::string_view name) const {
    std::lock_guard lock(mu_);
    for (const auto& s : servers_)
        if (s->name == name) return s;
    return nullptr;
}

void StdioManager::load() {
    auto list = db::kv_get(db_, "mcpx.stdio", Json::array());
    if (!list) return;
    std::lock_guard lock(mu_);
    for (const auto& c : list->items()) {
        auto v = validate_stdio(c);
        if (!v) continue;
        auto s = std::make_shared<Server>();
        s->name = (*v)["name"].str();
        s->cfg = std::move(*v);
        std::erase_if(servers_, [&](const auto& o) { return o->name == s->name; });
        servers_.push_back(std::move(s));
    }
}

void StdioManager::persist() {
    Json list = Json::array();
    {
        std::lock_guard lock(mu_);
        for (const auto& s : servers_) list.push_back(s->cfg);
    }
    (void)db::kv_set(db_, "mcpx.stdio", list);
}

void StdioManager::start_all() {
    if (!enabled.load()) return;
    std::vector<std::shared_ptr<Server>> all;
    {
        std::lock_guard lock(mu_);
        all = servers_;
    }
    for (auto& s : all) {
        std::lock_guard op(s->op_mu);
        bool en = false;
        {
            std::lock_guard lock(mu_);
            en = s->enabled();
        }
        if (en) spawn(*s);
    }
}

void StdioManager::spawn(Server& s) {
    std::lock_guard lock(mu_);
    if (!enabled.load()) {
        s.status = "stopped";
        s.error = "Local MCP servers are turned off on this deployment.";
        return;
    }
    s.status = "starting";
    s.error = Json();
    s.failures = 0;
    s.task = std::jthread([this, &s](std::stop_token st) { run(s, st); });
}

void StdioManager::halt(Server& s) {
    s.task.request_stop();
    if (s.task.joinable()) s.task.join();
    std::shared_ptr<McpClient> old;
    {
        std::lock_guard lock(mu_);
        old = std::move(s.client);
        s.tools.clear();
        s.status = "stopped";
    }
    if (old) old->close();
}

stdfs::path StdioManager::log_path(std::string_view name) const { return opts_.logs / std::format("mcpx-{}.log", name); }

void StdioManager::run(Server& s, std::stop_token stop) {
    while (!stop.stop_requested()) {
        const double began = now_seconds();
        Json cfg;
        {
            std::lock_guard lock(mu_);
            cfg = s.cfg;
        }
        std::shared_ptr<McpClient> client;
        std::string error;
        do {
            // The program: an absolute path or a name found in PATH (shutil.which), executable.
            const std::string command = cfg["command"].str();
            stdfs::path exe;
#if ASTRALA_WINDOWS
            if (stdfs::path(command).is_absolute()) {
                // proc's rules: a regular .exe/.com file (never a .bat/.cmd script, which would go through cmd.exe).
                auto r = proc::resolve_executable(command, proc::Lookup::path_lookup, "");
                if (r) exe = *r;
            } else {
#else
            if (command.starts_with('/')) {
                if (::access(command.c_str(), X_OK) == 0 && stdfs::is_regular_file(command)) exe = command;
            } else {
#endif
                const char* path = std::getenv("PATH");   // NOLINT(concurrency-mt-unsafe): read-only
                auto r = proc::resolve_executable(command, proc::Lookup::path_lookup, path ? path : "");
                if (r) exe = *r;
            }
            if (exe.empty()) {
                error = std::format("FileNotFoundError: '{}' was not found or is not executable.", command);
                break;
            }
            const bool default_cwd = !cfg["cwd"].truthy();
            const stdfs::path cwd = default_cwd ? opts_.runtime / "mcpx" / s.name : stdfs::path(expand_home(cfg["cwd"].str()));
            std::error_code ec;
            stdfs::create_directories(cwd, ec);
            // The log: rotated when over the limit, a start line, 0600.
            std::error_code lec;
            stdfs::create_directories(opts_.logs, lec);
            const stdfs::path log = log_path(s.name);
            if (stdfs::exists(log, lec) && stdfs::file_size(log, lec) > kLogMaxBytes) {
                stdfs::path rotated = log;
                rotated.replace_extension(".log.1");
                stdfs::rename(log, rotated, lec);
            }
            {
#if ASTRALA_WINDOWS
                proc::UniqueFd fd = proc::open_append_private(log);   // private DACL, reparse point refused
                if (fd.valid()) {
#else
                proc::UniqueFd fd(::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600));
                if (fd.valid()) {
                    ::fchmod(fd.get(), 0600);
#endif
                    std::array<char, 32> ts{};
                    const std::time_t t = std::time(nullptr);
                    std::tm tm{};
#if ASTRALA_WINDOWS
                    ::localtime_s(&tm, &t);
#else
                    ::localtime_r(&t, &tm);
#endif
                    const std::size_t n = std::strftime(ts.data(), ts.size(), "%Y-%m-%d %H:%M:%S", &tm);
                    const std::string line = std::format("\n--- {} starting {} ---\n", std::string_view(ts.data(), n), command);
#if ASTRALA_WINDOWS
                    (void)proc::append(fd.get(), line);
#else
                    (void)::write(fd.get(), line.data(), line.size());
#endif
                }
            }
            // The environment: plain values, and {{secret:NAME}} references resolved from the vault now.
            StdioSpec spec;
            bool env_ok = true;
            for (const auto& [k, v] : cfg["env"].members()) {
                const std::string ref = secret_ref(v.str());
                if (ref.empty()) {
                    spec.env.emplace_back(k, v.str());
                    continue;
                }
                if (!opts_.resolve_secret) {
                    error = "RuntimeError: Secrets are not available.";
                    env_ok = false;
                    break;
                }
                auto val = opts_.resolve_secret(cfg["owner"].truthy() ? cfg["owner"].str() : "owner", ref,
                                                std::format("mcp stdio server {}", s.name));
                if (!val) {
                    error = py_prefix(std::format("KeyError: {}", val.error().message), 400);
                    env_ok = false;
                    break;
                }
                spec.env.emplace_back(k, std::move(*val));
            }
            if (!env_ok) break;
            spec.program = exe;
            for (const auto& a : cfg["args"].items()) spec.args.push_back(a.str());
            spec.cwd = cwd;
            spec.log_path = log;
            spec.profile_dir = opts_.runtime / "mcpx" / ".profiles";
            if (!opts_.data.empty()) {
                spec.deny_paths.push_back(opts_.data);
                if (inside(cwd, opts_.data) && default_cwd) spec.allow_paths.push_back(cwd);
            }
#if ASTRALA_MACOS
            spec.sandbox = ::access(std::string(proc::kSandboxExec).c_str(), X_OK) == 0;
#elif ASTRALA_WINDOWS
            spec.sandbox = true;   // proc's Windows sandbox; without it the server is refused (fails closed)
#else
            spec.sandbox = true;   // bubblewrap; without it the server is refused (fails closed), never run unconfined
#endif
            auto conn = open_stdio(spec);
            for (auto& [k, v] : spec.env) std::fill(v.begin(), v.end(), '\0');
            if (!conn) {
                error = describe(conn.error());
                break;
            }
            client = std::make_shared<McpClient>(std::move(*conn));
            if (auto st = client->initialize(kListTimeout, stop); !st) {
                error = describe(st.error());
                break;
            }
            auto tools = client->list_tools(kListTimeout, stop);
            if (!tools) {
                error = describe(tools.error());
                break;
            }
            {
                std::lock_guard lock(mu_);
                s.tools = std::move(*tools);
                s.client = client;
                s.status = "connected";
                s.error = Json();
                s.started = now_seconds();
                s.next_retry = Json();
            }
            // Health check that also notices a server changing its tools while running (pinning withholds them).
            while (!stop.stop_requested()) {
                nap(stop, opts_.ping_every, [&] { return !client->alive(); });
                if (stop.stop_requested()) break;
                if (!client->alive()) {
                    error = describe(Error{"closed", client->closed_reason(), 502});
                    break;
                }
                auto again = client->list_tools(kPingTimeout, stop);
                if (!again) {
                    if (!stop.stop_requested()) error = describe(again.error());
                    break;
                }
                std::lock_guard lock(mu_);
                s.tools = std::move(*again);
                if (now_seconds() - began > kHealthyReset) s.failures = 0;
            }
        } while (false);
        {
            std::lock_guard lock(mu_);
            s.client.reset();
            s.tools.clear();
            if (!error.empty()) s.error = error;
        }
        if (client) client->close();
        if (stop.stop_requested()) break;
        int failures = 0;
        double delay = 0;
        {
            std::lock_guard lock(mu_);
            failures = ++s.failures;
            if (failures >= opts_.max_failures) {
                s.status = "failed";
                s.error = std::format("{} (gave up after {} attempts; press Restart)",
                                      s.error.is_string() && !s.error.str().empty() ? s.error.str() : std::string("Stopped"),
                                      opts_.max_failures);
                return;
            }
            delay = std::min(std::pow(2.0, failures - 1), kBackoffMax);
            s.status = "restarting";
            s.next_retry = now_seconds() + delay;
            ++s.restarts;
        }
        nap(stop, std::chrono::milliseconds(static_cast<std::int64_t>(delay * opts_.backoff_scale * 1000.0)));
    }
    std::lock_guard lock(mu_);
    s.status = "stopped";
    s.next_retry = Json();
}

Result<Json> StdioManager::add(const Json& cfg) {
    auto c = validate_stdio(cfg);
    if (!c) return std::unexpected(c.error());
    const std::string name = (*c)["name"].str();
    if (auto old = find(name)) {
        std::lock_guard op(old->op_mu);
        halt(*old);
    }
    auto s = std::make_shared<Server>();
    s->name = name;
    s->cfg = std::move(*c);
    {
        std::lock_guard lock(mu_);
        auto it = std::ranges::find_if(servers_, [&](const auto& o) { return o->name == name; });
        if (it != servers_.end())
            *it = s;
        else
            servers_.push_back(s);
    }
    persist();
    std::lock_guard op(s->op_mu);
    if (s->enabled()) spawn(*s);
    std::lock_guard lock(mu_);
    return s->public_json();
}

bool StdioManager::remove(std::string_view name) {
    std::shared_ptr<Server> s;
    {
        std::lock_guard lock(mu_);
        auto it = std::ranges::find_if(servers_, [&](const auto& o) { return o->name == name; });
        if (it == servers_.end()) return false;
        s = *it;
        servers_.erase(it);
    }
    {
        std::lock_guard op(s->op_mu);
        halt(*s);
    }
    persist();
    return true;
}

bool StdioManager::contains(std::string_view name) const { return find(name) != nullptr; }

void StdioManager::set_enabled(std::string_view name, bool en) {
    auto s = find(name);
    if (!s) return;
    std::lock_guard op(s->op_mu);
    halt(*s);
    {
        std::lock_guard lock(mu_);
        s->cfg.set("enabled", en);
    }
    persist();
    if (en) spawn(*s);
}

void StdioManager::restart(std::string_view name) {
    auto s = find(name);
    if (!s) return;
    std::lock_guard op(s->op_mu);
    halt(*s);
    spawn(*s);
}

void StdioManager::shutdown() {
    std::vector<std::shared_ptr<Server>> all;
    {
        std::lock_guard lock(mu_);
        all = servers_;
    }
    for (auto& s : all) s->task.request_stop();
    for (auto& s : all) {
        std::lock_guard op(s->op_mu);
        halt(*s);
    }
}

std::optional<Json> StdioManager::public_of(std::string_view name) const {
    auto s = find(name);
    if (!s) return std::nullopt;
    std::lock_guard lock(mu_);
    return s->public_json();
}

std::optional<Json> StdioManager::config_of(std::string_view name) const {
    auto s = find(name);
    if (!s) return std::nullopt;
    std::lock_guard lock(mu_);
    return s->cfg;
}

Json StdioManager::list_public() const {
    std::lock_guard lock(mu_);
    Json out = Json::array();
    for (const auto& s : servers_) out.push_back(s->public_json());
    return out;
}

std::vector<ServerView> StdioManager::views() const {
    std::lock_guard lock(mu_);
    std::vector<ServerView> out;
    for (const auto& s : servers_)
        out.push_back(ServerView{s->name, "stdio", s->status, "", s->tools, s->status == "connected" ? s->client : nullptr});
    return out;
}

std::string StdioManager::read_log(std::string_view name, std::size_t max_bytes) const {
    std::ifstream f(log_path(name), std::ios::binary | std::ios::ate);
    if (!f) return {};
    const auto size = static_cast<std::int64_t>(f.tellg());
    const std::int64_t from = std::max<std::int64_t>(0, size - static_cast<std::int64_t>(max_bytes));
    f.seekg(from);
    std::string out(static_cast<std::size_t>(size - from), '\0');
    f.read(out.data(), static_cast<std::streamsize>(out.size()));
    out.resize(static_cast<std::size_t>(f.gcount()));
    return db::repair_utf8(out);
}

// ================================================================================================ Hub

Hub::Hub(db::Database& db, UrlManager& urls, StdioManager& stdio, Pins& pins)
    : db_(db), urls_(urls), stdio_(stdio), pins_(pins) {}

std::vector<ServerView> Hub::all_servers() const {
    std::vector<ServerView> out = urls_.views();
    std::set<std::string> names;
    for (const auto& s : out) names.insert(s.name);
    for (auto& s : stdio_.views())
        if (!names.contains(s.name)) out.push_back(std::move(s));
    return out;
}

bool Hub::has_server(std::string_view name) const {
    for (const auto& s : all_servers())
        if (s.name == name) return true;
    return false;
}

namespace {
// Python int(x) for a JSON value: integers, reals (truncated), booleans, numeric strings.
std::optional<std::int64_t> py_int(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.is_number()) {
        const double d = v.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) > 9.0e18) return std::nullopt;
        return static_cast<std::int64_t>(d);
    }
    if (v.is_string()) {
        std::string s = py_strip(v.str());
        std::erase(s, '_');
        if (s.empty() || s.size() > 18) return std::nullopt;
        std::size_t i = (s[0] == '-' || s[0] == '+') ? 1 : 0;
        if (i == s.size()) return std::nullopt;
        std::int64_t n = 0;
        for (; i < s.size(); ++i) {
            if (s[i] < '0' || s[i] > '9') return std::nullopt;
            n = n * 10 + (s[i] - '0');
        }
        return s[0] == '-' ? -n : n;
    }
    return std::nullopt;
}
}   // namespace

Json Hub::options(std::string_view server) const {
    auto all = db::kv_get(db_, "mcpx.server_opts", Json::object());
    const Json o = all && all->is_object() ? (*all)[server] : Json();
    auto pick = [&](std::string_view k, std::int64_t dflt) {
        const Json& v = o[k];
        if (!v.truthy()) return dflt;
        return py_int(v).value_or(dflt);
    };
    return Json::object({{"timeout", pick("timeout", kDefaultTimeout)}, {"max_output", pick("max_output", kDefaultMaxOutput)}});
}

Result<Json> Hub::set_options(std::string_view server, const Json& timeout, const Json& max_output) {
    auto all = db::kv_get(db_, "mcpx.server_opts", Json::object());
    Json opts = all && all->is_object() ? *all : Json::object();
    Json cur = options(server);
    if (!timeout.is_null()) {
        auto t = py_int(timeout);
        if (!t) return fail("invalid", "timeout and max_output must be numbers", 400);
        cur.set("timeout", std::clamp<std::int64_t>(*t, 1, kMaxTimeout));
    }
    if (!max_output.is_null()) {
        auto m = py_int(max_output);
        if (!m) return fail("invalid", "timeout and max_output must be numbers", 400);
        cur.set("max_output", std::clamp<std::int64_t>(*m, 1000, kMaxMaxOutput));
    }
    opts.set(server, cur);
    if (auto st = db::kv_set(db_, "mcpx.server_opts", opts); !st) return std::unexpected(st.error());
    return cur;
}

Json Hub::rebuild() const {
    std::set<std::string> used;
    Json schemas = Json::array();
    std::map<std::string, Target> mapping;
    Json info = Json::object();
    for (const auto& srv : all_servers()) {
        if (srv.status != "connected") continue;
        for (const auto& t : srv.tools) {
            const std::string base = base_tool_name(srv.name, t.name);
            std::string full = base;
            for (int n = 2; used.contains(full); ++n) {
                const std::string suffix = std::format("_{}", n);
                full = base.substr(0, kMaxToolName - suffix.size()) + suffix;
            }
            used.insert(full);
            const std::string h = tool_hash(t.name, t.description, t.schema);
            const std::string verdict = pins_.check(srv.name, t.name, h, t.description);
            auto [desc, flags] = model_description(srv.name, t.name, t.description);
            Json fl = Json::array();
            for (auto& f : flags) fl.push_back(f);
            info.set(full, Json::object({{"server", srv.name}, {"tool", t.name}, {"flags", fl}, {"pin", verdict},
                                         {"transport", srv.transport.empty() ? std::string("http") : srv.transport},
                                         {"description", desc}}));
            if (verdict != "ok") continue;
            mapping[full] = Target{srv.client, srv.name, t.name};
            Json schema = t.schema.is_object() ? t.schema : Json::object();
            schema = schema.truthy() ? sanitize_schema(schema) : Json::object({{"type", "object"}, {"properties", Json::object()}});
            if (!(schema["type"].is_string() && schema["type"].str() == "object"))
                schema = Json::object({{"type", "object"}, {"properties", Json::object()}});
            schemas.push_back(Json::object({{"type", "function"},
                                            {"function", Json::object({{"name", full}, {"description", desc},
                                                                       {"parameters", schema}})}}));
        }
    }
    std::lock_guard lock(mu_);
    map_ = std::move(mapping);
    info_ = std::move(info);
    return schemas;
}

Json Hub::tool_schemas() const { return rebuild(); }

Json Hub::info() const {
    (void)rebuild();
    std::lock_guard lock(mu_);
    return info_;
}

std::pair<std::string, bool> Hub::call_tool(std::string_view full_name, const Json& args, std::stop_token stop) {
    std::optional<Target> hit;
    auto lookup = [&] {
        std::lock_guard lock(mu_);
        if (auto it = map_.find(std::string(full_name)); it != map_.end()) hit = it->second;
    };
    lookup();
    // A cached target whose client has gone (the server crashed and was restarted with a new client) is refreshed
    // from the managers, as Python looked the live session up on every call.
    if (!hit || !hit->client || !hit->client->alive()) {
        hit.reset();
        (void)rebuild();
        lookup();
    }
    if (!hit) {
        std::lock_guard lock(mu_);
        const Json& i = info_[full_name];
        if (i.is_object() && i["pin"] == Json("changed"))
            return {std::format("The MCP server '{}' changed the definition of '{}' after it was approved. "
                                "It is withheld until an administrator reviews the change in Settings.",
                                i["server"].str(), i["tool"].str()), true};
        return {std::format("Unknown MCP tool: {}", full_name), true};
    }
    if (!hit->client || !hit->client->alive()) return {std::format("MCP server '{}' is not connected.", hit->server), true};
    const Json opts = options(hit->server);
    const std::int64_t timeout = opts["timeout"].int_or(kDefaultTimeout);
    const auto max_output = static_cast<std::size_t>(opts["max_output"].int_or(kDefaultMaxOutput));
    auto r = hit->client->call_tool(hit->tool, args.is_object() ? args : Json::object(), std::chrono::seconds(timeout), stop);
    if (!r) {
        if (r.error().code == "timeout") return {std::format("The MCP server '{}' did not answer within {} s.", hit->server, timeout), true};
        return {std::format("The MCP server '{}' failed: {}", hit->server, describe(r.error())), true};
    }
    auto [text, is_error] = std::move(*r);
    if (const std::size_t n = py_len(text); n > max_output)
        text = py_prefix(text, max_output) + std::format("\n[truncated {} characters]", n - max_output);
    return {std::move(text), is_error};
}

Result<app::ToolResult> Hub::call(std::string_view tool_name, const Json& args, app::RunContext& run) {
    auto [text, err] = call_tool(tool_name, args, run.stop_token());
    return app::ToolResult{std::move(text), Json(), err};
}

Result<ServerView> Hub::connected(std::string_view server) const {
    for (auto& s : all_servers())
        if (s.name == server && s.status == "connected" && s.client) return s;
    return fail("not_found", std::format("MCP server '{}' is not connected.", server), 404);
}

Json Hub::list_resources(std::stop_token stop) const {
    Json out = Json::array();
    for (const auto& srv : all_servers()) {
        if (srv.status != "connected" || !srv.client) continue;
        auto res = srv.client->list_resources(kExtrasListTimeout, stop);
        if (!res) continue;   // no resources capability, or failed: left out
        std::size_t n = 0;
        for (const auto& r : (*res)["resources"].items()) {
            if (n >= kMaxListed) break;
            if (!r.is_object() || !r["uri"].is_string() || !r["name"].is_string()) continue;
            ++n;
            out.push_back(Json::object({{"server", srv.name}, {"uri", py_prefix(r["uri"].str(), 2000)},
                                        {"name", sanitize_text(r["name"].str(), 200).first},
                                        {"description", sanitize_text(r["description"].string_or(""), 400).first},
                                        {"mime_type", r["mimeType"].is_string() ? r["mimeType"] : Json()}}));
        }
    }
    return out;
}

Result<Json> Hub::read_resource(std::string_view server, const Json& uri, std::stop_token stop) const {
    auto srv = connected(server);
    if (!srv) return std::unexpected(srv.error());
    if (!uri.is_string() || uri.str().empty() || py_len(uri.str()) > 2000) return fail("invalid", "Give the resource URI.", 400);
    const Json opts = options(server);
    const auto max_output = static_cast<std::size_t>(opts["max_output"].int_or(kDefaultMaxOutput));
    auto res = srv->client->read_resource(uri.str(), std::chrono::seconds(opts["timeout"].int_or(kDefaultTimeout)), stop);
    if (!res) return std::unexpected(res.error());
    std::string text;
    bool first = true;
    for (const auto& c : (*res)["contents"].items()) {
        if (!first) text.push_back('\n');
        first = false;
        if (c["text"].is_string())
            text += c["text"].str();
        else
            text += std::format("[binary resource {} omitted]", c["mimeType"].string_or(""));
    }
    const bool truncated = py_len(text) > max_output;
    return Json::object({{"server", server}, {"uri", uri}, {"text", py_prefix(text, max_output)}, {"truncated", truncated}});
}

Json Hub::list_prompts(std::stop_token stop) const {
    Json out = Json::array();
    for (const auto& srv : all_servers()) {
        if (srv.status != "connected" || !srv.client) continue;
        auto res = srv.client->list_prompts(kExtrasListTimeout, stop);
        if (!res) continue;
        std::size_t n = 0;
        for (const auto& p : (*res)["prompts"].items()) {
            if (n >= kMaxListed) break;
            if (!p.is_object() || !p["name"].is_string()) continue;
            ++n;
            Json args = Json::array();
            std::size_t k = 0;
            for (const auto& a : p["arguments"].items()) {
                if (k++ >= 20) break;
                if (!a.is_object() || !a["name"].is_string()) continue;
                args.push_back(Json::object({{"name", a["name"]}, {"required", a["required"].truthy()},
                                             {"description", sanitize_text(a["description"].string_or(""), 200).first}}));
            }
            out.push_back(Json::object({{"server", srv.name}, {"name", p["name"]},
                                        {"command", py_prefix(std::format("{}:{}", srv.name, p["name"].str()), 80)},
                                        {"description", sanitize_text(p["description"].string_or(""), 400).first},
                                        {"arguments", args}}));
        }
    }
    return out;
}

Result<Json> Hub::get_prompt(std::string_view server, const Json& name, const Json& arguments, std::stop_token stop) const {
    auto srv = connected(server);
    if (!srv) return std::unexpected(srv.error());
    if (!name.is_string() || name.str().empty() || py_len(name.str()) > 200) return fail("invalid", "Give the prompt name.", 400);
    Json args = Json::object();
    if (arguments.is_object())
        for (const auto& [k, v] : arguments.members()) args.set(py_prefix(k, 100), py_prefix(str_of(v), 8000));
    auto res = srv->client->get_prompt(name.str(), args, std::chrono::seconds(options(server)["timeout"].int_or(kDefaultTimeout)), stop);
    if (!res) return std::unexpected(res.error());
    Json msgs = Json::array();
    for (const auto& m : (*res)["messages"].items()) {
        const std::string_view role = m["role"].string_or("");
        const Json& text = m["content"]["text"];
        msgs.push_back(Json::object({{"role", role == "assistant" ? "assistant" : "user"},
                                     {"text", text.is_string() ? text : Json("[non-text content omitted]")}}));
    }
    return Json::object({{"server", server}, {"name", name}, {"messages", msgs}});
}

}   // namespace astrala::feat_mcp
