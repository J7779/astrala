// Shared helpers of the real-model suite (test_real_*.cpp, run by cpp/tests/run_real_models.sh).
//
// Every test here drives a real astrala-server over HTTP, as the web UI and API clients do, with real GGUF / safetensors
// weights read (never written) from the Hugging Face cache and the engine program from $ASTRALA_ENGINES_DIR
// (default <repo>/engines/build/bin). They skip unless ASTRALA_REAL_MODEL=1. Slow parts (the 35B model, video) also
// skip when ASTRALA_REAL_SKIP_SLOW=1.
//
// Safety rules of the suite (the owner's):
//   - every server gets ASTRALA_DATA in a fresh folder under .test-data/<owner>/ (the runner sets
//     ASTRALA_KIT_OWNER=realmodels), ASTRALA_MODELS in a scratch folder and a scratch working folder (cwd) for the
//     agent's file tools; the owner's data, ./data, ./models and ./dist are never used;
//   - one big model at a time: before a load the free memory is checked (skip with the reason when it cannot fit);
//   - nothing is downloaded (the server runs llama.cpp with --offline; HF_HUB_OFFLINE=1).
//
// Measurements (tok/s, memory minimum, the context the memory fit chose) are appended to $ASTRALA_REAL_METRICS as
// "<test>\t<key>\t<value>" lines; the runner prints them in its summary.
#pragma once

#if ASTRALA_MACOS
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <sys/sysctl.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "i5_util.hpp"

namespace rm {

using astrala::Json;
using namespace astrala::kit;
using i5::has;
using i5::key;
using i5::nth;
using i5::user_msg;

inline constexpr std::uint64_t kGiB = std::uint64_t{1} << 30;

// ---------------------------------------------------------------------------------------------------- stages

inline void require_real() {
    if (getenv_str("ASTRALA_REAL_MODEL").value_or("") != "1")
        skip("real-model test: run cpp/tests/run_real_models.sh (or set ASTRALA_REAL_MODEL=1)");
}
inline void require_not_slow(std::string_view what) {
    if (getenv_str("ASTRALA_REAL_SKIP_SLOW").value_or("") == "1") skip(std::format("{}: slow part, ASTRALA_REAL_SKIP_SLOW=1", what));
}

// ---------------------------------------------------------------------------------------------------- files

inline stdfs::path hub() {
    if (auto v = getenv_str("HF_HUB_CACHE"); v && !v->empty()) return *v;
    return stdfs::path(getenv_str("HOME").value_or("")) / ".cache" / "huggingface" / "hub";
}
// <hub>/models--<org>--<name>/snapshots/<any>/<file>, or "" when it is not in the cache.
inline std::string hub_file(std::string_view repo, std::string_view file) {
    std::string dashed(repo);
    for (std::size_t p; (p = dashed.find('/')) != std::string::npos;) dashed.replace(p, 1, "--");
    const auto snaps = hub() / ("models--" + dashed) / "snapshots";
    std::error_code ec;
    if (!stdfs::is_directory(snaps, ec)) return {};
    for (const auto& s : stdfs::directory_iterator(snaps, ec))
        if (stdfs::exists(s.path() / file, ec)) return (s.path() / file).string();
    return {};
}

struct Gguf {
    std::string qwen3_4b = hub_file("unsloth/Qwen3-4B-GGUF", "Qwen3-4B-Q4_K_M.gguf");
    std::string lfm = hub_file("ggml-org/LFM3-Omni-2B-GGUF", "LFM3-Omni-2B-Q4_K_M.gguf");
    std::string lfm_mmproj = hub_file("ggml-org/LFM3-Omni-2B-GGUF", "mmproj-LFM3-Omni-2B-Q8_0.gguf");
    std::string vl8b = hub_file("Qwen/Qwen3-VL-8B-Instruct-GGUF", "Qwen3VL-8B-Instruct-Q8_0.gguf");
    std::string vl8b_mmproj = hub_file("Qwen/Qwen3-VL-8B-Instruct-GGUF", "mmproj-Qwen3VL-8B-Instruct-F16.gguf");
    std::string reranker = hub_file("ggml-org/Qwen3-Reranker-0.6B-Q8_0-GGUF", "qwen3-reranker-0.6b-q8_0.gguf");
    std::string q35 = hub_file("synthetic0x/Qwen4-35B-A3B-Heretic-GGUF", "Qwen4-35B-A3B-Heretic-Q4_K_M.gguf");
    std::string q35_mmproj = hub_file("synthetic0x/Qwen4-35B-A3B-Heretic-GGUF", "mmproj-Qwen4-35B-A3B-Heretic-BF16.gguf");
    std::string q35_mtp = hub_file("synthetic0x/Qwen4-35B-A3B-Heretic-GGUF", "mtp-Qwen4-35B-A3B-Heretic-Q4_K_M.gguf");
};
inline const Gguf& gguf() {
    static const Gguf g;
    return g;
}

inline std::uint64_t file_size_or0(const std::string& p) {
    std::error_code ec;
    const auto s = p.empty() ? 0 : stdfs::file_size(p, ec);
    return ec ? 0 : static_cast<std::uint64_t>(s);
}

// ---------------------------------------------------------------------------------------------------- memory

// What the Mac can still hand out, as vm_stat counts it: free + speculative + file-backed (external) pages.
// Linux: MemAvailable of /proc/meminfo (the kernel's own estimate of the same thing).
inline std::uint64_t available_bytes() {
#if ASTRALA_MACOS
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &n) != KERN_SUCCESS) return 0;
    vm_size_t page = 0;
    if (host_page_size(mach_host_self(), &page) != KERN_SUCCESS) page = 16384;
    const std::uint64_t pages = std::uint64_t{vm.free_count} + vm.speculative_count + vm.external_page_count;
    return pages * page;
