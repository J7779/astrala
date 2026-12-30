// Python matched: astrala/engines.py (REGISTRY, register, policy, fake_index, check_url, _request, fetch_json,
// download, maintainer, llama_pin, selected_runtime, selected_llama_command, Engines.list / installed / check /
// check_all / preview / start / setup_llama / _launch / _emit / _history / runtimes / select_runtime / _runtime_job /
// history) and astrala/presets.py llama_binary. Deliberate differences (no-Python conversion): no Python packages,
// MLX runtimes or interpreter in the registry; whisper.cpp, stable-diffusion.cpp and acestep.cpp listed; the four
// engines are one program, astrala-engine, found only through platform::engine_command (never PATH) and shipped
// with the app: the in-app llama.cpp install (setup_llama, _runtime_job, the pinned release) and runtime selection
// are removed (they answer kEngineShipsWithApp).
#include "engines.hpp"

#if !ASTRALA_WINDOWS
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>

#include "archive.hpp"
#include "astrala/base/clock.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_localmodels/llama_env.hpp"
#include "astrala/netclient/url.hpp"
#include "astrala/platform/paths.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::appmgmt {
namespace stdfs = std::filesystem;

namespace {

constexpr std::string_view kAllowedHosts[] = {"api.github.com", "github.com",
                                              "objects.githubusercontent.com", "release-assets.githubusercontent.com"};
constexpr std::string_view RT = "Model runtimes";

Component comp(std::string id, std::string name, std::string purpose, std::string kind, std::string lic, std::string repo,
               std::string source, std::string index = {}, bool updatable = false, std::string tag_prefix = {}) {
    return Component{std::move(id), std::move(name), std::move(purpose), std::move(kind), std::move(lic), std::move(repo),
                     std::move(source), std::move(index), updatable, false, "", std::move(tag_prefix)};
}

std::vector<Component> make_registry() {
    // Astrala runs no Python: the MLX runtimes, the Python packages and the interpreter are gone from this list. The
    // engines are one C++ program (astrala-engine) found through platform::engine_command().
    return {
        comp("llama-cpp", "llama.cpp runtime", "Runs GGUF models as a local server Astrala starts and stops", std::string(RT), "MIT",
             "https://github.com/ggml-org/llama.cpp", "engine:llama-server"),
        comp("whisper-cpp", "whisper.cpp", "Speech to text", std::string(RT), "MIT", "https://github.com/ggml-org/whisper.cpp",
             "engine:whisper-cli"),
        comp("stable-diffusion-cpp", "stable-diffusion.cpp", "Image and video generation", std::string(RT), "MIT",
             "https://github.com/leejet/stable-diffusion.cpp", "engine:sd-cli"),
        comp("acestep-cpp", "acestep.cpp", "Music generation", std::string(RT), "MIT", "https://github.com/ServeurpersoCom/acestep.cpp",
             "engine:ace-synth"),
        comp("all-minilm-l6-v2", "all-MiniLM-L6-v2", "Built-in embedding model for knowledge-base search", "Models", "Apache-2.0",
             "https://huggingface.co/sentence-transformers/all-MiniLM-L6-v2", "embedding"),
        comp("mermaid", "Mermaid", "Draws diagrams in chat replies", "Front-end", "MIT", "https://github.com/mermaid-js/mermaid",
             "vendor:mermaid", "github:mermaid-js/mermaid", false, "mermaid@"),
        comp("katex", "KaTeX", "Renders math in chat replies", "Front-end", "MIT", "https://github.com/KaTeX/KaTeX", "vendor:katex",
             "github:KaTeX/KaTeX", false, "v"),
        comp("material-symbols", "Material Symbols Rounded", "Icons (subset)", "Front-end", "Apache-2.0",
             "https://github.com/google/material-design-icons", "font"),
        comp("roboto-flex", "Roboto Flex", "Text font", "Front-end", "OFL-1.1", "https://github.com/googlefonts/roboto-flex", "font"),
        comp("space-grotesk", "Space Grotesk", "Heading font", "Front-end", "OFL-1.1", "https://github.com/floriankarsten/space-grotesk", "font"),
        comp("jetbrains-mono", "JetBrains Mono", "Code font", "Front-end", "OFL-1.1", "https://github.com/JetBrains/JetBrainsMono", "font"),
        comp("ollama", "Ollama", "External model server Astrala can use (when running)", "External apps", "MIT",
             "https://github.com/ollama/ollama", "app:ollama", "github:ollama/ollama", false, "v"),
        comp("lmstudio", "LM Studio", "External model app Astrala can use (when running)", "External apps", "Proprietary app",
             "https://github.com/lmstudio-ai", "app:lmstudio"),
    };
}

bool env_set(const EngineEnv& env, std::string_view name) { return !env(name).value_or("").empty(); }

std::string fetch_error_type(const Error& e) {
    if (e.code == "timeout" || e.code == "stalled") return "ReadTimeout";
    return "ConnectError";
}

EngineError engine_error(std::string type, std::string message) { return EngineError{std::move(type), std::move(message)}; }

std::string tail(std::string_view s, std::size_t n = 1200) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) s.remove_suffix(1);
    return std::string(s.size() > n ? s.substr(s.size() - n) : s);
}

}   // namespace

