// Test kit: server processes on scratch data (tests/harness.py Server, make_data, fake_provider_config, llama_pids,
// wait_for; tests/helpers.py read_log), plus the leftover checks the Python harness did not have.
#include "kit/server.hpp"

#include <signal.h>

#include <algorithm>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>

#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"
#include "kit/http.hpp"
#include "kit/lifecycle.hpp"

namespace astrala::kit {

// ---------------------------------------------------------------------------------------------------- lifecycle
namespace {
struct Live {
    std::mutex mu;
    std::uint64_t next = 1;                            // guarded by mu
    std::map<std::uint64_t, std::string> registered;   // guarded by mu
    std::vector<std::string> leftovers;                // guarded by mu
};
Live& live() {
    static Live l;
    return l;
}
}   // namespace

std::uint64_t lifecycle_register(std::string description) {
    auto& l = live();
    std::scoped_lock lock(l.mu);
    const auto id = l.next++;
    l.registered.emplace(id, std::move(description));
    return id;
}
void lifecycle_unregister(std::uint64_t id) noexcept {
    auto& l = live();
    std::scoped_lock lock(l.mu);
    l.registered.erase(id);
}
void lifecycle_leftover(std::string description) {
    auto& l = live();
    std::scoped_lock lock(l.mu);
    l.leftovers.push_back(std::move(description));
}
std::vector<std::string> lifecycle_leftovers() {
    auto& l = live();
    std::scoped_lock lock(l.mu);
    std::vector<std::string> out = l.leftovers;
    for (const auto& [id, d] : l.registered) out.push_back("still running: " + d);
    return out;
}

// ------------------------------------------------------------------------------------------------------- helpers
std::optional<std::pair<std::string, std::string>> lfm_files() {
    if (!real_models_allowed()) return std::nullopt;   // offline by default: the LFM section is never written
    const auto home = getenv_str("HOME");
    if (!home) return std::nullopt;
    const stdfs::path base = stdfs::path(*home) / ".cache/huggingface/hub/models--ggml-org--LFM3-Omni-2B-GGUF/snapshots";
    std::error_code ec;
    if (!stdfs::is_directory(base, ec)) return std::nullopt;
    std::vector<stdfs::path> snaps;
    for (const auto& e : stdfs::directory_iterator(base, ec)) snaps.push_back(e.path());
    std::sort(snaps.begin(), snaps.end());
    for (const auto& snap : snaps) {
        const auto model = snap / "LFM3-Omni-2B-Q4_K_M.gguf", mmproj = snap / "mmproj-LFM3-Omni-2B-Q8_0.gguf";
        if (path_exists(model)) return std::pair{model.string(), path_exists(mmproj) ? mmproj.string() : std::string()};
    }
    return std::nullopt;
}

stdfs::path make_data(std::string_view name, const DataOptions& o) {
    const stdfs::path run = run_dir(name, true);
    const stdfs::path d = run / "data";
    stdfs::create_directories(d);
    Json settings = obj({{"idle_unload_seconds", 5}});
    for (const auto& [k, v] : o.settings.members()) settings.set(k, v);
    Json providers = o.providers;
    if (providers.is_null())
        providers = J(R"({"ollama": {"kind": "ollama", "name": "Ollama", "url": "http://127.0.0.1:1", "enabled": false, "api_key": ""},
                          "lmstudio": {"kind": "lmstudio", "name": "LM Studio", "url": "http://127.0.0.1:1", "enabled": false, "api_key": ""}})");
    // NO_PYTHON.md: "llama_app_imported": true keeps the first-start import away from the owner's ~/.config/llama.
    const Json cfg = obj({{"settings", settings}, {"llama_app_imported", true}, {"providers", providers}});
    write_file(d / "config.json", python_json_dumps(cfg));
    std::string ini = "[*]\nfit-target = 1024\n";
    if (o.lfm)
        if (auto files = lfm_files()) {
            ini += std::format("\n[{}]\nmodel = {}\nctx-size = 8192\n", LFM_SECTION, files->first);
            if (!files->second.empty()) ini += std::format("mmproj = {}\n", files->second);
        }
    write_file(d / "models.ini", ini + o.extra_ini);
    return d;
}

