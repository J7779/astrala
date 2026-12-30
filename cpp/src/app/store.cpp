// Python matched: astrala/paths.py (env, ROOT/DATA/WORKSPACE/MODELS and the derived paths, HF_HUB, ensure_dirs),
// astrala/store.py (DEFAULT_SETTINGS, SECRET_SETTINGS, DEFAULT_SUBAGENTS, write_json, Store: load, setdefault,
// v1 model id upgrade, settings, public_settings, update_settings, save).
#include <sys/stat.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <format>

#include "astrala/app/limits.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/platform/paths.hpp"
#include "astrala/proc/guardian.hpp"
#include "internal.hpp"

namespace astrala::app {

namespace stdfs = std::filesystem;

std::optional<std::string> path_env(std::string_view name) {
    for (const char* prefix : {"ASTRALA_", "ORRERY_"}) {
        const std::string key = prefix + std::string(name);
        if (const char* v = std::getenv(key.c_str()); v != nullptr && *v != '\0') return std::string(v);
    }
    return std::nullopt;
}

namespace {

std::string expand_user(std::string p) {
    if (p == "~" || p.starts_with("~/")) {
        if (const char* home = std::getenv("HOME")) p = std::string(home) + p.substr(1);
    }
    return p;
}

// Path(p).expanduser().resolve() (non-strict).
std::string resolved(const std::string& p) {
    std::error_code ec;
    stdfs::path path = stdfs::absolute(expand_user(p), ec);
    auto canon = stdfs::weakly_canonical(path, ec);
    return (ec ? path : canon).lexically_normal().string();
}

bool has_shell(const stdfs::path& dir) {
    std::error_code ec;
    return stdfs::is_regular_file(dir / "static" / "index.html", ec);
}

}   // namespace

Result<std::string> find_root(std::string_view explicit_root) {
    if (!explicit_root.empty()) return resolved(std::string(explicit_root));
    if (const char* env = std::getenv("ASTRALA_ROOT"); env != nullptr && *env != '\0') return resolved(env);
    auto exe = proc::current_executable();
    if (!exe) return std::unexpected(exe.error());
    for (stdfs::path dir = exe->parent_path(); !dir.empty(); dir = dir.parent_path()) {
        if (has_shell(dir)) return resolved(dir.string());
        if (dir == dir.root_path()) break;
    }
    return fail("not_found", "The program files (static/index.html) were not found next to the executable; pass --root or set ASTRALA_ROOT.");
}

Paths resolve_paths(std::string_view root_in) {
    Paths p;
    p.root = std::string(root_in);
    // The data folder (and the model cache under it) never defaults to the program folder: platform::data_dir() is
    // ASTRALA_DATA, else ~/Library/Application Support/Astrala.
    p.data = resolved(platform::data_dir().string());
    p.workspace = resolved(path_env("WORKSPACE").value_or(p.root + "/workspace"));
    p.models = resolved(path_env("MODELS").value_or(platform::models_dir().string()));   // embeddings/ etc.
    p.chats_legacy = p.data + "/chats";
    p.uploads = p.data + "/uploads";
    p.agents = p.data + "/agents";
    p.runtime = p.data + "/runtime";
    p.logs = p.data + "/logs";
    p.lora = p.data + "/lora";
    p.kb_files = p.data + "/kb";
    p.icons = p.data + "/icons";
    p.backups = p.data + "/backups";
    p.db_path = p.data + "/astrala.db";
    p.legacy_db_path = p.data + "/orrery.db";
    p.presets_path = p.data + "/models.ini";
    p.config_path = p.data + "/config.json";
    // Downloads and the library scan use Astrala's own cache only (HF_HOME / ~/.cache/huggingface are read only by
    // the explicit import, platform::import_hf_cache).
    p.hf_hub = resolved(platform::hf_hub_dir().string());
    return p;
}

Status ensure_dirs(const Paths& p) {
    for (const std::string* d : {&p.data, &p.uploads, &p.agents, &p.runtime, &p.logs, &p.lora, &p.kb_files, &p.icons,
                                 &p.workspace, &p.models}) {
        if (auto st = fs::create_directories(*d, 0700); !st) return st;
    }
    return {};
}

// ---------------------------------------------------------------- store.py

namespace {

constexpr std::string_view kDefaultSystemPrompt =
    "You are a capable assistant running locally on the user's Mac. When a task calls for it, use your tools: read, "
    "write and edit files, run terminal commands, search the web and fetch pages. Check files and command output "
    "instead of guessing, and say plainly when something failed. Keep answers concise and use Markdown.";

constexpr std::array<std::string_view, 1> kSecretSettings = {"hf_token"};

constexpr std::string_view kDefaultSubagents = R"JSON([
 {"id": "explorer", "name": "explorer", "enabled": true, "model": "",
  "description": "Read-only codebase and file explorer. Use it to locate files, read code and report findings without changing anything.",
  "system_prompt": "You are a fast, read-only explorer. Use the search and read tools to answer the task you were given. Never modify anything. Finish with a short report: what you found, with file paths and line numbers.",
  "tools": ["read_file", "list_directory", "glob", "grep"]},
 {"id": "coder", "name": "coder", "enabled": true, "model": "",
  "description": "Implements a well-defined coding task: edits files, runs commands and tests, then reports what changed.",
  "system_prompt": "You are a careful software engineer. Read the relevant files before editing, make the smallest change that solves the task, and run it or its tests when you can. Finish with a summary of the files you changed and anything that still fails.",
  "tools": ["read_file", "write_file", "edit_file", "list_directory", "glob", "grep", "run_command", "todo_write"]},
 {"id": "researcher", "name": "researcher", "enabled": true, "model": "",
  "description": "Web researcher. Searches the web, reads pages and returns a sourced summary.",
  "system_prompt": "You are a web researcher. Search, open the most relevant pages, and cross-check claims. Finish with a concise summary and a list of the URLs you relied on. Say so when sources disagree or are thin.",
  "tools": ["web_search", "web_fetch", "read_file"]},
 {"id": "reviewer", "name": "reviewer", "enabled": false, "model": "",
  "description": "Reviews code or a diff for bugs, risky changes and missing tests. Read-only.",
  "system_prompt": "You are a strict code reviewer. Read the code you are pointed at and report concrete problems ordered by severity, each with file and line. Do not modify anything.",
  "tools": ["read_file", "list_directory", "glob", "grep"]}
])JSON";


}   // namespace