#else
    std::ifstream f("/proc/meminfo");
    std::string name, unit;
    std::uint64_t kb = 0;
    while (f >> name >> kb >> unit) {
        if (name == "MemAvailable:") return kb * 1024;
    }
    return 0;
#endif
}
inline double gb(std::uint64_t b) { return static_cast<double>(b) / 1e9; }

// Skips the test when `need` bytes plus the 1 GiB reserve and `margin` clearly cannot fit now.
inline void require_memory(std::uint64_t need, std::string_view what, std::uint64_t margin = 2 * kGiB) {
    const auto avail = available_bytes();
    if (avail < need + kGiB + margin)
        skip(std::format("{} needs about {:.1f} GB and only {:.1f} GB is available now (other apps); not loaded", what, gb(need),
                         gb(avail)));
}

// Samples available_bytes() every `period` on its own thread; min() is the lowest reading.
class MemorySampler {
public:
    explicit MemorySampler(double period = 0.25) : period_(period) {
        thread_ = std::jthread([this](std::stop_token st) {
            while (!st.stop_requested()) {
                const auto a = available_bytes();
                {
                    std::scoped_lock l(mu_);
                    if (a > 0 && (min_ == 0 || a < min_)) min_ = a;
                    ++samples_;
                }
                sleep_s(period_);
            }
        });
    }
    MemorySampler(const MemorySampler&) = delete;
    MemorySampler& operator=(const MemorySampler&) = delete;
    ~MemorySampler() { stop(); }
    void stop() {
        if (thread_.joinable()) {
            thread_.request_stop();
            thread_.join();
        }
    }
    std::uint64_t min() {
        std::scoped_lock l(mu_);
        return min_;
    }
    int samples() {
        std::scoped_lock l(mu_);
        return samples_;
    }

private:
    double period_;
    std::mutex mu_;
    std::uint64_t min_ = 0;
    int samples_ = 0;
    std::jthread thread_;
};

// ---------------------------------------------------------------------------------------------------- metrics

inline void metric(std::string_view k, const std::string& v) {
    std::fprintf(stderr, "METRIC %s %.*s=%s\n", std::string(current_test_name()).c_str(), static_cast<int>(k.size()), k.data(), v.c_str());
    const auto path = getenv_str("ASTRALA_REAL_METRICS");
    if (!path || path->empty()) return;
    static std::mutex mu;
    std::scoped_lock l(mu);
    std::ofstream out(*path, std::ios::app);
    out << current_test_name() << '\t' << k << '\t' << v << '\n';
}
inline void metric(std::string_view k, double v) { metric(k, std::format("{:.2f}", v)); }

// ---------------------------------------------------------------------------------------------------- servers

inline stdfs::path engines_dir() {
    if (auto v = getenv_str("ASTRALA_ENGINES_DIR"); v && !v->empty()) return *v;
    return repo_root() / "engines" / "build" / "bin";
}
inline void require_engine() {
    if (!path_exists(engines_dir() / "astrala-engine")) skip("no astrala-engine in " + engines_dir().string());
}

// One [section] of models.ini.
inline std::string section(std::string_view name, const std::vector<std::pair<std::string, std::string>>& kv) {
    std::string s = std::format("\n[{}]\n", name);
    for (const auto& [k, v] : kv) s += std::format("{} = {}\n", k, v);
    return s;
}