Json Component::public_json() const {
    return Json::object({{"id", Json(id)}, {"name", Json(name)}, {"purpose", Json(purpose)}, {"kind", Json(kind)},
                         {"license", Json(license)}, {"repo", Json(repo)}, {"index", Json(index)},
                         {"updatable", Json(updatable)}, {"core", Json(core)}, {"import_name", Json(import_name)}});
}

const std::vector<std::string_view>& engine_kinds() {
    static const std::vector<std::string_view> k{"Model runtimes", "Model libraries", "Server", "Documents and tools",
                                                 "Models", "Front-end", "Platform", "External apps"};
    return k;
}

const std::vector<Component>& registry() {
    static const std::vector<Component> r = make_registry();
    return r;
}

const Component* find_component(std::string_view id) {
    for (const auto& c : registry())
        if (c.id == id) return &c;
    return nullptr;
}

Status validate_component(const Component& c) {
    const bool id_ok = !c.id.empty() && c.id.size() <= 48 &&
                       std::ranges::all_of(c.id, [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-'; }) &&
                       c.id[0] != '-';
    if (!id_ok) return fail("invalid", "component id must be lowercase letters, digits and dashes");
    if (std::ranges::find(engine_kinds(), std::string_view(c.kind)) == engine_kinds().end())
        return fail("invalid", "kind must be one of the engine kinds");
    if (c.source.starts_with("pip:") || c.index.starts_with("pypi:"))   // Astrala runs no Python
        return fail("invalid", "Python packages are not components of Astrala");
    if (c.index.starts_with("github:")) {
        const std::string_view repo = std::string_view(c.index).substr(7);
        const auto slash = repo.find('/');
        auto part_ok = [](std::string_view p) {
            return !p.empty() && std::ranges::all_of(p, [](char ch) {
                return std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_' || ch == '.' || ch == '-';
            });
        };
        if (slash == std::string_view::npos || !part_ok(repo.substr(0, slash)) || !part_ok(repo.substr(slash + 1)))
            return fail("invalid", "bad GitHub repository");
    }
    return {};
}

Json engines_policy(const app::Config& cfg, const EngineEnv& env) {
    std::error_code ec;
    const bool container = stdfs::exists("/.dockerenv", ec) || env_set(env, "ASTRALA_CONTAINER") || env_set(env, "container") ||
                           env_set(env, "KUBERNETES_SERVICE_HOST");
    if (container)
        return Json::object({{"can_change", Json(false)},
                             {"reason", Json("Astrala runs in a container: rebuild the image to change versions.")}});
    if (cfg.is_server() && !cfg.updates.allow)
        return Json::object({{"can_change", Json(false)},
                             {"reason", Json("Server mode: updating and restarting are off. Set [updates] allow = true in "
                                             "astrala.toml to turn them on.")}});
    return Json::object({{"can_change", Json(true)}, {"reason", Json("")}});
}

std::string fake_index(const EngineEnv& env) {
    std::string v = env("ASTRALA_ENGINES_FAKE_INDEX").value_or("");
    constexpr std::string_view pre = "http://127.0.0.1:";
    if (!v.starts_with(pre)) return "";
    std::string_view port = std::string_view(v).substr(pre.size());
    if (port.ends_with('/')) port.remove_suffix(1);
    if (port.size() < 2 || port.size() > 5 || !std::ranges::all_of(port, [](char c) { return c >= '0' && c <= '9'; })) return "";
    while (v.ends_with('/')) v.pop_back();
    return v;
}

Status check_engine_url(std::string_view url, const EngineEnv& env) {
    auto u = encoding::parse_url(url);
    if (!u) return fail("fetch", "Only https to the package and release hosts is allowed.");
    const std::string fake = fake_index(env);
    if (!fake.empty() && std::format("{}://{}", u->scheme, u->netloc) == fake) return {};
    if (u->scheme != "https" || u->has_userinfo || (u->port && *u->port != 443))
        return fail("fetch", "Only https to the package and release hosts is allowed.");
    if (std::ranges::find(kAllowedHosts, std::string_view(u->host)) == std::end(kAllowedHosts))
        return fail("fetch", std::format("Host {} is not on the allow-list.", u->host.empty() ? "?" : u->host));
    return {};
}

// ------------------------------------------------------------------ service

Engines::Engines(app::Services& svc, EngineEnv env, netclient::ClientOptions client_options)
    : svc_(svc), env_(std::move(env)), client_options_(std::move(client_options)), boot_id_(ids::uuid4_hex()),
      started_(svc.clock().now()) {
    client_options_.user_agent = "Astrala-engines";
}

bool Engines::bundled() const { return env_("ASTRALA_BUNDLED").value_or("") == "1"; }

bool Engines::maintainer() const {
    std::error_code ec;
    return env_("ASTRALA_MAINTAINER").value_or("") == "1" && !bundled() && stdfs::exists(stdfs::path(svc_.paths().root) / ".git", ec);
}

std::optional<std::pair<std::vector<std::string>, std::string>> Engines::llama_binary() const {
    // The same audited lookup the llama.cpp provider uses (never PATH).
    auto cmd = platform::engine_command("llama-server");
    if (!cmd) return std::nullopt;
    std::string label = std::format("llama.cpp in {} ({})", kEngineLabel, cmd->front());
    return std::pair{std::move(*cmd), std::move(label)};
}

void Engines::publish_runtime_status() {
    const auto b = llama_binary();
    svc_.status().set("llama_runtime", b ? Json(b->second) : Json());
}

// ---- outbound

Result<netclient::ResponseHead> Engines::request(const std::string& url, std::size_t max_bytes, std::string accept,
                                                 std::string* body, const std::function<bool(std::span<const char>)>& sink,
                                                 std::stop_token stop) {
    std::string current = url;
    for (int hop = 0; hop < kMaxHops; ++hop) {
        if (auto st = check_engine_url(current, env_); !st) return std::unexpected(st.error());
        netclient::Policy policy = netclient::Policy::public_only();
        policy.allowed_methods = {"GET"};
        const std::string fake = fake_index(env_);
        auto u = encoding::parse_url(current);
        if (!fake.empty() && u && std::format("{}://{}", u->scheme, u->netloc) == fake) {
            auto origin = netclient::parse_origin(fake);
            if (!origin) return fail("fetch", "Only https to the package and release hosts is allowed.");
            policy.trusted_origins = {*origin};
            policy.allowed_ports = {origin->port};
            policy.allowed_hosts = {"127.0.0.1"};
        } else {
            policy.allowed_ports = {443};
            policy.allowed_hosts.assign(std::begin(kAllowedHosts), std::end(kAllowedHosts));
        }
        netclient::Client client(policy, client_options_);
        netclient::Request req;
        req.url = current;
        req.headers = {{"accept-encoding", "identity"}, {"accept", accept}};
        netclient::Limits limits;
        limits.follow_redirects = false;
        limits.max_redirects = 0;
        limits.truncate_oversize = false;
        limits.max_body = max_bytes;
        limits.connect_timeout = std::chrono::seconds(kConnectTimeoutSeconds);
        limits.total_timeout = sink ? std::chrono::milliseconds(0) : std::chrono::milliseconds(kFetchTimeoutSeconds * 1000);
        limits.stall = netclient::Stall{1, std::chrono::seconds(kFetchTimeoutSeconds)};
        std::optional<std::string> location;
        int status = 0;
        std::uint64_t size = 0;
        bool too_large = false;
        netclient::StreamHandlers h;
        h.on_head = [&](const netclient::ResponseHead& head) {
            status = head.status;
            if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && head.header("location")) {
                location = *head.header("location");
                return false;
            }
            if (status != 200) return false;
            if (auto cl = head.header("content-length")) {
                std::uint64_t n = 0;
                for (const char c : *cl) {
                    if (c < '0' || c > '9' || n > (UINT64_MAX / 10)) { n = 0; break; }
                    n = n * 10 + static_cast<std::uint64_t>(c - '0');
                }
                if (n > max_bytes) { too_large = true; return false; }
            }
            return true;
        };
        h.on_data = [&](std::span<const char> d) {
            size += d.size();
            if (size > max_bytes) { too_large = true; return false; }
            if (sink) return sink(d);
            body->append(d.data(), d.size());
            return true;
        };
        auto head = client.stream(req, limits, h, stop);
        if (!head) {
            if (head.error().code == "blocked") return fail("fetch", head.error().message);
            if (head.error().code == "cancelled") return fail("cancelled", "cancelled");
            const std::string host = u ? u->host : std::string("?");
            return fail("fetch", std::format("Could not reach {} ({}). Are you offline?", host, fetch_error_type(head.error())));
        }
        if (too_large) return fail("fetch", "The response is too large.");
        if (location) {
            std::string loc = *location;
            while (!loc.empty() && std::isspace(static_cast<unsigned char>(loc.back())) != 0) loc.pop_back();
            while (!loc.empty() && std::isspace(static_cast<unsigned char>(loc.front())) != 0) loc.erase(loc.begin());
            current = netclient::url_join(current, loc);
            if (body != nullptr) body->clear();
            continue;
        }
        return *head;
    }
    return fail("fetch", "Too many redirects.");
}

Result<Json> Engines::fetch_json(const std::string& url, std::stop_token stop) {
    std::string body;
    auto head = request(url, kJsonMax, "application/json", &body, {}, stop);
    if (!head) return std::unexpected(head.error());
    const int status = head->status;
    if (status == 403 || status == 429) {
        if (head->header("x-ratelimit-remaining").value_or("") == "0" || status == 429) {
            const std::string reset = head->header("x-ratelimit-reset").value_or("");
            std::string when = "later";
            if (!reset.empty() && reset.size() < 19 && std::ranges::all_of(reset, [](char c) { return c >= '0' && c <= '9'; })) {
                const std::time_t t = static_cast<std::time_t>(std::stoll(reset));
                std::tm tm{};
#if ASTRALA_WINDOWS
                if (::localtime_s(&tm, &t) == 0) when = std::format("{:02}:{:02}", tm.tm_hour, tm.tm_min);
#else
                if (::localtime_r(&t, &tm) != nullptr) when = std::format("{:02}:{:02}", tm.tm_hour, tm.tm_min);
#endif
            }
            return fail("fetch", std::format("GitHub's rate limit for anonymous requests was reached; try again after {}.", when));
        }
    }
    if (status == 404) return fail("fetch", "Not found on the index.");
    if (status != 200) return fail("fetch", std::format("The index answered HTTP {}.", status));
    auto j = Json::parse(body);
    if (!j) return fail("fetch", "The index sent something that is not JSON.");
    return std::move(*j);
}

// ---- installed versions

std::optional<std::string> Engines::llama_version(const std::vector<std::string>& command) const {
    std::error_code ec;
    if (command.empty() || !stdfs::is_regular_file(command.front(), ec)) return std::nullopt;
    proc::SpawnOptions sp;
    sp.argv = command;
    sp.argv.push_back("--version");
    sp.env = proc::Environment::engine();
    feat_localmodels::isolate_llama_config(sp.env, svc_.paths().runtime);
    sp.cwd = svc_.paths().root;
    auto r = proc::run_capture(std::move(sp), proc::CaptureLimits{.timeout = std::chrono::seconds(20)});
    if (!r || r->timed_out) return std::nullopt;
    const std::string out = r->head + r->tail;
    const auto at = out.find("version:");
    if (at != std::string::npos) {
        std::string_view v = std::string_view(out).substr(at + 8);
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t' || v.front() == '\r')) v.remove_prefix(1);
        v = v.substr(0, v.find('\n'));
        while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back())) != 0) v.remove_suffix(1);
        if (!v.empty()) return std::string(v.substr(0, 120));
    }
    const std::string t = tail(out, out.size());
    if (t.empty()) return std::nullopt;
    return t.substr(0, t.find('\n'));
}

