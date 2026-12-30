// Port of astrala/providers/llamacpp.py (find_servers, reap_orphans, LlamaServer, LlamaCppProvider) and
// astrala/presets.py llama_binary / llama_options. The OpenAI-compatible request/stream part is a minimal interim
// transport (openai_compat.py belongs to WP-04).
#include "astrala/feat_localmodels/llamacpp.hpp"
#include "astrala/platform/paths.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <format>
#include <set>
#include <thread>

#include <csignal>
#include <cstring>
#include <fcntl.h>
#if ASTRALA_WINDOWS
#include <winsock2.h>
#include <windows.h>
// after windows.h:
#include <process.h>
#include <tlhelp32.h>
#include <winternl.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/netclient/sse.hpp"
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_localmodels/llama_env.hpp"
#include "astrala/feat_localmodels/modelsafety.hpp"
#include "util.hpp"

namespace astrala::feat_localmodels {
namespace stdfs = std::filesystem;

namespace {

// llama-server never sees the user's own model caches or a download source: every HF_* / HUGGING* / LLAMA_ARG_*
// variable (LLAMA_ARG_MODEL_URL, LLAMA_ARG_HF_REPO, HF_TOKEN, ...) is removed, and HF_* and LLAMA_CACHE point into
// Astrala's models folder.
// llama.cpp options that make llama-server download a model (Hugging Face, a URL, a Docker registry). Astrala never
// passes them: models come from the library only. Matches "-hf x" and "--hf-repo=x" forms.
bool download_option(std::string_view a) {
    if (const auto eq = a.find('='); eq != std::string_view::npos) a = a.substr(0, eq);
    static constexpr std::string_view kFlags[] = {"-hf", "-hfr", "--hf-repo", "-hfd", "-hfrd", "--hf-repo-draft", "-hff",
                                                  "--hf-file", "-hfv", "-hfrv", "--hf-repo-v", "-hffv", "--hf-file-v", "-hft",
                                                  "--hf-token", "-mu", "--model-url", "-dr", "--docker-repo"};
    return std::ranges::find(kFlags, a) != std::end(kFlags);
}

void point_caches_at_models(proc::Environment& env) {
    for (const auto& e : env.entries()) {
        const std::string name = e.substr(0, e.find('='));
        if (name.starts_with("HF_") || name.starts_with("HUGGING") || name.starts_with("LLAMA_ARG_")) env.remove(name);
    }
    for (const char* k : {"HF_HOME", "HF_HUB_CACHE", "HUGGINGFACE_HUB_CACHE", "HF_XET_CACHE", "LLAMA_CACHE"}) env.remove(k);
    env.set("HF_HOME", platform::child_hf_home());
    env.set("HF_HUB_CACHE", platform::child_hf_hub_cache());
    env.set("LLAMA_CACHE", platform::child_llama_cache());
}

std::mutex g_options_mu;   // guards g_options_stamp / g_options
std::string g_options_stamp;
LlamaOptions g_options;

std::uint16_t free_port() {
#if ASTRALA_WINDOWS
    static const bool wsa = [] {
        WSADATA d{};
        return ::WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    if (!wsa) return 0;
    const SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    int len = sizeof(a);
    std::uint16_t port = 0;
    // C API boundary: sockaddr_in viewed as sockaddr.
    if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) == 0)
        port = ntohs(a.sin_port);
    ::closesocket(s);
    return port;
#else
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    socklen_t len = sizeof(a);
    std::uint16_t port = 0;
    // C API boundary: sockaddr_in viewed as sockaddr.
    if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) == 0)
        port = ntohs(a.sin_port);
    ::close(s);
    return port;
#endif
}

#if ASTRALA_WINDOWS
bool alive(int pid) { return pid > 0 && proc::pid_alive(static_cast<pid_t>(pid)); }
long long self_pid() { return static_cast<long long>(::_getpid()); }
#else
bool alive(int pid) { return pid > 0 && (::kill(pid, 0) == 0 || errno == EPERM); }
long long self_pid() { return static_cast<long long>(::getpid()); }
#endif

struct PsRow {
    int pid = 0, ppid = 0;
    std::string cmd;
};

#if ASTRALA_WINDOWS
// The command line of another process of this user (NtQueryInformationProcess, ProcessCommandLineInformation: Windows
// 8.1 and later, PROCESS_QUERY_LIMITED_INFORMATION is enough). Empty if it cannot be read.
std::string command_line_of(DWORD pid) {
    using Query = LONG(WINAPI*)(HANDLE, int, void*, ULONG, ULONG*);
    static const auto query = [] {
        HMODULE nt = ::GetModuleHandleW(L"ntdll.dll");
        // C API boundary: GetProcAddress returns a generic function pointer.
        return nt ? reinterpret_cast<Query>(reinterpret_cast<void*>(::GetProcAddress(nt, "NtQueryInformationProcess"))) : nullptr;
    }();
    if (query == nullptr) return {};
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) return {};
    std::vector<unsigned char> buf(4096);
    ULONG need = 0;
    LONG st = query(h, 60, buf.data(), static_cast<ULONG>(buf.size()), &need);
    if (st < 0 && need > buf.size() && need < (1U << 20)) {
        buf.resize(need);
        st = query(h, 60, buf.data(), static_cast<ULONG>(buf.size()), &need);
    }
    ::CloseHandle(h);
    if (st < 0) return {};
    UNICODE_STRING us{};
    std::memcpy(&us, buf.data(), sizeof us);
    if (us.Buffer == nullptr || us.Length == 0) return {};
    const std::wstring w(us.Buffer, us.Length / sizeof(wchar_t));
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(std::max(n, 0)), '\0');
    if (n > 0) ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::uint64_t creation_time(DWORD pid) {
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) return 0;
    FILETIME c{}, e{}, k{}, u{};
    const bool ok = ::GetProcessTimes(h, &c, &e, &k, &u) != FALSE;
    ::CloseHandle(h);
    return ok ? (static_cast<std::uint64_t>(c.dwHighDateTime) << 32) | c.dwLowDateTime : 0;
}

// The Windows form of `ps -axo pid=,ppid=,command=`. Windows does not re-parent an orphan: a process whose parent is
// gone (or whose parent pid now belongs to a younger process) is given ppid 1, as POSIX would show it.
std::vector<PsRow> ps() {
    std::vector<PsRow> rows;
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return rows;
    std::vector<std::pair<DWORD, DWORD>> procs;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    for (BOOL ok = ::Process32FirstW(snap, &e); ok != FALSE; ok = ::Process32NextW(snap, &e))
        procs.emplace_back(e.th32ProcessID, e.th32ParentProcessID);
    ::CloseHandle(snap);
    for (const auto& [pid, parent] : procs) {
        if (pid == 0) continue;
        std::string cmd = command_line_of(pid);
        if (cmd.empty()) continue;   // not ours (or a system process): never a server Astrala started
        int ppid = static_cast<int>(parent);
        const bool parent_listed = std::ranges::any_of(procs, [&](const auto& p) { return p.first == parent; });
        const std::uint64_t born = creation_time(pid), parent_born = parent_listed ? creation_time(parent) : 0;
        if (!parent_listed || parent_born == 0 || (born != 0 && parent_born > born)) ppid = 1;
        rows.push_back({static_cast<int>(pid), ppid, std::move(cmd)});
    }
    return rows;
}
#else
std::vector<PsRow> ps() {
    proc::SpawnOptions o;
    o.argv = {"/bin/ps", "-axo", "pid=,ppid=,command="};
    o.env = proc::Environment::engine();
    o.out = proc::Stdio::pipe();
    proc::CaptureLimits lim;
    lim.timeout = std::chrono::milliseconds(5000);
    lim.head_bytes = 16u << 20;
    std::vector<PsRow> rows;
    auto r = proc::run_capture(o, lim);
    if (!r) return rows;
    for (auto line : text::split(r->head + r->tail, '\n')) {
        line = text::trim_left(line);
        auto a = line.find(' ');
        if (a == std::string_view::npos) continue;
        auto pid = text::parse_int<int>(line.substr(0, a));
        auto rest = text::trim_left(line.substr(a));
        auto b = rest.find(' ');
        if (!pid || b == std::string_view::npos) continue;
        auto ppid = text::parse_int<int>(rest.substr(0, b));
        if (!ppid) continue;
        rows.push_back({*pid, *ppid, std::string(text::trim_left(rest.substr(b)))});
    }
    return rows;
}
#endif