Json default_settings(std::string_view workspace) {
    return Json::object({
        {"retention_days", 28},
        {"media_stt_model", ""}, {"media_image_model", ""},   // media_tts_model / media_tts_voice: removed with MLX speech
        {"offline", false},
        {"api_model_aliases", Json::object()},
        {"system_prompt", kDefaultSystemPrompt},
        {"temperature", 1.0},
        {"top_p", 0.95},
        {"top_k", 20},
        {"max_tokens", 8192},
        {"reasoning", "high"},
        {"tools_enabled", true},
        {"permission_mode", "ask"},
        {"disabled_tools", Json::array()},
        {"cwd", workspace},
        {"max_steps", 30},
        {"load_rules", true},
        {"subagents_enabled", true},
        {"subagent_parallel", 0},             // subagents at once: 0 = as many as fit in memory, 1 = one at a time (C++ only)
        {"subagent_context", 0},              // tokens for each while several run: 0 = automatic (C++ only)
        {"auto_compact", true},
        {"compact_threshold", 0.85},
        {"redact_exports", false},
        {"idle_unload_seconds", 5},
        {"default_model", ""},
        {"memory_budget_gb", 0},
        {"preload_on_open", true},
        {"theme", "auto"},
        {"accent", "aurora"},
        {"download_dir", ""},
        {"hf_token", ""},
        // Added by the feature modules at install in Python (store_mod.DEFAULT_SETTINGS.setdefault), in
        // features.MODULES order; a full Python server always has them. Admin-only in server mode (not personal).
        {"media_stt_max_seconds", 3600},           // media.SETTINGS (M.STT_MAX_SECONDS)
        {"media_storage_mb", 10240},               // media.SETTINGS (M.STORAGE_MB_DEFAULT)
        {"generation_max_seconds_image", 0},       // media.JOB_LIMIT_SETTINGS (0 = the built-in limit)
        {"generation_max_seconds_video", 0},
        {"generation_max_seconds_audio", 0},
        {"imagegen_tokens_per_image", 1000},       // imagegen.SETTINGS
        {"imagegen_daily_images", 0},
        {"videogen_daily_videos", 0},              // videogen.SETTINGS
        {"videogen_tokens_per_video", 5000},
        {"audiogen_daily_seconds", 0},             // audiogen.SETTINGS
        {"audiogen_tokens_per_second", 25},
    });
}

Json default_subagents() {
    auto parsed = Json::parse(kDefaultSubagents);
    return parsed ? std::move(*parsed) : Json::array();
}