std::optional<std::string> Engines::app_version(std::string_view provider_id) {
    const Json providers = svc_.settings().config()["providers"];
    const Json& p = providers[provider_id];
    std::string url(p["url"].is_string() ? p["url"].str() : std::string());
    while (url.ends_with('/')) url.pop_back();
    const Json* enabled = p.find("enabled");
    const bool on = enabled == nullptr || enabled->bool_or(true);
    if (url.empty() || !on || !(url.starts_with("http://") || url.starts_with("https://"))) return std::nullopt;
    netclient::Client client(netclient::Policy::local_owner());
    netclient::Limits limits;
    limits.follow_redirects = false;
    limits.connect_timeout = std::chrono::seconds(2);
    limits.total_timeout = std::chrono::seconds(2);
    limits.max_body = 64 * 1024;
    if (provider_id == "ollama") {
        auto r = client.fetch(netclient::Request{.url = url + "/api/version"}, limits);
        if (!r || r->status != 200) return std::nullopt;
        auto j = Json::parse(r->body);
        if (!j) return std::nullopt;
        const Json& v = (*j)["version"];
        std::string s = (v.is_string() && !v.str().empty()) ? v.str() : std::string("running");
        return s.substr(0, 40);
    }
    auto r = client.fetch(netclient::Request{.url = url + "/v1/models"}, limits);
    if (!r || r->status != 200) return std::nullopt;
    return std::string("running");
}

