// Engines and open source (astrala/engines.py + astrala/features/engines.py): the read-only component list, the
// maintainer tools (version index checks, job progress, history). The engines ship with the app as one program,
// astrala-engine: the in-app llama.cpp install / upgrade / runtime selection of the Python app is removed. Outbound
// requests (version checks): https to the allow-listed release hosts only (or the loopback fake index in tests), every
// redirect hop checked here.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/netclient/client.hpp"
#include "versions.hpp"

namespace astrala::appmgmt {

inline constexpr std::size_t kJsonMax = 12 * 1024 * 1024;        // JSON_MAX
inline constexpr int kFetchTimeoutSeconds = 20;                  // FETCH_TIMEOUT
inline constexpr int kConnectTimeoutSeconds = 10;
inline constexpr int kMaxHops = 6;                               // range(6) in _request
inline constexpr double kCheckCacheSeconds = 600;
inline constexpr std::size_t kJobLogKeep = 400;
inline constexpr std::size_t kJobLogLine = 500;
inline constexpr std::size_t kEngineBodyMax = 4096;              // _body: 413 above
inline constexpr std::size_t kHistoryLimit = 50;

// llama.cpp, whisper.cpp, stable-diffusion.cpp and acestep.cpp are one program, astrala-engine, built with the app:
// there is no in-app engine install, upgrade or runtime selection any more (POST /api/engines/setup-llama,
// /api/engines/install and /api/engines/runtime answer with this).
inline constexpr std::string_view kEngineShipsWithApp =
    "llama.cpp ships with Astrala: the engines (llama.cpp, whisper.cpp, stable-diffusion.cpp, acestep.cpp) are one "
    "program, astrala-engine, built and updated together with the app (Settings > Updates).";
// The label of the llama.cpp runtime in GET /api/engines/setup-llama ("pin") and /api/status ("llama_runtime").
inline constexpr std::string_view kEngineLabel = "astrala-engine";

inline constexpr std::string_view kMaintainerOff =
    "Component updates are not part of this build: Astrala's components ship with the app and are updated together "
    "with it (Settings > Updates).";

struct Component {
    std::string id, name, purpose, kind, license, repo, source;
    std::string index;
    bool updatable = false;
    bool core = false;
    std::string import_name;
    std::string tag_prefix;
    [[nodiscard]] Json public_json() const;
};

[[nodiscard]] const std::vector<std::string_view>& engine_kinds();
// The registry in Python's order.
[[nodiscard]] const std::vector<Component>& registry();
[[nodiscard]] const Component* find_component(std::string_view id);
// engines.register's validation (for components other packages add); "invalid" with the Python text.
[[nodiscard]] Status validate_component(const Component& c);

// Environment of the engines (tests pass their own).
using EngineEnv = std::function<std::optional<std::string>(std::string_view)>;

// engines.policy(cfg).
[[nodiscard]] Json engines_policy(const app::Config& cfg, const EngineEnv& env);
// engines.fake_index(): "http://127.0.0.1:<port>" or "".
[[nodiscard]] std::string fake_index(const EngineEnv& env);
// engines.check_url (without DNS: the netclient guard resolves and checks every hop). Error code "fetch".
[[nodiscard]] Status check_engine_url(std::string_view url, const EngineEnv& env);

// A failure of an engine operation: Python's exception class name and message.
struct EngineError {
    std::string type;      // ValueError | RuntimeError | FetchError | UnsafeArchive | KeyError | PermissionError
    std::string message;
};

class Engines : public std::enable_shared_from_this<Engines> {
public:
    Engines(app::Services& svc, EngineEnv env, netclient::ClientOptions client_options = {});

    [[nodiscard]] bool maintainer() const;
    [[nodiscard]] bool bundled() const;
    // presets.llama_binary(): platform::engine_command("llama-server") = {astrala-engine, "llama-server"}, labelled with
    // the astrala-engine path. Never PATH.
    [[nodiscard]] std::optional<std::pair<std::vector<std::string>, std::string>> llama_binary() const;
    [[nodiscard]] bool llama_available() const { return llama_binary().has_value(); }

    [[nodiscard]] Result<Json> fetch_json(const std::string& url, std::stop_token stop = {});

    [[nodiscard]] Json list();
    [[nodiscard]] Json check(std::string_view id, bool force);
    void check_all(bool force);
    // No component can be changed from here: KeyError for an unknown id, else ValueError (link only).
    [[nodiscard]] std::expected<Json, EngineError> preview(std::string_view id, std::string_view version);
    [[nodiscard]] std::expected<Json, EngineError> start(std::string_view id, std::string_view version, std::string user,
                                                         bool confirm_core);
    [[nodiscard]] Json public_job() const;
    [[nodiscard]] bool busy() const;
    // The llama.cpp runtimes: only the one in astrala-engine ("bundled").
    [[nodiscard]] Json runtimes() const;
    // Only "bundled" is accepted (nothing to switch to); anything else is ValueError.
    [[nodiscard]] std::expected<std::string, EngineError> select_runtime(std::string_view tag);
    [[nodiscard]] Json history(std::size_t limit);
    [[nodiscard]] const std::string& boot_id() const noexcept { return boot_id_; }
    [[nodiscard]] double started() const noexcept { return started_; }
    // The llama_runtime status key (server.py /api/status: llama_binary()[1]).
    void publish_runtime_status();

    // Job event listeners (GET /api/engines/job/events).
    struct Listener {
        std::mutex mutex;
        std::condition_variable_any cv;
        std::deque<Json> events;   // guarded by mutex
    };
    void add_listener(const std::shared_ptr<Listener>& l);
    void remove_listener(const std::shared_ptr<Listener>& l);

    // Test seam: waits until no job runs (for unit tests).
    void wait_idle();

private:
    void emit(Json ev);
    [[nodiscard]] std::expected<const Component*, EngineError> updatable(std::string_view id) const;
    [[nodiscard]] std::optional<std::string> llama_version(const std::vector<std::string>& command) const;
    [[nodiscard]] std::optional<std::string> app_version(std::string_view provider_id);
    [[nodiscard]] std::optional<std::string> vendor_version(std::string_view name) const;
    [[nodiscard]] Result<netclient::ResponseHead> request(const std::string& url, std::size_t max_bytes, std::string accept,
                                                          std::string* body, const std::function<bool(std::span<const char>)>& sink,
                                                          std::stop_token stop);

    app::Services& svc_;
    EngineEnv env_;
    netclient::ClientOptions client_options_;
    std::string boot_id_;
    double started_ = 0;

    mutable std::mutex mutex_;   // guards cache_, job_, listeners_, running_
    std::condition_variable idle_cv_;
    std::map<std::string, Json> cache_;   // id -> {checked, latest, versions, assets, error}
    std::optional<Json> job_;
    bool running_ = false;
    std::vector<std::shared_ptr<Listener>> listeners_;
};

}   // namespace astrala::appmgmt