struct RealSite {
    stdfs::path data, work;
};
// A scratch data folder (make_data: config.json + models.ini) with `ini` appended, a scratch working folder for the
// file tools (settings.cwd), long idle unload and no preload unless `settings` says otherwise.
inline RealSite make_site(std::string_view name, const std::string& ini, const Json& settings = Json::object()) {
    Json s = J(R"({"idle_unload_seconds": 1800, "preload_on_open": false, "permission_mode": "ask"})");
    const auto data = make_data(name, {.settings = Json::object(), .lfm = false, .extra_ini = ini});
    const auto work = data.parent_path() / "work";
    stdfs::create_directories(work);
    stdfs::create_directories(data.parent_path() / "models");
    s.set("cwd", work.string());
    for (const auto& [k, v] : settings.members()) s.set(k, v);
    // make_data wrote its own settings; merge ours over them.
    Json cfg = J(read_file(data / "config.json"));
    Json merged = cfg["settings"].is_object() ? cfg["settings"] : Json::object();
    for (const auto& [k, v] : s.members()) merged.set(k, v);
    cfg.set("settings", merged);
    write_file(data / "config.json", cfg.dump());
    return {data, work};
}
// The server environment of a real run: the engine folder, a scratch models folder, offline. Models come from
// models.ini (absolute paths into the HF cache, read only) and from clone_repo.
inline ServerOptions real_options(const RealSite& site) {
    ServerOptions o;
    o.env = {{"ASTRALA_ENGINES_DIR", engines_dir().string()},
             {"ASTRALA_MODELS", (site.data.parent_path() / "models").string()},
             {"HF_HUB_OFFLINE", "1"}};   // HF_HOME stays the kit's scratch folder: the owner's cache is never the server's
    return o;
}

// The server's model library is <data>/models/hub only (a symlink that leaves it is refused as "not in the model
// library"). A repository of the owner's Hugging Face cache is made visible there as APFS clones (cp -c, clonefile(2)):
// new files that share the blocks, instant and without extra space; the owner's files are only read, never linked,
// moved or changed, and a write to a clone would not reach them. `files` empty = the whole snapshot.
inline bool clone_repo(const RealSite& site, std::string_view repo, const std::vector<std::string>& files = {}) {
    std::string dashed(repo);
    for (std::size_t p; (p = dashed.find('/')) != std::string::npos;) dashed.replace(p, 1, "--");
    const auto snaps = hub() / ("models--" + dashed) / "snapshots";
    std::error_code ec;
    if (!stdfs::is_directory(snaps, ec)) return false;
    stdfs::path src;
    for (const auto& s : stdfs::directory_iterator(snaps, ec)) {
        bool all = true;
        for (const auto& f : files) all = all && stdfs::exists(s.path() / f, ec);
        if (all) {
            src = s.path();
            break;
        }
    }
    if (src.empty()) return false;
    const auto repo_dir = site.data / "models" / "hub" / ("models--" + dashed);
    const auto dst = repo_dir / "snapshots" / src.filename();
    std::vector<std::string> list = files;
    if (list.empty())
        for (stdfs::recursive_directory_iterator it(src, ec), end; !ec && it != end; it.increment(ec))
            if (stdfs::is_regular_file(it->path(), ec)) list.push_back(it->path().lexically_relative(src).string());
    for (const auto& f : list) {
        const auto real = stdfs::canonical(src / f, ec);   // the blob behind the snapshot's symlink
        if (ec) return false;
        const auto to = dst / f;
        stdfs::create_directories(to.parent_path());
        if (path_exists(to)) continue;
        const auto r = run_command({"/bin/cp", "-c", real.string(), to.string()}, environ_pairs());
        if (r.returncode != 0) return false;
    }
    stdfs::create_directories(repo_dir / "refs");
    write_file(repo_dir / "refs" / "main", src.filename().string());
    return true;
}

// POST /api/models/load and wait for ready; returns the status. Throws with the server's error.
inline Json load(Client& c, std::string_view model, double timeout = 600) { return c.load(model, timeout); }

// Unloads everything that is loaded and waits until /api/models/loaded is empty.
inline void unload_all(Client& c) {
    const Json l = c.get("/api/models/loaded");
    for (const auto& m : l["loaded"].items()) {
        const Json id = m["model"].is_string() ? m["model"] : m["id"];
        (void)c.post("/api/models/unload", obj({{"model", id}}));
    }
    (void)wait_for([&] { return c.get("/api/models/loaded")["loaded"].size() == 0; }, 30);
}

// The last stats event of a chat (tps, output_tokens, finish_reason ...), or null.
inline Json last_stats(const ChatResult& r) { return r.stats.empty() ? Json() : r.stats.back(); }

inline std::string trim(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string_view::npos) return {};
    return std::string(s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1));
}
inline std::string lower(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}
inline std::string join(const std::vector<std::string>& v, std::string_view sep = "; ") {
    std::string out;
    for (const auto& x : v) {
        if (!out.empty()) out += sep;
        out += x;
    }
    return out;
}
inline std::string tail(const std::string& s, std::size_t n = 3000) { return s.size() > n ? s.substr(s.size() - n) : s; }

// A plain-chat body for a model: no tools, reasoning off, short replies.
inline Json chat_body(std::string_view model, Json settings = Json::object(), Json extra = Json::object()) {
    Json s = J(R"({"reasoning": "off", "max_tokens": 200, "tools_enabled": false})");
    for (const auto& [k, v] : settings.members()) s.set(k, v);
    Json b = obj({{"model", Json(model)}, {"settings", s}});
    for (const auto& [k, v] : extra.members()) b.set(k, v);
    return b;
}

}   // namespace rm