std::optional<std::string> Engines::vendor_version(std::string_view name) const {
    auto text = fs::read_file(stdfs::path(svc_.paths().root) / "static" / "vendor" / std::string(name) / "VERSION", 64 * 1024);
    if (!text || !text->starts_with(name)) return std::nullopt;
    std::string_view rest = std::string_view(*text).substr(name.size());
    const std::size_t ws = rest.find_first_not_of(" \t\r\n\f\v");
    if (ws == 0 || ws == std::string_view::npos) return std::nullopt;
    rest.remove_prefix(ws);
    if (rest.empty() || rest[0] < '0' || rest[0] > '9') return std::nullopt;
    std::string v;
    for (const char c : rest) {
        if (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '+' || c == '-') v += c;
        else break;
    }
    return v;
}

Json Engines::list() {
    Json items = Json::array();
    for (const auto& c : registry()) {
        Json installed;
        std::string note;
        if (c.source.starts_with("engine:")) {
            // one program for the four engines: astrala-engine <tool>
            if (auto cmd = platform::engine_command(std::string_view(c.source).substr(7))) {
                if (c.id == "llama-cpp") {
                    if (auto v = llama_version(*cmd)) installed = Json(*v);
                }
                if (installed.is_null()) installed = Json("installed");
                note = std::string(kEngineLabel);
            } else {
                note = "not installed";
            }
        } else if (c.source.starts_with("vendor:")) {
            if (auto v = vendor_version(std::string_view(c.source).substr(7))) installed = Json(*v);
        } else if (c.source == "font") {
            installed = Json("vendored");
            note = "No version recorded (static/vendor/fonts/LICENSES.txt)";
        } else if (c.source == "embedding") {
            std::error_code ec;
            if (stdfs::exists(stdfs::path(svc_.paths().models) / "embeddings" / "sentence-transformers--all-MiniLM-L6-v2" /
                                  "model.safetensors", ec))
                installed = Json("local copy");
        } else if (c.source.starts_with("app:")) {
            if (auto v = app_version(std::string_view(c.source).substr(4))) installed = Json(*v);
            else note = "not running";
        }
        Json d = c.public_json();
        d.set("installed", installed);
        d.set("note", Json(note));
        d.set("checkable", Json(!c.index.empty()));
        std::lock_guard lock(mutex_);
        if (auto it = cache_.find(c.id); it != cache_.end()) {
            const Json& ch = it->second;
            d.set("latest", ch["latest"]);
            d.set("versions", ch.find("versions") ? ch["versions"] : Json::array());
            d.set("checked", ch["checked"]);
            d.set("error", ch["error"]);
            std::string cur = installed.is_string() ? installed.str() : std::string();
            if (c.source == "llama" && !is_llama_tag(cur)) {
                const auto at = cur.find("build ");
                std::string digits;
                if (at != std::string::npos)
                    for (std::size_t i = at + 6; i < cur.size() && cur[i] >= '0' && cur[i] <= '9'; ++i) digits += cur[i];
                cur = digits.empty() ? std::string() : "b" + digits;
            }
            d.set("update_available", Json(newer(cur, ch["latest"].is_string() ? ch["latest"].str() : std::string())));
        }
        items.push_back(std::move(d));
    }
    return items;
}