bool stop_pid(int pid, std::chrono::milliseconds grace = kLlamaStopGrace) {
    for (auto [sig, wait] : {std::pair{SIGTERM, grace}, std::pair{SIGKILL, std::chrono::milliseconds(3000)}}) {
        // SIGTERM to what the sandbox runs (Linux: not to bubblewrap, which would end it at once; proc/sandbox.hpp).
#if ASTRALA_WINDOWS
        if (proc::signal_sandboxed(static_cast<pid_t>(pid), sig) != 0) return true;   // both end the process on Windows
#else
        if ((sig == SIGTERM ? proc::signal_sandboxed(pid, sig) : ::kill(pid, sig)) != 0) return true;
#endif
        const auto until = std::chrono::steady_clock::now() + wait;
        while (std::chrono::steady_clock::now() < until) {
            if (!alive(pid)) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    return !alive(pid);
}

Json read_registry(const stdfs::path& runtime) {
    auto t = fs::read_file(runtime / kLlamaRegistry, 4u << 20);
    if (!t) return Json::object();
    auto j = Json::parse(*t);
    return j && j->is_object() ? *j : Json::object();
}

void write_registry(const stdfs::path& runtime, const Json& data) {
    std::error_code ec;
    stdfs::create_directories(runtime, ec);
    (void)fs::write_file_atomic(runtime / kLlamaRegistry, python_json_dumps(data), 0644);
}

std::mutex g_registry_mu;   // serializes read-modify-write of the registry file within this process

std::string slug_for(std::string_view name) {
    std::string s;
    bool dash = false;
    for (char c : name) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (ok) {
            s += c;
            dash = false;
        } else if (!dash) {
            s += '-';
            dash = true;
        }
    }
    std::string_view v = s;
    while (v.starts_with('-')) v.remove_prefix(1);
    while (v.ends_with('-')) v.remove_suffix(1);
    std::string out(v.substr(0, 40));
    const auto d = crypto::sha1(crypto::as_bytes(name));
    std::string raw;
    for (auto b : d) raw += static_cast<char>(b);
    return out + "-" + encoding::hex_encode(raw).substr(0, 8);
}

std::string log_tail(const stdfs::path& log, std::size_t n = kLlamaLogTailLines) {
    auto t = fs::read_file(log, 64u << 20);
    if (!t) return "";
    const std::string text = text::repair_utf8(*t);
    std::vector<std::string_view> lines, errs;
    for (auto l : text::split_lines(text)) {
        lines.push_back(l);
        if (l.find(" E ") != std::string_view::npos || text::icontains(l, "error")) errs.push_back(l);
    }
    const auto& pick = errs.empty() ? lines : errs;
    std::string out;
    for (std::size_t i = pick.size() > n ? pick.size() - n : 0; i < pick.size(); ++i) {
        if (!out.empty()) out += '\n';
        out += pick[i];
    }
    return out;
}

bool is_digits(std::string_view s) { return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; }); }
std::optional<std::int64_t> positive_digits(const std::string* v) {
    if (v == nullptr || !is_digits(*v)) return std::nullopt;
    auto i = text::parse_int<std::int64_t>(*v);
    if (!i || *i == 0) return std::nullopt;
    return *i;
}

// The files of a comma-separated weight option. `scaled`: entries are "path:scale" (lora-scaled,
// control-vector-scaled), the ":<scale>" suffix is not part of the file name.
std::vector<std::string> weight_entries(std::string_view value, bool scaled) {
    std::vector<std::string> out;
    for (const auto part : text::split(value, ",")) {
        std::string_view t = text::trim(part);
        if (scaled) {
            if (const auto colon = t.rfind(':'); colon != std::string_view::npos) {
                std::string_view s = t.substr(colon + 1);
                if (!s.empty() && (s.front() == '-' || s.front() == '+')) s.remove_prefix(1);
                const bool numeric = !s.empty() && std::ranges::any_of(s, [](char c) { return c >= '0' && c <= '9'; }) &&
                                     std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || c == '.'; });
                if (numeric) t = text::trim(t.substr(0, colon));
            }
        }
        if (!t.empty()) out.emplace_back(t);
    }
    return out;
}

// astrala-engine llama-fit-params --fit-print on <args>: llama.cpp's dry-run memory estimate (GGUF headers only,
// ~0.2 s), run with the llama-server sandbox profile. nullopt when there is no engine or no answer.
std::optional<FitEstimate> run_fit_estimate(const LlamaRuntimeConfig& config, const std::vector<std::string>& args) {
    auto cmd = platform::engine_command("llama-fit-params");
    if (!cmd) return std::nullopt;
    proc::SpawnOptions o;
    o.argv = *cmd;
    for (const char* a : {"--log-disable", "--fit-print", "on"}) o.argv.emplace_back(a);
    o.argv.insert(o.argv.end(), args.begin(), args.end());
    o.env = proc::Environment::scrubbed_parent();
    for (const auto& e : o.env.entries()) {
        if (e.starts_with("LLAMA_")) o.env.remove(e.substr(0, e.find('=')));
    }
    isolate_llama_config(o.env, config.runtime);
    o.cwd = config.root;
    const stdfs::path profile = config.runtime / std::format("llama-fit-{}.sb", ids::token_hex(8));
    if (config.sandbox) {
        std::error_code ec;
        stdfs::create_directories(config.runtime, ec);
        auto policy = llama_sandbox_policy(config, o.argv);
        auto wrapped = proc::wrap_in_sandbox(std::move(o), policy, profile);
        if (!wrapped) return std::nullopt;
        o = std::move(*wrapped);
    }
    proc::CaptureLimits lim;
    lim.timeout = std::chrono::seconds(60);
    lim.head_bytes = 64 * 1024;
    auto r = proc::run_capture(std::move(o), lim);
    std::error_code ec;
    stdfs::remove(profile, ec);
    if (!r || r->timed_out || r->status.returncode() != 0) return std::nullopt;
    return parse_fit_print(r->head);
}

std::int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}   // namespace

// ------------------------------------------------------------------ runtime discovery

std::optional<LlamaCommand> llama_binary(const LlamaRuntimeConfig& config) {
    if (config.command_override) return config.command_override;
    if (config.no_engine_lookup) return std::nullopt;
    // The one audited lookup (platform::engine_command): astrala-engine from ASTRALA_ENGINES_DIR, the user engines
    // folder, the app bundle, the dev build; run as `astrala-engine llama-server ...`. Never PATH.
    if (auto cmd = platform::engine_command("llama-server"))
        return LlamaCommand{*cmd, std::format("llama-server (astrala-engine: {})", cmd->front())};
    return std::nullopt;
}

LlamaOptions llama_options(const LlamaRuntimeConfig& config) {
    const auto binary = llama_binary(config);
    if (!binary || binary->prefix.empty()) return {};
    const stdfs::path exe = binary->prefix.front();
#if ASTRALA_WINDOWS
    std::error_code st_ec;
    const auto exe_size = stdfs::file_size(exe, st_ec);
    if (st_ec) return {};
    const auto exe_time = stdfs::last_write_time(exe, st_ec);
    if (st_ec) return {};
    const std::string stamp = std::format("{}:{}:{}", exe.string(), exe_size,
                                          static_cast<long long>(exe_time.time_since_epoch().count()));
#else
    struct stat st {};
    if (::stat(exe.c_str(), &st) != 0) return {};
    const std::string stamp = std::format("{}:{}:{}", exe.string(), st.st_size, static_cast<long long>(st.st_mtime));
#endif
    std::lock_guard lock(g_options_mu);
    if (g_options_stamp == stamp) return g_options;
    const auto cache_file = config.runtime / "llama-options.json";
    if (auto t = fs::read_file(cache_file, 8u << 20)) {
        if (auto j = Json::parse(*t); j && (*j)["stamp"].string_or("") == stamp) {
            if (auto o = llama_options_from_json((*j)["options"])) {
                g_options_stamp = stamp;
                g_options = *o;
                return g_options;
            }
        }
    }
    proc::SpawnOptions o;
    o.argv = binary->prefix;
    o.argv.push_back("--help");
    o.env = proc::Environment::engine();
    isolate_llama_config(o.env, config.runtime);
    o.out = proc::Stdio::pipe();
    proc::CaptureLimits lim;
    lim.timeout = kLlamaHelpTimeout;
    lim.head_bytes = 4u << 20;
    LlamaOptions options;
    if (auto r = proc::run_capture(o, lim); r && !r->timed_out) {
        options = parse_llama_help(r->head + r->tail);
        std::error_code ec;
        stdfs::create_directories(config.runtime, ec);
        (void)fs::write_file_atomic(cache_file, python_json_dumps(Json::object({{"stamp", Json(stamp)},
                                                                                {"options", llama_options_to_json(options)}})), 0644);
    }
    g_options_stamp = stamp;
    g_options = options;
    return options;
}