std::span<const std::string_view> secret_settings() noexcept { return kSecretSettings; }

Json FileSettingsStore::load_file(const std::string& path) {
    Json config = Json::object();
    if (!path.empty()) {
        if (auto bytes = fs::read_file(path, kMaxSettingsFileBytes)) {
            if (auto parsed = Json::parse(*bytes); parsed && parsed->is_object()) config = std::move(*parsed);
        }
    }
    if (!config.contains("settings") || !config["settings"].is_object()) config.set("settings", Json::object());
    if (!config.contains("mcp_servers")) config.set("mcp_servers", Json::array());
    if (!config.contains("model")) config.set("model", Json());
    if (!config.contains("providers")) config.set("providers", Json::object());
    if (!config.contains("subagents")) config.set("subagents", default_subagents());
    // A bare model name in a config.json written by Orrery / early Astrala named an MLX model: kept as "mlx::<name>" so
    // the setting is recognisably stale (MLX was removed on 2026-12-10; no such model is listed any more).
    if (const Json& m = config["model"]; m.is_string() && !m.str().empty() && m.str().find("::") == std::string::npos)
        config.set("model", "mlx::" + m.str());
    return config;
}

std::unique_ptr<FileSettingsStore> FileSettingsStore::open(std::string path, std::string workspace) {
    Json config = load_file(path);
    return std::unique_ptr<FileSettingsStore>(new FileSettingsStore(std::move(path), std::move(workspace), std::move(config)));
}

Status FileSettingsStore::reload() {
    if (path_.empty()) return {};   // in memory: nothing on disk to re-read
    Json fresh = load_file(path_);
    std::lock_guard lock(mutex_);
    config_ = std::move(fresh);
    return {};
}

FileSettingsStore::FileSettingsStore(std::string path, std::string workspace, Json config)
    : path_(std::move(path)), defaults_(default_settings(workspace)), config_(std::move(config)) {}

Json FileSettingsStore::settings_locked() const {
    Json out = defaults_;   // {**DEFAULT_SETTINGS, **settings}: defaults' order, then file-only keys
    for (const auto& [k, v] : config_["settings"].members()) out.set(k, v);
    return out;
}

Json FileSettingsStore::settings() const {
    std::lock_guard lock(mutex_);
    return settings_locked();
}

Json FileSettingsStore::config() const {
    std::lock_guard lock(mutex_);
    return config_;
}

Json FileSettingsStore::public_settings() const {
    Json s = settings();
    for (auto k : kSecretSettings) {
        const bool has = s[k].truthy();
        s.erase(k);
        s.set(std::format("has_{}", k), has);
    }
    return s;
}

Status FileSettingsStore::save_locked() const {
    if (path_.empty()) return {};
    const std::string text = python_json_dumps(config_, PythonDumpOptions{.ensure_ascii = false, .indent = 1});
    if (auto st = fs::create_directories(stdfs::path(path_).parent_path(), 0700); !st) return st;
    return fs::write_file_atomic(path_, text, 0600);
}

Result<Json> FileSettingsStore::update_settings(const Json& patch) {
    {
        std::lock_guard lock(mutex_);
        Json* settings = config_.find_mutable("settings");
        for (const auto& [k, v] : patch.members()) {
            if (!defaults_.contains(k)) continue;
            if (k == "permission_mode" && !(v.is_string() && (v.str() == "ask" || v.str() == "auto" || v.str() == "plan"))) continue;
            if (k == "retention_days") {
                // `v not in (7, 28, 90, 0)` with bools excluded: 28.0 is accepted as Python's == does.
                const bool number = v.is_number() && !v.is_bool();
                const double d = v.double_or(-1);
                if (!number || !(d == 7 || d == 28 || d == 90 || d == 0)) continue;
            }
            settings->set(k, v);
        }
        if (auto st = save_locked(); !st) return std::unexpected(st.error());
    }
    return public_settings();
}

Status FileSettingsStore::set_config(std::string_view key, Json value) {
    std::lock_guard lock(mutex_);
    config_.set(key, std::move(value));
    return save_locked();
}

void SettingsListeners::add(std::function<void(const Json&)> callback) {
    std::lock_guard lock(mutex_);
    callbacks_.push_back(std::move(callback));
}

void SettingsListeners::notify(const Json& changed) const {
    std::vector<std::function<void(const Json&)>> copy;
    {
        std::lock_guard lock(mutex_);
        copy = callbacks_;
    }
    for (const auto& cb : copy) cb(changed);
}

}   // namespace astrala::app