Json fake_provider_config(const std::map<std::string, std::uint16_t>& ports) {
    Json out = Json::object();
    if (auto it = ports.find("ollama"); it != ports.end())
        out.set("ollama", obj({{"kind", "ollama"}, {"name", "Ollama"}, {"url", std::format("http://127.0.0.1:{}", it->second)},
                               {"enabled", true}, {"api_key", ""}}));
    if (auto it = ports.find("lmstudio"); it != ports.end())
        out.set("lmstudio", obj({{"kind", "lmstudio"}, {"name", "LM Studio"},
                                 {"url", std::format("http://127.0.0.1:{}", it->second)}, {"enabled", true}, {"api_key", ""}}));
    if (auto it = ports.find("custom"); it != ports.end())
        out.set("custom-fake", obj({{"kind", "custom"}, {"name", "Fake"}, {"url", std::format("http://127.0.0.1:{}", it->second)},
                                    {"enabled", true}, {"api_key", "test-key"}}));
    return out;
}

std::vector<std::string> server_cmd(const std::vector<std::string>& args) {
    const std::string bin = server_bin();
    if (bin.empty()) throw std::runtime_error("no server binary: set ASTRALA_SERVER_BIN or build astrala-server in this build");
    std::vector<std::string> cmd{bin};
    cmd.insert(cmd.end(), args.begin(), args.end());
    return cmd;
}

namespace {
struct PsRow {
    int pid = 0, ppid = 0;
    std::string command;
};
std::vector<PsRow> ps_rows() {
    auto r = run_command({"/bin/ps", "-axo", "pid=,ppid=,command="}, {}, {}, {}, std::chrono::seconds(20));
    std::vector<PsRow> rows;
    std::istringstream in(r.output);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        PsRow row;
        if (!(ls >> row.pid >> row.ppid)) continue;
        std::getline(ls, row.command);
        rows.push_back(std::move(row));
    }
    return rows;
}
}   // namespace

std::vector<int> llama_pids(const stdfs::path& data) {
    std::error_code ec;
    const std::string marker = (stdfs::weakly_canonical(data, ec) / "runtime").string() + "/llama-";
    std::vector<int> out;
    for (const auto& r : ps_rows())
        if (r.command.find(marker) != std::string::npos && r.command.find("--api-key-file") != std::string::npos &&
            r.command.find("guardian") == std::string::npos)
            out.push_back(r.pid);
    return out;
}

std::vector<int> descendants(int pid) {
    const auto rows = ps_rows();
    std::set<int> found{pid};
    bool grew = true;
    while (grew) {
        grew = false;
        for (const auto& r : rows)
            if (found.contains(r.ppid) && found.insert(r.pid).second) grew = true;
    }
    found.erase(pid);
    return {found.begin(), found.end()};
}

#if ASTRALA_WINDOWS
bool pid_alive(int pid) { return pid > 0 && astrala::proc::pid_alive(pid); }
void kill_pid(int pid) { (void)astrala::proc::signal_sandboxed(pid, SIGKILL); }
#else
bool pid_alive(int pid) { return pid > 0 && (::kill(pid, 0) == 0 || errno == EPERM); }
void kill_pid(int pid) { ::kill(pid, SIGKILL); }
#endif

std::string read_log(const stdfs::path& data) {
    const auto p = data / "server.log";
    return path_exists(p) ? read_file(p) : std::string();
}

// -------------------------------------------------------------------------------------------------------- Server
struct Server::Proc {
    proc::Process p;
};

Server::Server(stdfs::path data, ServerOptions o) : data_(std::move(data)), opts_(std::move(o)), port_(opts_.port.value_or(0)) {
    if (port_ == 0) port_ = free_port();
}

Server::~Server() {
    try {
        stop();
    } catch (...) {
        lifecycle_leftover(std::format("server on port {} could not be stopped cleanly", port_));
    }
}

std::vector<std::pair<std::string, std::string>> Server::full_env() const {
    return harness_env([&] {
        std::vector<std::pair<std::string, std::string>> e{{"ASTRALA_DATA", data_.string()},
                                                           {"ASTRALA_MODELS", (repo_root() / "models").string()},
                                                           {"HF_HOME", (data_.parent_path() / "hf").string()}};
        if (!real_models_allowed()) {   // no real model: offline, and a scratch HOME so no cache of the owner is seen
            std::error_code ec;
            stdfs::create_directories(data_.parent_path() / "home", ec);
            e.emplace_back("ASTRALA_TEST_OFFLINE", "1");
            e.emplace_back("HOME", (data_.parent_path() / "home").string());
        }
        e.insert(e.end(), opts_.env.begin(), opts_.env.end());
        return e;
    }());
}