Json Engines::check(std::string_view id, bool force) {
    const Component* c = find_component(id);
    if (c == nullptr || c->index.empty()) return Json();
    const double now = svc_.clock().now();
    std::optional<Json> previous;
    {
        std::lock_guard lock(mutex_);
        if (auto it = cache_.find(c->id); it != cache_.end()) {
            previous = it->second;
            if (!force && it->second["error"].is_null() && now - it->second["checked"].double_or(0) < kCheckCacheSeconds)
                return it->second;
        }
    }
    Json ch;
    std::optional<std::string> error;
    const std::string fake = fake_index(env_);
    {
        const std::string base = fake.empty() ? std::string("https://api.github.com") : fake + "/gh";
        auto data = fetch_json(std::format("{}/repos/{}/releases?per_page=40", base, c->index.substr(7)));
        if (!data) error = data.error().message;
        else if (auto g = parse_github(*data, c->tag_prefix, c->source == "llama"); !g) {
            error = std::format("Could not read the version list ({}).", g.error().message);
        } else {
            Json versions = Json::array();
            for (auto& v : g->versions) versions.push_back(Json(v));
            Json assets_json = Json::object();
            for (const auto& [tag, a] : g->assets)
                assets_json.set(tag, Json::object({{"name", Json(a.name)}, {"url", Json(a.url)}, {"size", Json(a.size)},
                                                   {"sha256", Json(a.sha256)}}));
            ch = Json::object({{"checked", Json(now)}, {"latest", versions.size() ? versions[0] : Json()},
                               {"versions", versions}, {"assets", std::move(assets_json)}, {"error", Json()}});
        }
    }
    if (error) {
        ch = previous ? *previous : Json::object({{"versions", Json::array()}, {"latest", Json()}, {"assets", Json::object()}});
        ch.set("checked", Json(now));
        ch.set("error", Json(*error));
    }
    std::lock_guard lock(mutex_);
    cache_[c->id] = ch;
    return ch;
}