std::string llama_sandbox_profile(const LlamaRuntimeConfig& config) {
    auto real = [](const stdfs::path& p) {
        std::error_code ec;
        auto r = stdfs::weakly_canonical(p, ec);
        return (ec ? p : r).string();
    };
    auto quote = [](std::string s) {
        std::string out = "\"";
        for (char c : s) {
            if (c == '"' || c == '\\') out += '\\';
            out += c;
        }
        return out + "\"";
    };
    return std::format(
        "(version 1)\n"
        "(allow default)\n"
        "; llama-server talks to Astrala on loopback only and never downloads (--offline).\n"
        "(deny network-outbound)\n"
        "(allow network-outbound (remote ip \"localhost:*\"))\n"
        "(allow network-outbound (literal \"/private/var/run/mDNSResponder\"))\n"
        "; It writes only its log, Astrala's runtime folder and temporary files.\n"
        "(deny file-write*)\n"
        "(allow file-write* (subpath {}) (subpath {}) (subpath \"/private/var/folders\") (subpath \"/private/tmp\")\n"
        "                   (literal \"/dev/null\") (literal \"/dev/stdout\") (literal \"/dev/stderr\") (regex #\"^/dev/tty\"))\n",
        quote(real(config.logs)), quote(real(config.runtime)));
}

namespace {
bool absolute_arg(const std::string& a) {
#if ASTRALA_WINDOWS
    return stdfs::path(a).is_absolute();
#else
    return a.front() == '/';
#endif
}
}   // namespace

proc::SandboxPolicy llama_sandbox_policy(const LlamaRuntimeConfig& config, const std::vector<std::string>& argv) {
    proc::SandboxPolicy p;
    p.seatbelt = llama_sandbox_profile(config);
    p.files = proc::SandboxPolicy::Files::listed;
    p.network = proc::SandboxPolicy::Network::loopback;
    for (const auto& a : argv) {
        if (a.empty() || !absolute_arg(a) || a.find('\0') != std::string::npos) continue;
        std::error_code ec;
        if (stdfs::exists(stdfs::path(a), ec)) p.read.emplace_back(a);   // the engine, the model files
    }
    if (!config.root.empty()) p.read.push_back(config.root);
    for (const auto& c : {platform::child_hf_home(), platform::child_hf_hub_cache(), platform::child_llama_cache()}) {
        if (!c.empty() && absolute_arg(c)) p.read.emplace_back(c);
    }
    for (const auto& w : {config.runtime, config.logs}) {
        if (!w.empty()) p.write.push_back(w);
    }
    return p;
}

std::vector<LlamaServerInfo> find_servers(const stdfs::path& runtime_in) {
    std::error_code ec;
    auto runtime = stdfs::weakly_canonical(runtime_in, ec);
    if (ec) runtime = runtime_in;
    const std::string marker = runtime.generic_string() + "/llama-";
    const Json reg = read_registry(runtime);
    std::vector<LlamaServerInfo> out;
    const auto rows = ps();
    for (const auto& row : rows) {
#if ASTRALA_WINDOWS   // "\\" and "/" separate folders alike there
        const std::string cmd = text::replace_all(row.cmd, "\\", "/");
#else
        const std::string& cmd = row.cmd;
#endif
        if (cmd.find("--api-key-file") == std::string::npos || cmd.find(marker) == std::string::npos) continue;
        if (row.cmd.find("astrala.guardian") != std::string::npos || row.cmd.find("--astrala-guardian") != std::string::npos) continue;
        if (row.cmd.starts_with("/usr/bin/sandbox-exec")) continue;   // the moment before exec: the same pid follows
        if (row.cmd.starts_with(proc::kBubblewrap)) continue;         // Linux: the sandbox's own processes
        LlamaServerInfo s;
        s.pid = row.pid;
        s.ppid = row.ppid;
        // Registered under the pid Astrala started: the server itself, or on Linux the bubblewrap two levels up.
        std::string key = std::to_string(row.pid);
        int up = row.ppid;
        for (int level = 0; level < 2 && !reg.contains(key) && up > 1; ++level) {
            const auto parent = std::ranges::find_if(rows, [&](const PsRow& r) { return r.pid == up; });
            if (parent == rows.end() || !parent->cmd.starts_with(proc::kBubblewrap)) break;
            if (reg.contains(std::to_string(up))) {
                key = std::to_string(up);
                s.pid = up;   // the process Astrala started and stops (stopping it ends the sandbox)
                s.ppid = parent->ppid;
            }
            up = parent->ppid;
        }
        const Json& e = reg[key];
        if (e["owner"].is_int()) s.owner = e["owner"].int_or(0);
        if (e["model"].is_string()) s.model = e["model"].str();
        if (auto f = proc::process_footprint(s.pid)) s.memory_bytes = static_cast<std::int64_t>(*f);
        out.push_back(std::move(s));
    }
    return out;
}

Json LlamaServerInfo::to_json() const {
    return Json::object({{"pid", Json(pid)}, {"ppid", Json(ppid)}, {"owner", owner ? Json(*owner) : Json()},
                         {"model", model ? Json(*model) : Json()}, {"memory_bytes", memory_bytes ? Json(*memory_bytes) : Json()}});
}

std::vector<int> reap_orphans(const stdfs::path& runtime, std::optional<int> include_owned_by) {
    std::vector<int> killed;
    for (const auto& srv : find_servers(runtime)) {
        const bool orphan = srv.ppid == 1 || (srv.owner && !alive(static_cast<int>(*srv.owner)));
        const bool mine = include_owned_by && ((srv.owner && *srv.owner == *include_owned_by) || srv.ppid == *include_owned_by);
        if ((orphan || mine) && stop_pid(srv.pid)) killed.push_back(srv.pid);
    }
    {
        std::lock_guard lock(g_registry_mu);
        Json reg = read_registry(runtime), keep = Json::object();
        for (const auto& [pid, e] : reg.members()) {
            auto p = text::parse_int<int>(pid);
            if (p && alive(*p)) keep.set(pid, e);
        }
        write_registry(runtime, keep);
    }
    for (const char* old : {"llama-chat.pid", "llama-embed.pid"}) {   // pid files of Orrery 2.x
        auto t = fs::read_file(runtime / old, 64);
        if (!t) continue;
        std::error_code ec;
        stdfs::remove(runtime / old, ec);
        auto pid = text::parse_int<int>(text::trim(*t));
        if (!pid) continue;
        for (const auto& row : ps()) {
            if (row.pid == *pid && row.cmd.find(runtime.string()) != std::string::npos &&
                row.cmd.find("--api-key-file") != std::string::npos && stop_pid(*pid))
                killed.push_back(*pid);
        }
    }
    return killed;
}

// ------------------------------------------------------------------ one server

class LlamaServer {
public:
    LlamaServer(std::string name, const LlamaRuntimeConfig& config, std::shared_ptr<LlamaTransport> transport)
        : name_(std::move(name)), config_(config), transport_(std::move(transport)) {
        const auto slug = slug_for(name_);
        std::error_code ec;
        auto rt = stdfs::weakly_canonical(config_.runtime, ec);
        runtime_ = ec ? config_.runtime : rt;
        key_file_ = runtime_ / std::format("llama-{}.key", slug);
        log_path_ = config_.logs / std::format("llama-{}.log", slug);
        profile_path_ = runtime_ / std::format("llama-{}.sb", slug);
    }
    ~LlamaServer() { kill(); }
    LlamaServer(const LlamaServer&) = delete;
    LlamaServer& operator=(const LlamaServer&) = delete;

    const stdfs::path& key_file() const { return key_file_; }