Server& Server::start(double wait) {
    if (running()) return *this;
    std::vector<std::string> args;
    if (opts_.no_load) args.push_back("--no-load");
    args.insert(args.end(), {"--port", std::to_string(port_)});
    args.insert(args.end(), opts_.args.begin(), opts_.args.end());
    proc::SpawnOptions so;
    so.argv = server_cmd(args);
    const auto env = full_env();
    require_scratch_data(so.argv, env);
    for (const auto& [k, v] : env) so.env.set(k, v);
    so.cwd = repo_root();
    so.out = proc::Stdio::file(log(), true);
    so.err = proc::Stdio::to_stdout();
    so.group = proc::Group::new_group;
    so.kill_group_on_exit = false;   // what the server leaves behind must stay visible to the leftover check
    auto p = proc::Process::spawn(so);
    if (!p) throw std::runtime_error(std::format("cannot start {}: {}", so.argv[0], p.error().message));
    proc_ = std::make_unique<Proc>(Proc{std::move(*p)});
    live_id_ = lifecycle_register(std::format("astrala-server pid {} port {} data {}", proc_->p.pid(), port_, data_.string()));
    const double t0 = now_s();
    auto tail = [&] {
        const std::string l = read_log(data_);
        return l.size() > 3000 ? l.substr(l.size() - 3000) : l;
    };
    while (now_s() - t0 < wait) {
        if (auto st = proc_->p.try_wait()) {
            const int rc = st->returncode();
            lifecycle_unregister(live_id_);
            proc_.reset();
            throw std::runtime_error(std::format("server exited ({}):\n{}", rc, tail()));
        }
        try {
            if (http_get(base() + "/healthz", {.timeout = 1.0}).status_code == 200) return *this;
        } catch (const TransportError&) {
        }
        sleep_s(0.15);
    }
    stop();
    throw std::runtime_error(std::format("server did not start:\n{}", tail()));
}

bool Server::running() const { return proc_ != nullptr && proc_->p.running(); }

int Server::pid() const { return proc_ ? static_cast<int>(proc_->p.pid()) : 0; }

int Server::stop(int sig, double wait) {
    if (!proc_) return 0;
    const auto kids = descendants(static_cast<int>(proc_->p.pid()));
    int rc = 0;
    if (auto st = proc_->p.try_wait()) {
        rc = st->returncode();
    } else {
        (void)proc_->p.signal(sig);
        auto w = proc_->p.wait_for(std::chrono::milliseconds(static_cast<long long>(wait * 1000)));
        if (!w) {
            (void)proc_->p.signal(SIGKILL);
            rc = proc_->p.wait().returncode();
        } else {
            rc = w->returncode();
        }
    }
    proc_.reset();
    lifecycle_unregister(live_id_);
    check_leftovers(kids, sig == SIGKILL ? kCrashGrace : kLeftoverGrace);
    return rc;
}

void Server::kill9() { (void)stop(SIGKILL, 5); }

void Server::check_leftovers(const std::vector<int>& kids, double grace) {
    leftovers_.clear();
    auto alive = [&] {
        std::vector<int> a;
        for (int k : kids)
            if (pid_alive(k)) a.push_back(k);
        return a;
    };
    auto still = wait_for([&] { return alive().empty(); }, grace, 0.2) ? std::vector<int>{} : alive();
    for (int k : still) {
        leftovers_.push_back(std::format("process {} (child of the server on port {}) outlived it", k, port_));
        kill_pid(k);
    }
    if (!wait_for([&] { return !port_open(port_); }, 5, 0.1))
        leftovers_.push_back(std::format("something still listens on port {} after the server stopped", port_));
    for (int p : llama_pids(data_)) {
        leftovers_.push_back(std::format("llama-server {} of {} still runs", p, data_.string()));
        kill_pid(p);
    }
    for (const auto& l : leftovers_) lifecycle_leftover(l);
}

}   // namespace astrala::kit