void Engines::check_all(bool force) {
    std::vector<const Component*> todo;
    for (const auto& c : registry())
        if (!c.index.empty()) todo.push_back(&c);
    std::atomic<std::size_t> next{0};
    {
        std::vector<std::jthread> workers;
        for (int i = 0; i < 4; ++i)
            workers.emplace_back([&] {
                for (std::size_t k = next++; k < todo.size(); k = next++) (void)check(todo[k]->id, force);
            });
    }
}

std::expected<const Component*, EngineError> Engines::updatable(std::string_view id) const {
    const Component* c = find_component(id);
    if (c == nullptr) return std::unexpected(engine_error("KeyError", std::string(id)));
    if (!c->updatable) return std::unexpected(engine_error("ValueError", std::format("{} cannot be changed from here (link only).", c->name)));
    return c;
}

std::expected<Json, EngineError> Engines::preview(std::string_view id, std::string_view version) {
    (void)version;
    auto c = updatable(id);   // no registry component is updatable: KeyError or ValueError (link only)
    if (!c) return std::unexpected(c.error());
    return std::unexpected(engine_error("ValueError", std::string(kEngineShipsWithApp)));
}

bool Engines::busy() const {
    std::lock_guard lock(mutex_);
    return running_ || (job_ && (*job_)["state"].str() == "running");
}