    // start(): returns at once; readiness is watched on a thread.
    void start(const LlamaCppProvider& provider, std::optional<std::int64_t> context) {
        std::unique_lock lock(mu_);
        state_ = "loading";
        error_.reset();
        n_ctx_.reset();
        vision_ = false;
        context_ = context;
        auto failed = [&](std::string_view cls, const std::string& msg) {
            state_ = "error";
            error_ = std::format("{}: {}", cls, msg);
        };
        std::error_code ec;
        stdfs::create_directories(runtime_, ec);
        stdfs::create_directories(config_.logs, ec);
        key_ = ids::token_urlsafe(24);
        {
#if ASTRALA_WINDOWS
            // O_NOFOLLOW: the key file itself may not be a reparse point; 0600: this user and SYSTEM only.
            auto fd = fs::open_beneath(key_file_.parent_path(), key_file_.filename().string(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (!fd) return failed("OSError", std::format("cannot write {}", key_file_.string()));
            if (!fd->write_all(key_ + "\n")) return failed("OSError", std::format("cannot write {}", key_file_.string()));
#else
            const int fd = ::open(key_file_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd < 0) return failed("OSError", std::format("cannot write {}", key_file_.string()));
            const std::string line = key_ + "\n";
            const bool ok = ::write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size());
            ::close(fd);
            if (!ok) return failed("OSError", std::format("cannot write {}", key_file_.string()));
#endif
        }
        port_ = free_port();
        auto cmd = provider.command_for(name_, context, port_, key_file_);
        if (!cmd) return failed("RuntimeError", cmd.error().message);
        warnings_ = cmd->second;
        // The 1 GiB reserve: the model is fitted into the spare memory (context and prompt cache lowered) or refused.
        lock.unlock();
        std::int64_t pool = 0;
        auto fitted = provider.fit_memory(name_, std::move(cmd->first), &pool);
        lock.lock();
        pool_ = pool;
        if (!fitted) return failed("MemoryError", fitted.error().message);
        cmd->first = std::move(fitted->first);
        for (auto& w : fitted->second) warnings_.push_back(std::move(w));
        if (stdfs::exists(log_path_, ec)) stdfs::rename(log_path_, stdfs::path(log_path_.string() + ".1"), ec);
        proc::SpawnOptions o;
        o.argv = cmd->first;
        o.env = proc::Environment::scrubbed_parent();
        for (const auto& e : o.env.entries()) {
            if (e.starts_with("LLAMA_")) o.env.remove(e.substr(0, e.find('=')));
        }
        point_caches_at_models(o.env);
        isolate_llama_config(o.env, config_.runtime);
        o.cwd = config_.root;
        o.out = proc::Stdio::file(log_path_);
        o.err = proc::Stdio::to_stdout();
        o.in = proc::Stdio::null();
        if (config_.sandbox) {
            stdfs::remove(profile_path_, ec);
            auto policy = llama_sandbox_policy(config_, o.argv);
            auto wrapped = proc::wrap_in_sandbox(std::move(o), policy, profile_path_);
            if (!wrapped) return failed("OSError", wrapped.error().message);
            o = std::move(*wrapped);
        }
        auto p = proc::Process::spawn(o);
        if (!p) return failed("OSError", p.error().message);
        proc_.emplace(std::move(*p));
        const int pid = static_cast<int>(proc_->pid());   // Windows pids are 32-bit too (pid_t is wider there)
        {
            std::lock_guard rl(g_registry_mu);
            Json reg = read_registry(runtime_);
            reg.set(std::to_string(pid), Json::object({{"owner", Json(static_cast<int>(self_pid()))}, {"model", Json(name_)},
                                                       {"started", Json(now_seconds())}}));
            write_registry(runtime_, reg);
        }
        if (config_.guardian) {
            auto g = proc::launch_guardian(pid, config_.guardian_exe);
            if (g) guardian_.emplace(std::move(*g));
        }
        ++generation_;
        const auto gen = generation_;
        watch_ = std::jthread([this, gen](std::stop_token st) { wait_ready(gen, st); });
    }

    void kill() noexcept {
        std::jthread watch;
        {
            std::lock_guard lock(mu_);
            watch = std::move(watch_);
        }
        if (watch.joinable()) {
            watch.request_stop();
            watch.join();
        }
        std::lock_guard lock(mu_);
        kill_locked();
    }

    Json status() {
        std::lock_guard lock(mu_);
        if (state_ == "ready" && proc_) {
            if (auto st = proc_->try_wait()) {
                const int code = st->returncode();
                const std::string tail = log_tail(log_path_);
                kill_locked();
                state_ = "error";
                error_ = std::format("llama.cpp stopped unexpectedly (exit code {}).\n{}", code, tail);
            }
        }
        const auto p = pid_locked();
        Json w = Json::array();
        for (const auto& x : warnings_) w.push_back(Json(x));
        std::optional<std::uint64_t> mem;
        if (p) mem = proc::process_footprint(*p);
        return Json::object({{"state", Json(state_)}, {"model", Json(name_)}, {"error", error_ ? Json(*error_) : Json()},
                             {"progress", Json()}, {"memory_bytes", mem ? Json(static_cast<unsigned long long>(*mem)) : Json()},
                             {"pid", p ? Json(*p) : Json()}, {"warnings", w}, {"backend", Json("llama.cpp")},
                             {"context", n_ctx_ ? Json(*n_ctx_) : Json()}});
    }

    std::optional<int> pid() {
        std::lock_guard lock(mu_);
        return pid_locked();
    }
    std::string state() {
        std::lock_guard lock(mu_);
        return state_;
    }
    bool ready() { return state() == "ready"; }
    std::optional<std::int64_t> n_ctx() {
        std::lock_guard lock(mu_);
        return n_ctx_;
    }
    // The context pool of a ready server; `split`: the preset fixes the slots, so each has its own part.
    std::optional<app::ContextPool> context_pool(bool split) {
        std::lock_guard lock(mu_);
        if (state_ != "ready" || !n_ctx_ || *n_ctx_ <= 0) return std::nullopt;
        app::ContextPool p;
        p.per_conversation = *n_ctx_;
        p.slots = static_cast<int>(std::clamp<std::int64_t>(props_["total_slots"].int_or(1), 1, 4096));
        p.shared = !split;
        p.tokens = split ? *n_ctx_ * p.slots : std::max(pool_, *n_ctx_);
        return p;
    }
    bool vision() {
        std::lock_guard lock(mu_);
        return vision_;
    }
    Json props() {
        std::lock_guard lock(mu_);
        return props_;
    }
    // The memory watch stopped this server: it is killed and keeps `message` as its error until the next load.
    void stop_for_memory(std::string message) noexcept {
        kill();
        std::lock_guard lock(mu_);
        state_ = "error";
        error_ = std::move(message);
    }
    // (port, key) of a ready server.
    std::optional<std::pair<std::uint16_t, std::string>> endpoint() {
        std::lock_guard lock(mu_);
        if (state_ != "ready") return std::nullopt;
        return std::pair{port_, key_};
    }

private:
    std::optional<int> pid_locked() {
        if (!proc_ || proc_->try_wait()) return std::nullopt;
        return proc_->pid();
    }

    void kill_locked() noexcept {
        std::optional<int> pid;
        if (proc_) {
            pid = proc_->pid();
            (void)proc_->stop(kLlamaStopGrace);
            proc_.reset();
        }
        if (guardian_) {
            (void)guardian_->stop(std::chrono::milliseconds(3000));
            guardian_.reset();
        }
        if (pid) {
            std::lock_guard rl(g_registry_mu);
            Json reg = read_registry(runtime_);
            if (auto* m = reg.mutable_members()) {
                const auto key = std::to_string(*pid);
                const auto before = m->size();
                std::erase_if(*m, [&](const auto& kv) { return kv.first == key; });
                if (m->size() != before) write_registry(runtime_, reg);
            }
        }
        std::error_code ec;
        stdfs::remove(key_file_, ec);
        stdfs::remove(profile_path_, ec);
        if (!key_.empty()) key_.assign(key_.size(), '\0');
        key_.clear();
        state_ = "idle";
        port_ = 0;
        n_ctx_.reset();
    }

    void wait_ready(std::uint64_t gen, std::stop_token st) {
        for (;;) {
            if (st.stop_requested()) return;
            std::uint16_t port = 0;
            {
                std::lock_guard lock(mu_);
                if (gen != generation_ || !proc_) return;
                if (auto ex = proc_->try_wait()) {
                    const std::string tail = log_tail(log_path_);
                    const int code = ex->returncode();
                    kill_locked();
                    state_ = "error";
                    error_ = std::format("llama.cpp exited with code {} while loading.\n{}", code, tail);
                    return;
                }
                port = port_;
            }
            if (auto h = transport_->health(port, st); h && *h == 200) break;
            std::stop_callback wake(st, [] {});
            for (int i = 0; i < 6 && !st.stop_requested(); ++i) std::this_thread::sleep_for(kLlamaHealthPoll / 6);
        }
        std::uint16_t port = 0;
        std::string key;
        {
            std::lock_guard lock(mu_);
            port = port_;
            key = key_;
        }
        auto props = transport_->props(port, key, st);
        key.assign(key.size(), '\0');
        std::lock_guard lock(mu_);
        if (gen != generation_ || !proc_) return;
        if (props && props->is_object()) {
            props_ = *props;
            const Json& n = (*props)["default_generation_settings"]["n_ctx"];
            if (n.is_int()) n_ctx_ = n.int_or(0);
            vision_ = (*props)["modalities"]["vision"].truthy();
        }
        state_ = "ready";
    }

    std::string name_;
    LlamaRuntimeConfig config_;
    std::shared_ptr<LlamaTransport> transport_;
    stdfs::path runtime_, key_file_, log_path_, profile_path_;
    std::mutex mu_;   // guards everything below
    std::optional<proc::Process> proc_, guardian_;
    std::string state_ = "idle";
    std::optional<std::string> error_;
    std::vector<std::string> warnings_;
    std::optional<std::int64_t> n_ctx_, context_;
    std::int64_t pool_ = 0;   // the shared context pool given at the start; 0 = n_ctx_
    Json props_ = Json::object();
    bool vision_ = false;
    std::uint16_t port_ = 0;
    std::string key_;
    std::uint64_t generation_ = 0;
    std::jthread watch_;
};

// ------------------------------------------------------------------ provider

LlamaCppProvider::LlamaCppProvider(std::shared_ptr<Presets> presets, LlamaRuntimeConfig config, std::shared_ptr<LlamaTransport> transport)
    : presets_(std::move(presets)), config_(std::move(config)), transport_(std::move(transport)) {
    reaped_ = reap_orphans(config_.runtime);   // servers a crashed or killed Astrala left behind
    if (config_.memory_watch) {
        memwatch_ = std::jthread([this](std::stop_token st) {
            proc::LowMemoryWatch watch;
            std::mutex m;
            std::condition_variable_any cv;
            while (!st.stop_requested()) {
                (void)memory_watch_pass(watch);
                std::unique_lock lock(m);
                (void)cv.wait_for(lock, st, proc::kLowMemoryInterval, [] { return false; });
            }
        });
    }
}

LlamaCppProvider::~LlamaCppProvider() {
    if (memwatch_.joinable()) {
        memwatch_.request_stop();
        memwatch_.join();
    }
    shutdown();
}

std::shared_ptr<LlamaServer> LlamaCppProvider::server(std::string_view name) const {
    std::lock_guard lock(mu_);
    auto it = servers_.find(name);
    return it == servers_.end() ? nullptr : it->second;
}

Result<std::pair<std::vector<std::string>, std::vector<std::string>>> LlamaCppProvider::command_for(
    std::string_view name, std::optional<std::int64_t> context, std::uint16_t port, const stdfs::path& key_file) const {
    const auto binary = llama_binary(config_);
    if (!binary) return fail("runtime", "No llama.cpp runtime found: llama-server is not installed (Settings > Engines).");
    if (!presets_->has(name)) return fail("runtime", std::format("No preset for '{}' in {}.", name, presets_->path().filename().string()));
    const LlamaOptions options = llama_options(config_);
    auto [args, warnings] = presets_->llama_args(name, options);
    const KeyValues values = kv_merge(presets_->get("*"), presets_->get(name));
    const auto val = [&](std::string_view k) -> std::string {
        const std::string* v = kv_find(values, k);
        return v ? *v : std::string();
    };
    if (!val("hf-repo").empty() || !val("hf-file").empty() || !val("model-url").empty() || !val("hf-token").empty())
        return fail("runtime", std::format("The preset for '{}' asks llama.cpp to download a model (hf-repo / model-url). "
                                           "Astrala only runs model files from its library: download the model in Models first.", name));
    for (const auto& a : args)
        if (download_option(a)) return fail("runtime", std::format("The preset for '{}' passes {}, which Astrala never gives llama.cpp.", name, a));
    if (val("model").empty()) return fail("runtime", std::format("The preset for '{}' has no model file.", name));
    std::error_code ec;
    for (const char* key : {"model", "mmproj", "spec-draft-model", "chat-template-file"}) {
        const std::string p = val(key);
        if (!p.empty() && !stdfs::exists(expand_user(p), ec)) return fail("runtime", std::format("{} file not found: {}", key, p));
    }
    // Weights for llama.cpp are GGUF files, nothing else (modelsafety). Every comma-separated entry is checked; the
    // *-scaled keys hold "path:scale" entries, whose ":<scale>" suffix is not part of the file name.
    for (const std::string_view key :
         {"model", "mmproj", "spec-draft-model", "lora", "lora-scaled", "control-vector", "control-vector-scaled"}) {
        for (const auto& file : weight_entries(val(key), key.ends_with("-scaled"))) {
            if (!ascii_lower(file).ends_with(".gguf"))
                return fail("runtime", std::format("{}: {} is not a GGUF file. Astrala only loads GGUF and safetensors weights.", key,
                                                   stdfs::path(file).filename().string()));
        }
    }
    std::vector<std::string> argv = binary->prefix;
    argv.insert(argv.end(), args.begin(), args.end());
    for (std::string s : {"--host", "127.0.0.1", "--port"}) argv.push_back(std::move(s));
    argv.push_back(std::to_string(port));
    argv.push_back("--alias");
    argv.emplace_back(name);
    argv.push_back("--api-key-file");
    argv.push_back(key_file.string());
    argv.push_back("--cors-origins");
    argv.push_back("http://127.0.0.1");
    for (const char* flag : {"no-ui", "no-webui"}) {
        if (find_option(options, flag)) {
            argv.push_back(std::string("--") + flag);
            break;
        }
    }
    if (find_option(options, "offline") || options.empty()) argv.push_back("--offline");
    if (context && *context) {   // a later --ctx-size wins over the preset's
        argv.push_back("--ctx-size");
        argv.push_back(std::to_string(*context));
    } else if (val("ctx-size").empty()) {
        // No size chosen: the trained context, unless it is larger than what a model gets by default (1M models).
        if (auto info = feat_providers::from_gguf(expand_user(val("model")), std::nullopt);
            info && info->context_max && *info->context_max > feat_providers::kDefaultContextCap) {
            argv.push_back("--ctx-size");
            argv.push_back(std::to_string(feat_providers::kDefaultContextCap));
        }
    }
    return std::pair{std::move(argv), std::move(warnings)};
}

Result<std::pair<std::vector<std::string>, std::vector<std::string>>> LlamaCppProvider::fit_memory(
    std::string_view name, std::vector<std::string> argv, std::int64_t* pool) const {
    using Out = std::pair<std::vector<std::string>, std::vector<std::string>>;
    if (!config_.memory_fit) return Out{std::move(argv), {}};
    const auto binary = llama_binary(config_);
    const std::size_t pre = binary ? std::min(binary->prefix.size(), argv.size()) : 0;
    std::vector<std::string> prefix(argv.begin(), argv.begin() + static_cast<std::ptrdiff_t>(pre));
    std::vector<std::string> args(argv.begin() + static_cast<std::ptrdiff_t>(pre), argv.end());
    const KeyValues values = kv_merge(presets_->get("*"), presets_->get(name));
    const auto val = [&](std::string_view k) -> std::string {
        const std::string* v = kv_find(values, k);
        return v ? *v : std::string();
    };
    const auto size_of = [](const std::string& p) -> std::uint64_t {
        if (p.empty()) return 0;
        std::error_code ec;
        const auto s = stdfs::file_size(expand_user(p), ec);
        return ec ? 0 : static_cast<std::uint64_t>(s);
    };
    FitEstimator estimate = config_.fit_estimator;
    if (!estimate && !config_.command_override)
        estimate = [this](const std::vector<std::string>& a) { return run_fit_estimate(config_, a); };

    settle_after_stop();
    auto spare = proc::spare_memory();
    if (!spare) return Out{std::move(argv), {}};   // no reading: the running watch still applies

    FitRequest rq;
    rq.server_args = args;
    rq.spare = *spare;
    rq.model_file = size_of(val("model"));
    if (auto info = feat_providers::from_gguf(expand_user(val("model")), std::nullopt); info && info->context_max)
        rq.default_ctx = *info->context_max;
    if (auto c = text::parse_int<std::int64_t>(text::trim(val("cache-ram")))) rq.cache_ram_mib = *c;
    std::uint64_t extras = kProcessOverhead;
    if (const auto mm = val("mmproj"); !mm.empty()) extras += size_of(mm) + kProjectorCompute;
    if (const auto draft = val("spec-draft-model"); !draft.empty()) {
        // The draft model keeps its own context of the same size; the estimator measures it when it can.
        std::optional<FitEstimate> de;
        const std::int64_t ctx = last_ctx(args).value_or(0) > 0 ? *last_ctx(args) : rq.default_ctx;
        if (estimate && ctx > 0) de = estimate({"-m", expand_user(draft).string(), "--ctx-size", std::to_string(ctx)});
        const std::uint64_t file = size_of(draft);
        extras += de ? de->total() : file + file / 10 + (std::uint64_t{256} << 20);
    }
    for (const std::string_view key : {"lora", "lora-scaled", "control-vector", "control-vector-scaled"})
        for (const auto& f : weight_entries(val(key), key.ends_with("-scaled"))) extras += size_of(f);
    rq.extras = extras;
    // Room for parallel subagents, where the pool is Astrala's to size: not when the preset fixes the slots, not for
    // embedding models, and not beside a draft model (it would need a second pool of the same size).
    const auto on = [&](std::string_view k) { const auto v = val(k); return !v.empty() && v != "false" && v != "0" && v != "off"; };
    if (config_.subagent_room && val("parallel").empty() && val("kv-unified").empty() && val("kv-unified-per-slot").empty() &&
        val("spec-draft-model").empty() && !on("embedding") && !on("reranking")) {
        const LlamaOptions options = llama_options(config_);
        if (const auto room = config_.subagent_room(); room.slots > 0 && find_option(options, "kv-unified-per-slot")) {
            rq.extra_slots = room.slots;
            rq.extra_tokens = room.slots * room.tokens_each;
            rq.max_pool = room.max_pool;
        }
    }

    auto plan = plan_fit(rq, estimate, name);
    if (!plan) return std::unexpected(plan.error());
    args = apply_fit(std::move(args), *plan);
    if (plan->pool > 0) {
        if (pool != nullptr) *pool = plan->pool;
        // Should the pool fill up after all, the newest request pauses instead of every request failing.
        if (find_option(llama_options(config_), "kv-unified-preempt")) args.emplace_back("--kv-unified-preempt");
    }
    prefix.insert(prefix.end(), args.begin(), args.end());
    return Out{std::move(prefix), std::move(plan->warnings)};
}

void LlamaCppProvider::note_stop() noexcept { last_stop_ms_.store(steady_ms(), std::memory_order_relaxed); }

void LlamaCppProvider::settle_after_stop() const {
    // A stopped model's wired memory goes back a moment after its process exits: wait (at most 5 s) until two readings
    // 250 ms apart agree within 64 MiB, so the next fit does not count the old model.
    if (steady_ms() - last_stop_ms_.load(std::memory_order_relaxed) > 10'000) return;
    std::optional<std::uint64_t> prev;
    for (int i = 0; i < 20; ++i) {
        auto s = proc::spare_memory();
        if (!s) return;
        if (prev && (*s > *prev ? *s - *prev : *prev - *s) < (std::uint64_t{64} << 20)) return;
        prev = *s;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

std::optional<std::string> LlamaCppProvider::memory_watch_pass(proc::LowMemoryWatch& watch) {
    std::vector<std::pair<std::string, std::shared_ptr<LlamaServer>>> all;
    {
        std::lock_guard lock(mu_);
        for (const auto& [n, s] : servers_) all.emplace_back(n, s);
    }
    std::shared_ptr<LlamaServer> victim;
    std::string victim_name;
    std::uint64_t most = 0;
    for (auto& [n, s] : all) {
        const auto pid = s->pid();
        if (!pid) continue;
        const std::uint64_t held = proc::process_footprint(*pid).value_or(0);
        if (!victim || held > most) {
            victim = s;
            victim_name = n;
            most = held;
        }
    }
    if (!victim) {
        watch.reset();   // nothing of ours runs: nothing to count
        return std::nullopt;
    }
    if (!watch.low()) return std::nullopt;
    victim->stop_for_memory(proc::low_memory_message(std::format("the model {}", victim_name)));
    note_stop();
    watch.reset();
    return victim_name;
}

Json LlamaCppProvider::detect(std::stop_token) {
    const auto b = llama_binary(config_);
    return Json::object({{"available", Json(b.has_value())}, {"detail", Json(b ? b->label : "no llama.cpp runtime found")}});
}

Result<Json> LlamaCppProvider::list_models(std::stop_token) {
    Json out = Json::array();
    std::error_code ec;
    for (const auto& name : presets_->llama_sections()) {
        const KeyValues v = presets_->get(name);
        const std::string* model = kv_find(v, "model");
        std::optional<stdfs::path> model_path;
        if (model && !model->empty()) model_path = expand_user(*model);
        if (model_path && is_companion_drafter(model_path->filename().string())) continue;   // added as a model by an older version
        std::optional<std::uint64_t> size;
        bool exists = false;   // an hf-repo preset is never run (no downloads by llama.cpp)
        if (model_path) {
            exists = stdfs::exists(*model_path, ec);
            if (exists) {
                size = stdfs::file_size(*model_path, ec);
                if (ec) size.reset();
                for (const char* extra : {"mmproj", "spec-draft-model"}) {
                    const std::string* x = kv_find(v, extra);
                    if (size && x && !x->empty() && stdfs::exists(*x, ec)) *size += stdfs::file_size(*x, ec);
                }
            }
        }
        const auto colon = name.find(':');
        const std::string quant = colon == std::string::npos ? "" : name.substr(colon + 1);
        auto srv = server(name);
        Json extras = Json::array();
        for (const char* k : {"mmproj", "lora", "lora-scaled", "spec-draft-model"}) {
            if (const auto* x = kv_find(v, k); x && !x->empty()) extras.push_back(Json(k));
        }
        const std::string* label = kv_find(v, "astrala-label");
        const std::string* emb = kv_find(v, "embedding");
        const std::string emb_low = emb ? ascii_lower(*emb) : "";
        const auto ctx = positive_digits(kv_find(v, "ctx-size"));
        out.push_back(Json::object({
            {"name", Json(name)}, {"label", Json(label && !label->empty() ? *label : name)}, {"type", Json("gguf")},
            {"format", Json("gguf")}, {"size", size ? Json(static_cast<unsigned long long>(*size)) : Json()},
            {"quant", quant.empty() ? Json() : Json(quant)},
            {"vision", Json(kv_find(v, "mmproj") && !kv_find(v, "mmproj")->empty())}, {"missing", Json(!exists)},
            {"loaded", Json(srv && srv->ready())}, {"context", ctx ? Json(*ctx) : Json()},
            {"path", model_path ? Json(model_path->string()) : Json()},
            {"embedding", Json(emb_low == "1" || emb_low == "true" || emb_low == "on" || ascii_lower(name).find("embed") != std::string::npos)},
            {"extras", extras}}));
    }
    return out;
}

Status LlamaCppProvider::load(std::string_view name, std::optional<std::int64_t> context) {
    std::shared_ptr<LlamaServer> old;
    auto srv = std::make_shared<LlamaServer>(std::string(name), config_, transport_);
    {
        std::lock_guard lock(mu_);
        if (auto it = servers_.find(name); it != servers_.end()) {
            old = std::move(it->second);
            servers_.erase(it);
        }
    }
    if (old) {
        old->kill();
        note_stop();
    }
    {
        std::lock_guard lock(mu_);
        servers_[std::string(name)] = srv;
    }
    srv->start(*this, context);
    return {};
}

Status LlamaCppProvider::unload(std::string_view name) {
    std::vector<std::shared_ptr<LlamaServer>> victims;
    {
        std::lock_guard lock(mu_);
        if (name.empty()) {
            for (auto& [n, s] : servers_) victims.push_back(std::move(s));
            servers_.clear();
        } else if (auto it = servers_.find(name); it != servers_.end()) {
            victims.push_back(std::move(it->second));
            servers_.erase(it);
        }
    }
    for (auto& s : victims) s->kill();
    if (!victims.empty()) note_stop();
    return {};
}

void LlamaCppProvider::shutdown() noexcept { (void)unload(""); }

Json LlamaCppProvider::status(std::string_view name) const {
    std::shared_ptr<LlamaServer> srv;
    {
        std::lock_guard lock(mu_);
        if (name.empty()) {
            if (!servers_.empty()) srv = servers_.begin()->second;
        } else if (auto it = servers_.find(name); it != servers_.end()) {
            srv = it->second;
        }
    }
    if (!srv)
        return Json::object({{"state", Json("idle")}, {"model", Json()}, {"error", Json()}, {"progress", Json()},
                             {"memory_bytes", Json()}, {"pid", Json()}, {"warnings", Json::array()}, {"backend", Json("llama.cpp")}});
    return srv->status();
}

std::vector<std::string> LlamaCppProvider::loaded() const {
    std::vector<std::pair<std::string, std::shared_ptr<LlamaServer>>> all;
    {
        std::lock_guard lock(mu_);
        for (const auto& [n, s] : servers_) all.emplace_back(n, s);
    }
    std::vector<std::string> out;
    for (auto& [n, s] : all) if (s->pid()) out.push_back(n);
    return out;
}

bool LlamaCppProvider::verify_unloaded(std::string_view name) {
    if (auto srv = server(name); srv && srv->pid()) return false;
    const auto me = static_cast<std::int64_t>(self_pid());
    for (const auto& s : find_servers(config_.runtime)) if (s.model == std::optional<std::string>(std::string(name)) && s.owner == me) return false;
    return true;
}

std::optional<std::int64_t> LlamaCppProvider::context_size(std::string_view name) const {
    if (auto srv = server(name)) {
        if (auto n = srv->n_ctx(); n && *n) return n;
    }
    const KeyValues v = presets_->effective(std::format("llamacpp::{}", name));
    return positive_digits(kv_find(v, "ctx-size"));
}

bool LlamaCppProvider::supports_vision(std::string_view name) const {
    if (auto srv = server(name); srv && srv->ready()) return srv->vision();
    const KeyValues v = presets_->get(name);
    const std::string* m = kv_find(v, "mmproj");
    return m != nullptr && !m->empty();
}

std::optional<int> LlamaCppProvider::concurrency(std::string_view name) const {
    const KeyValues v = presets_->effective(std::format("llamacpp::{}", name));
    auto p = positive_digits(kv_find(v, "parallel"));
    if (!p || *p > 4096) return std::nullopt;
    return static_cast<int>(*p);
}

std::optional<app::ContextPool> LlamaCppProvider::context_pool(std::string_view name) const {
    auto srv = server(name);
    if (!srv) return std::nullopt;
    const KeyValues v = presets_->effective(std::format("llamacpp::{}", name));
    const auto* parallel = kv_find(v, "parallel");
    return srv->context_pool(parallel != nullptr && !parallel->empty());
}

std::set<std::string> LlamaCppProvider::request_features(std::string_view) const {
    return {"seed", "stop", "json", "json_schema", "grammar", "prefill"};
}

std::optional<std::int64_t> LlamaCppProvider::memory_bytes() const {
    std::vector<std::shared_ptr<LlamaServer>> all;
    {
        std::lock_guard lock(mu_);
        for (const auto& [n, s] : servers_) all.push_back(s);
    }
    std::optional<std::int64_t> total;
    for (auto& s : all) {
        if (auto p = s->pid()) {
            if (auto f = proc::process_footprint(*p)) total = total.value_or(0) + static_cast<std::int64_t>(*f);
        }
    }
    return total;
}

Json LlamaCppProvider::props(std::string_view name) const {
    auto srv = server(name);
    return srv ? srv->props() : Json::object();
}

void LlamaCppProvider::stream(std::string_view name, const app::ChatRequest& request, const app::ProviderSink& sink, std::stop_token stop) {
    auto srv = server(name);
    auto ep = srv ? srv->endpoint() : std::nullopt;
    if (!ep) {
        app::ProviderEvent e;
        e.kind = app::ProviderEvent::Kind::error;
        e.text = std::format("{} is not loaded (llama.cpp is {}).", name, srv ? srv->state() : "idle");
        (void)sink(e);
        return;
    }
    transport_->chat(ep->first, ep->second, name, request, srv->vision(), sink, stop);
    ep->second.assign(ep->second.size(), '\0');
}

Result<std::vector<std::vector<float>>> LlamaCppProvider::embed(std::string_view name, const std::vector<std::string>& texts,
                                                                std::stop_token stop) {
    auto srv = server(name);
    auto ep = srv ? srv->endpoint() : std::nullopt;
    if (!ep) return fail("unavailable", std::format("{} is not loaded.", name), 503);
    auto r = transport_->embed(ep->first, ep->second, name, texts, stop);
    ep->second.assign(ep->second.size(), '\0');
    return r;
}

std::optional<feat_providers::ModelInfo> LlamaCppProvider::static_info(std::string_view name) {
    const KeyValues v = presets_->get(name);
    const std::string* model = kv_find(v, "model");
    if (model == nullptr || model->empty()) return std::nullopt;
    std::optional<stdfs::path> mmproj;
    if (const std::string* m = kv_find(v, "mmproj"); m && !m->empty()) mmproj = expand_user(*m);
    auto info = feat_providers::from_gguf(expand_user(*model), mmproj);
    if (!info) return std::nullopt;
    return *info;
}

std::optional<feat_providers::ModelInfo> LlamaCppProvider::live_info(std::string_view name) {
    auto srv = server(name);
    if (!srv || !srv->ready()) return std::nullopt;
    const Json p = srv->props();
    if (!p.is_object() || p.size() == 0) return std::nullopt;
    return feat_providers::from_llamacpp_props(p);
}

std::vector<std::string> LlamaCppProvider::sweep_strays() {
    std::set<int> known;
    {
        std::vector<std::shared_ptr<LlamaServer>> all;
        {
            std::lock_guard lock(mu_);
            for (const auto& [n, s] : servers_) all.push_back(s);
        }
        for (auto& s : all) if (auto p = s->pid()) known.insert(*p);
    }
    std::vector<std::string> out;
    const auto me = static_cast<std::int64_t>(self_pid());
    for (const auto& srv : find_servers(config_.runtime)) {
        if (srv.owner == me && !known.contains(srv.pid)) {
            (void)stop_pid(srv.pid);
            out.push_back(std::format("llamacpp::{}", srv.model.value_or("None")));
        }
    }
    return out;
}

Json LlamaCppProvider::public_info() const {
    const auto b = llama_binary(config_);
    return Json::object({{"id", Json("llamacpp")}, {"kind", Json("llamacpp")}, {"label", Json("llama.cpp")}, {"url", Json()},
                         {"enabled", Json(true)}, {"available", Json(b.has_value())},
                         {"detail", Json(b ? b->label : "no llama.cpp runtime found")}, {"has_key", Json(false)},
                         {"managed", Json(true)}, {"models", Json(static_cast<unsigned long long>(presets_->llama_sections().size()))}});
}


// ------------------------------------------------------------------ rerank mode (imagegen.py Reranker)

namespace {

std::string rerank_marker(const stdfs::path& runtime) {
    std::error_code ec;
    auto rt = stdfs::weakly_canonical(runtime, ec);
#if ASTRALA_WINDOWS
    return ((ec ? runtime : rt) / "rerank-").string();
#else
    return (ec ? runtime : rt).string() + "/rerank-";
#endif
}

bool inside(const stdfs::path& child, const stdfs::path& root) {
    const auto rel = child.lexically_relative(root);
    return !rel.empty() && rel != "." && *rel.begin() != "..";
}

}   // namespace

std::vector<int> reap_rerank_strays(const stdfs::path& runtime) {
    const std::string marker = rerank_marker(runtime);
    std::vector<int> out;
    for (const auto& row : ps()) {
        if (row.ppid != 1 || row.cmd.find("--rerank") == std::string::npos || row.cmd.find("--api-key-file") == std::string::npos ||
            row.cmd.find(marker) == std::string::npos)
            continue;
#if !ASTRALA_WINDOWS
        ::kill(-row.pid, SIGKILL);   // it leads its own session: the whole group
#endif
        if (stop_pid(row.pid, std::chrono::milliseconds(2000))) out.push_back(row.pid);
    }
    return out;
}

LlamaReranker::LlamaReranker(LlamaRerankerOptions options) : o_(std::move(options)) {
    auto pol = netclient::Policy::local_owner();
    pol.allowed_hosts = {"127.0.0.1"};
    pol.allowed_methods = {"GET", "POST"};
    client_ = std::make_shared<const netclient::Client>(std::move(pol));
    (void)reap_rerank_strays(o_.runtime.runtime);
}

LlamaReranker::~LlamaReranker() { stop(); }

bool LlamaReranker::alive() const {
    std::lock_guard lock(mu_);
    return proc_.has_value() && proc_->running();
}

std::optional<int> LlamaReranker::pid() const {
    std::lock_guard lock(mu_);
    if (!proc_) return std::nullopt;
    return proc_->pid();
}

std::uint16_t LlamaReranker::port() const {
    std::lock_guard lock(mu_);
    return proc_ ? port_ : 0;
}

void LlamaReranker::stop() noexcept {
    std::lock_guard call(call_mu_);
    stop_locked();
}

void LlamaReranker::stop_locked() noexcept {
    std::lock_guard lock(mu_);
    if (proc_) {
        (void)proc_->stop(o_.stop_grace);   // SIGTERM to the group, grace, then the whole tree is killed
        proc_.reset();
    }
    if (guardian_) {
        (void)guardian_->stop(std::chrono::milliseconds(3000));
        guardian_.reset();
    }
    std::error_code ec;
    if (!key_file_.empty()) stdfs::remove(key_file_, ec);
    if (!profile_file_.empty()) stdfs::remove(profile_file_, ec);
    key_file_.clear();
    profile_file_.clear();
    key_.assign(key_.size(), '\0');
    key_.clear();
    path_.clear();
    port_ = 0;
}

bool LlamaReranker::reap(double idle_seconds, std::optional<double> now) {
    std::unique_lock call(call_mu_, std::try_to_lock);
    if (!call.owns_lock()) return false;   // a request is running
    {
        std::lock_guard lock(mu_);
        if (!proc_ || !proc_->running() || idle_seconds <= 0 || now.value_or(now_seconds()) - last_used_ < idle_seconds) return false;
    }
    stop_locked();
    return true;
}

Result<stdfs::path> LlamaReranker::check_model(std::string_view model_path) const {
    const auto refuse = [] { return fail("forbidden", "The reranker model must be a GGUF file in the model library.", 403); };
    if (model_path.empty() || model_path.find("://") != std::string_view::npos || model_path.find('\0') != std::string_view::npos)
        return refuse();
    const stdfs::path given(model_path);
    if (!given.is_absolute() || !ascii_lower(given.filename().string()).ends_with(".gguf")) return refuse();
    std::error_code ec;
    const auto real = stdfs::canonical(given, ec);
    if (ec || !stdfs::is_regular_file(real, ec)) return refuse();
    const auto parent = stdfs::weakly_canonical(given.parent_path(), ec);
    bool ok = false;
    for (const auto& root : o_.model_roots ? o_.model_roots() : std::vector<stdfs::path>{}) {
        std::error_code rec;
        const auto r = stdfs::weakly_canonical(root, rec);
        if (rec) continue;
        if (inside(parent / given.filename(), r) && inside(real, r)) ok = true;
    }
    if (!ok) return refuse();
    if (auto st = require_safe_file(given, "This reranker"); !st) return std::unexpected(st.error());
    return given;
}

Status LlamaReranker::start_locked(const stdfs::path& path) {
    stop_locked();
    const auto binary = llama_binary(o_.runtime);
    if (!binary) return fail("unavailable", "llama.cpp is not installed, so reranking is not available.", 503);
    if (o_.before_start) {
        if (auto no = o_.before_start(Json::object({{"model", Json(path.string())}, {"kind", Json("reranker")}})))
            return fail("license", no->message, no->status);
    }
    std::lock_guard lock(mu_);
    std::error_code ec;
    stdfs::create_directories(o_.runtime.runtime, ec);
    stdfs::create_directories(o_.runtime.logs, ec);
    const auto rt = stdfs::weakly_canonical(o_.runtime.runtime, ec);
    const std::string tag = ids::token_hex(8);
    port_ = free_port();
    key_ = ids::token_urlsafe(24);
    key_file_ = rt / std::format("rerank-{}.key", tag);
    {
#if ASTRALA_WINDOWS
        auto fd = fs::open_beneath(key_file_.parent_path(), key_file_.filename().string(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (!fd || !fd->write_all(key_)) return fail("io", "The reranker failed to start (see logs/rerank.log).", 500);
#else
        const int fd = ::open(key_file_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return fail("io", "The reranker failed to start (see logs/rerank.log).", 500);
        const bool wrote = ::write(fd, key_.data(), key_.size()) == static_cast<ssize_t>(key_.size());
        ::close(fd);
        if (!wrote) return fail("io", "The reranker failed to start (see logs/rerank.log).", 500);
#endif
    }
    proc::SpawnOptions o;
    o.argv = binary->prefix;
    for (std::string a : {"-m", path.string().c_str(), "--rerank", "--host", "127.0.0.1", "--port"}) o.argv.push_back(std::move(a));
    o.argv.push_back(std::to_string(port_));
    for (std::string a : {"--api-key-file", key_file_.string().c_str(), "--no-webui", "--offline", "-c", "8192", "-ub", "8192", "-b", "8192"})
        o.argv.push_back(std::move(a));
    o.env = proc::Environment::from_parent({"PATH", "HOME", "TMPDIR", "LANG", "LC_ALL"});   // imagegen._child_env
    point_caches_at_models(o.env);
    isolate_llama_config(o.env, o_.runtime.runtime);
    o.cwd = o_.runtime.root;
    o.in = proc::Stdio::null();
    o.out = proc::Stdio::file(o_.runtime.logs / "rerank.log", true);
    o.err = proc::Stdio::to_stdout();
    o.group = proc::Group::new_session;
    if (o_.runtime.sandbox) {
        profile_file_ = rt / std::format("rerank-{}.sb", tag);
        auto policy = llama_sandbox_policy(o_.runtime, o.argv);
        auto wrapped = proc::wrap_in_sandbox(std::move(o), policy, profile_file_);
        if (!wrapped) return fail("io", "The reranker failed to start (see logs/rerank.log).", 500);
        o = std::move(*wrapped);
    }
    auto p = proc::Process::spawn(o);
    if (!p) return fail("io", "The reranker failed to start (see logs/rerank.log).", 500);
    proc_.emplace(std::move(*p));
    if (o_.runtime.guardian) {
        if (auto g = proc::launch_guardian(proc_->pid(), o_.runtime.guardian_exe)) guardian_.emplace(std::move(*g));
    }
    path_ = path.string();
    return {};
}

Result<std::vector<double>> LlamaReranker::scores(std::string_view model_path, std::string_view query,
                                                  const std::vector<std::string>& documents, std::stop_token stop) {
    auto path = check_model(model_path);   // before anything starts
    if (!path) return std::unexpected(path.error());
    std::lock_guard call(call_mu_);
    bool running = false;
    {
        std::lock_guard lock(mu_);
        running = proc_ && proc_->running() && path_ == path->string();
    }
    if (!running) {
        if (auto st = start_locked(*path); !st) {
            stop_locked();
            return std::unexpected(st.error());
        }
        // Wait for /health (with the key, as Python) while the child lives.
        const auto until = std::chrono::steady_clock::now() + o_.ready_timeout;
        bool ready = false;
        while (std::chrono::steady_clock::now() < until && !stop.stop_requested()) {
            std::uint16_t port = 0;
            std::string auth;
            {
                std::lock_guard lock(mu_);
                if (!proc_ || !proc_->running()) {
                    proc_.reset();   // reaped by running(); stop_locked cleans the files
                    break;
                }
                port = port_;
                auth = "Bearer " + key_;
            }
            netclient::Request r;
            r.url = std::format("http://127.0.0.1:{}/health", port);
            r.headers.push_back({"Authorization", auth});
            netclient::Limits l;
            l.total_timeout = std::chrono::milliseconds(2000);
            l.connect_timeout = std::chrono::milliseconds(2000);
            l.max_redirects = 0;
            auto resp = client_->fetch(r, l, stop);
            auth.assign(auth.size(), '\0');
            r.headers.back().value.assign(r.headers.back().value.size(), '\0');
            if (resp && resp->status == 200) {
                ready = true;
                break;
            }
            std::this_thread::sleep_for(kRerankReadyPoll);
        }
        if (!ready) {
            bool died = false;
            {
                std::lock_guard lock(mu_);
                died = !proc_ || !proc_->running();
            }
            stop_locked();
            if (died) return fail("io", "The reranker failed to start (see logs/rerank.log).", 500);
            return fail("timeout", "The reranker did not become ready in time.", 504);
        }
    }
    std::uint16_t port = 0;
    std::string auth;
    {
        std::lock_guard lock(mu_);
        last_used_ = now_seconds();
        port = port_;
        auth = "Bearer " + key_;
    }
    Json docs = Json::array();
    for (const auto& d : documents) docs.push_back(Json(d));
    netclient::Request r;
    r.method = "POST";
    r.url = std::format("http://127.0.0.1:{}/v1/rerank", port);
    r.headers.push_back({"Content-Type", "application/json"});
    r.headers.push_back({"Authorization", auth});
    r.body = Json::object({{"query", Json(query)}, {"documents", docs}}).dump();
    netclient::Limits l;
    l.total_timeout = o_.request_timeout;
    l.max_body = 64u << 20;
    l.truncate_oversize = false;
    l.max_redirects = 0;
    auto resp = client_->fetch(r, l, stop);
    auth.assign(auth.size(), '\0');
    r.headers.back().value.assign(r.headers.back().value.size(), '\0');
    {
        std::lock_guard lock(mu_);
        last_used_ = now_seconds();
    }
    if (!resp) return fail("upstream", std::format("The reranker answered {}.", 0), 502);
    if (resp->status >= 400) return fail("upstream", std::format("The reranker answered {}.", resp->status), 502);
    std::vector<double> out(documents.size(), 0.0);
    auto j = Json::parse(resp->body);
    if (j && j->is_object()) {
        for (const auto& item : (*j)["results"].items()) {
            const auto i = item["index"].int_or(-1);
            if (i >= 0 && static_cast<std::size_t>(i) < out.size()) out[static_cast<std::size_t>(i)] = item["relevance_score"].double_or(0.0);
        }
    }
    return out;
}

}   // namespace astrala::feat_localmodels