Json Engines::public_job() const {
    std::lock_guard lock(mutex_);
    return job_ ? *job_ : Json();
}

void Engines::emit(Json ev) {
    std::lock_guard lock(mutex_);
    if (job_) {
        const std::string type = ev["type"].str();
        if (type == "log") {
            Json log = (*job_)["log"];
            std::string text = ev["text"].str();
            if (text.size() > kJobLogLine) text.resize(kJobLogLine);   // bytes; Python cuts at 500 characters
            log.push_back(Json(std::move(text)));
            Json kept = Json::array();
            for (std::size_t i = log.size() > kJobLogKeep ? log.size() - kJobLogKeep : 0; i < log.size(); ++i) kept.push_back(log[i]);
            job_->set("log", std::move(kept));
        } else if (type == "step") {
            job_->set("step", ev["text"]);
        }
    }
    for (const auto& l : listeners_) {
        std::lock_guard ll(l->mutex);
        l->events.push_back(ev);
        l->cv.notify_all();
    }
}

void Engines::add_listener(const std::shared_ptr<Listener>& l) {
    std::lock_guard lock(mutex_);
    listeners_.push_back(l);
}

void Engines::remove_listener(const std::shared_ptr<Listener>& l) {
    std::lock_guard lock(mutex_);
    std::erase(listeners_, l);
}

void Engines::wait_idle() {
    std::unique_lock lock(mutex_);
    idle_cv_.wait(lock, [&] { return !running_; });
}

std::expected<Json, EngineError> Engines::start(std::string_view id, std::string_view version, std::string user, bool confirm_core) {
    (void)version;
    (void)user;
    (void)confirm_core;
    auto c = updatable(id);
    if (!c) return std::unexpected(c.error());
    return std::unexpected(engine_error("ValueError", std::string(kEngineShipsWithApp)));
}

Json Engines::runtimes() const {
    Json out = Json::array();
    out.push_back(Json::object({{"tag", Json("bundled")}, {"path", Json(std::string(kEngineLabel))}, {"active", Json(true)}}));
    return out;
}

std::expected<std::string, EngineError> Engines::select_runtime(std::string_view tag) {
    if (tag != "bundled") return std::unexpected(engine_error("ValueError", std::string(kEngineShipsWithApp)));
    return std::string(tag);
}

Json Engines::history(std::size_t limit) {
    auto rows = svc_.db().query("SELECT ts, user_id, component, from_version, to_version, result, detail FROM engine_history "
                                "ORDER BY ts DESC, id DESC LIMIT ?",
                                {db::Value(static_cast<std::int64_t>(limit))});
    if (!rows) return Json::array();
    auto j = db::to_json(std::span<const db::Row>(*rows));
    return j ? *j : Json::array();
}

}   // namespace astrala::appmgmt
