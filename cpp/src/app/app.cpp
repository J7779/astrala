// Python matched: server.py (module start-up: paths.ensure_dirs, DB(), Store(), the app + middleware, features.load_all,
// lifespan: _retention_loop with PURGE_INTERVAL, startup_all, shutdown_all, task cancel, db.close), astrala/db.py
// DB.purge's uploads sweep, astrala/features/__init__.py (load_all order, maintenance_all, summary),
// tools/route_table.py (the --routes rows).
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <filesystem>
#include <csignal>
#include <format>
#include <optional>

#include "astrala/app/limits.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/base/clock.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/history.hpp"
#include "astrala/feat_dataops/redact.hpp"     // header-only use: find<Redactor>
#include "astrala/feat_providers/manager.hpp"   // header-only interfaces (PresetStore)
#include "astrala/db/schema.hpp"
#include "astrala/http/server.hpp"
#include "astrala/proc/locks.hpp"
#include "internal.hpp"

namespace astrala::app {

namespace stdfs = std::filesystem;

struct Application::Impl {
    // Declaration order is destruction order reversed: the server (its threads call into the router and Services)
    // goes first, then the router, then Services.
    std::optional<proc::FileLock> lock;
    std::unique_ptr<ServicesImpl> services;
    Runtime runtime;
    std::shared_ptr<http::Router> router = std::make_shared<http::Router>();
    std::vector<const Feature*> features;      // installed ones, in (order, name) order
    // Item 33: whose shutdown hook Application::shutdown calls; unset = every installed feature (as before). Empty
    // after a critical failure: nothing was started, or what was started has been shut down already.
    std::optional<std::vector<const Feature*>> shut_down_list;
    std::map<std::string, std::string> route_feature;   // pattern -> feature name (route tag)
    std::unique_ptr<http::Server> server;
    std::mutex lifecycle_mutex;                // guards started / stopped
    bool started = false, stopped = false;
    bool streams_only = false;
    // Item 35: what this server declared in the own-listener registry (removed at shutdown). Guarded by
    // lifecycle_mutex.
    std::vector<std::pair<std::string, std::uint16_t>> own_listeners;
};

namespace {

void record_error(Runtime& rt, std::string_view name, std::string message) {
    std::lock_guard lock(rt.features_mutex);
    rt.features.errors.emplace_back(std::string(name), std::move(message));
}

// DB.purge's uploads sweep: regular files in the uploads folder older than the cutoff.
std::int64_t sweep_uploads(const std::string& dir, double cutoff) {
    std::int64_t removed = 0;
    std::error_code ec;
    for (auto it = stdfs::directory_iterator(stdfs::path(std::u8string(dir.begin(), dir.end())), ec); !ec && it != stdfs::directory_iterator();
         it.increment(ec)) {
        std::error_code e2;
        if (!it->is_regular_file(e2) || it->is_symlink(e2)) continue;
#if ASTRALA_WINDOWS
        // Last write time of the entry itself (is_symlink above already skipped links).
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (::GetFileAttributesExW(it->path().c_str(), GetFileExInfoStandard, &fa) == 0) continue;
        if ((fa.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
        const std::uint64_t ticks = (static_cast<std::uint64_t>(fa.ftLastWriteTime.dwHighDateTime) << 32) | fa.ftLastWriteTime.dwLowDateTime;
        constexpr std::uint64_t kEpochTicks = 116444736000000000ull;   // 1601-01-01 to 1970-01-01 in 100 ns
        const double mtime = ticks > kEpochTicks ? static_cast<double>(ticks - kEpochTicks) / 1e7 : 0.0;
#else
        struct stat st {};
        if (::lstat(it->path().c_str(), &st) != 0) continue;
        const double mtime =
#if ASTRALA_MACOS
            static_cast<double>(st.st_mtimespec.tv_sec) + static_cast<double>(st.st_mtimespec.tv_nsec) / 1e9;
#else
            static_cast<double>(st.st_mtim.tv_sec) + static_cast<double>(st.st_mtim.tv_nsec) / 1e9;
#endif
#endif
        if (mtime < cutoff && stdfs::remove(it->path(), e2)) ++removed;
    }
    return removed;
}

Json maintenance_pass(ServicesImpl& svc, const std::vector<const Feature*>& features, Runtime& rt) {
    db::PurgeOptions options;
    if (auto plan = svc.find<RetentionPlan>()) {
        auto [days, agents] = plan->plan();
        options.days = days;
        options.agent_days = std::move(agents);
    } else {
        options.days = 28;
    }
    Json purged = Json::object({{"at", svc.clock().now()}});
    auto r = db::purge(svc.db(), options);
    if (!r) {
        purged.set("error", r.error().message);
    } else {
        for (const auto& [k, v] : r->counts) purged.set(k, v);
        if (r->cutoff) {
            const auto n = sweep_uploads(svc.paths().uploads, *r->cutoff);
            if (n > 0) purged.set("uploads", n);
        }
    }
    svc.status().set("purged", purged);
    (void)svc.auth().maintenance();
    Json results = Json::object();
    for (const Feature* f : features) {
        if (!f->maintenance) continue;
        try {
            results.set(f->name, f->maintenance(svc));
        } catch (const std::exception& e) {
            results.set(f->name, Json::object({{"error", std::format("Exception: {}", e.what())}}));
        } catch (...) {
            results.set(f->name, Json::object({{"error", "Exception: unknown"}}));
        }
    }
    svc.status().set("feature_maintenance", results);
    (void)rt;
    return purged;
}

// One feature's schema steps, in order; stops at the first failing step (start-up and SchemaMaintenance).
Status apply_schema_steps(db::Database& db, std::span<const SchemaStep> steps) {
    for (const auto& step : steps) {
        if (!step.add_column_table.empty()) {
            auto r = db.add_column_if_missing(step.add_column_table, step.add_column_name, step.add_column_type);
            if (!r) return std::unexpected(r.error());
        } else if (auto st = db.script(step.sql); !st) {
            return st;
        }
    }
    return {};
}

// Core schema, then every installed feature's steps in feature order; all run, the first error is returned.
class SchemaMaintenanceImpl final : public SchemaMaintenance {
public:
    SchemaMaintenanceImpl(db::Database& db, const std::vector<const Feature*>& features) : db_(db), features_(features) {}
    Status reapply_all() override {
        Status first;
        if (auto r = db::apply_core_schema(db_); !r) first = std::unexpected(Error{"db", std::format("core: {}", r.error().message), 500});
        for (const Feature* f : features_) {
            if (auto st = apply_schema_steps(db_, f->schema); !st && first)
                first = std::unexpected(Error{"db", std::format("{}: {}", f->name, st.error().message), 500});
        }
        return first;
    }

private:
    db::Database& db_;
    const std::vector<const Feature*>& features_;   // Application::Impl::features (fixed after create)
};

std::chrono::milliseconds purge_interval() {
    if (auto v = path_env("PURGE_INTERVAL")) {
        if (auto d = text::parse_double(*v); d && *d > 0) return std::chrono::milliseconds(static_cast<std::int64_t>(*d * 1000));
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(kDefaultPurgeInterval);
}

}   // namespace

Application::Application(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Application::~Application() { shutdown(); }

namespace {
struct BeforeDatabaseStep {
    std::string feature;
    int order = 0;
    BeforeDatabaseFn fn;
};
std::mutex& before_database_mutex() {
    static std::mutex m;
    return m;
}
std::vector<BeforeDatabaseStep>& before_database_steps() {   // guarded by before_database_mutex()
    static std::vector<BeforeDatabaseStep> steps;
    return steps;
}
}   // namespace

namespace {
// The feature hook running now (install / startup / shutdown run one at a time on one thread). Plain fixed buffers so
// the signal handler can read them with async-signal-safe calls only.
char g_hook_phase[16] = {};
char g_hook_feature[96] = {};
std::atomic<bool> g_in_hook{false};
#if ASTRALA_WINDOWS
LPTOP_LEVEL_EXCEPTION_FILTER g_previous = nullptr;
#else
struct sigaction g_previous[32];
#endif

void enter_hook(std::string_view phase, std::string_view feature) noexcept {
    const auto copy = [](char* dst, std::size_t cap, std::string_view src) {
        const std::size_t n = std::min(cap - 1, src.size());
        std::ranges::copy(src.substr(0, n), dst);
        dst[n] = '\0';
    };
    copy(g_hook_phase, sizeof g_hook_phase, phase);
    copy(g_hook_feature, sizeof g_hook_feature, feature);
    g_in_hook.store(true);
}
void leave_hook() noexcept { g_in_hook.store(false); }

// RAII marker around one hook call.
struct HookScope {
    HookScope(std::string_view phase, std::string_view feature) noexcept { enter_hook(phase, feature); }
    ~HookScope() { leave_hook(); }
    HookScope(const HookScope&) = delete;
    HookScope& operator=(const HookScope&) = delete;
};

void write_all(std::string_view s) noexcept {
    while (!s.empty()) {
#if ASTRALA_WINDOWS
        DWORD n = 0;
        if (::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), s.data(), static_cast<DWORD>(std::min<std::size_t>(s.size(), 1u << 20)), &n, nullptr) == 0 || n == 0)
            return;
#else
        const auto n = ::write(2, s.data(), s.size());
        if (n <= 0) return;
#endif
        s.remove_prefix(static_cast<std::size_t>(n));
    }
}

#if ASTRALA_WINDOWS
// The Windows twin of the SIGSEGV/SIGBUS/SIGILL/SIGFPE handler: the process-wide unhandled-exception filter. It
// names the hook (exception code in hex instead of a signal number), then hands over to the filter installed before
// (or the default: Windows Error Reporting and termination).
LONG WINAPI crash_filter(EXCEPTION_POINTERS* info) {
    if (g_in_hook.load()) {
        const DWORD code = info != nullptr && info->ExceptionRecord != nullptr ? info->ExceptionRecord->ExceptionCode : 0;
        char hex[11] = {'0', 'x'};
        for (int i = 0; i < 8; ++i) hex[2 + i] = "0123456789ABCDEF"[(code >> (28 - 4 * i)) & 0xFu];
        write_all("\n  astrala-server crashed in the ");
        write_all(g_hook_phase);
        write_all(" hook of feature \"");
        write_all(g_hook_feature);
        write_all("\" (exception ");
        write_all(std::string_view(hex, 10));
        write_all("). That package must be fixed; start without it to keep serving.\n");
    }
    return g_previous != nullptr ? g_previous(info) : EXCEPTION_CONTINUE_SEARCH;
}
#else
void crash_handler(int sig, siginfo_t*, void*) {
    if (g_in_hook.load()) {
        char num[8] = {};
        int v = sig, i = 6;
        do {
            num[i--] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v > 0 && i >= 0);
        write_all("\n  astrala-server crashed in the ");
        write_all(g_hook_phase);
        write_all(" hook of feature \"");
        write_all(g_hook_feature);
        write_all("\" (signal ");
        write_all(std::string_view(num + i + 1));
        write_all("). That package must be fixed; start without it to keep serving.\n");
    }
    // Hand over to whatever was installed before (a sanitizer's report or the default action) and retry the
    // faulting instruction.
    if (sig > 0 && sig < 32) ::sigaction(sig, &g_previous[sig], nullptr);
}
#endif
}   // namespace

void install_crash_reporter() noexcept {
    static std::atomic<bool> installed{false};   // a second call would chain the handler to itself
    if (installed.exchange(true)) return;
#if ASTRALA_WINDOWS
    g_previous = ::SetUnhandledExceptionFilter(crash_filter);
#else
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE}) {
        struct sigaction sa {};
        sa.sa_sigaction = crash_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        (void)::sigaction(sig, &sa, &g_previous[sig]);
    }
#endif
}

void add_before_database(std::string_view feature, int order, BeforeDatabaseFn fn) {
    std::lock_guard lock(before_database_mutex());
    auto& steps = before_database_steps();
    std::erase_if(steps, [feature](const BeforeDatabaseStep& s) { return s.feature == feature; });
    if (fn) steps.push_back(BeforeDatabaseStep{std::string(feature), order, std::move(fn)});
}

// Item 33: a feature is critical when it says so, and the core adds two it cannot do without, whatever the
// package's flag (core.md "Item 33"):
//  - "auth" in server mode. Without it the core's sign-in stand-in answers for it, and on a shared server a
//    stand-in taking over silently is the wrong failure: refuse, so the owner sees it. (In local mode the stand-in
//    is the owner-only Python behaviour, and every API key is refused: closed, so not critical there.)
//  - "license": it installs the request gate (licence limits and the app lock's 403/303) and the before-start /
//    before-seat checks; if it fails, every one of them would be open.
// Only when the feature is IN the build: a build without it is a build choice and never trips this.
bool core_critical(const Feature& f, const Config& config) noexcept {
    return f.critical || f.name == "license" || (f.name == "auth" && config.is_server());
}

Result<std::unique_ptr<Application>> Application::create(Config config, Paths paths, ServerArgs args,
                                                         std::span<const Feature* const> features) {
    auto impl = std::make_unique<Impl>();
    impl->runtime.args = args;
    std::unique_ptr<SettingsStore> settings;
    std::optional<db::Database> database;
    if (args.in_memory) {
        auto d = db::Database::open(":memory:", db::OpenOptions{});
        if (!d) return std::unexpected(Error{"db", d.error().message, 500});
        database.emplace(std::move(*d));
        settings = FileSettingsStore::open("", paths.workspace);
    } else {
        if (auto st = ensure_dirs(paths); !st) return std::unexpected(Error{"io", st.error().message, 500});
        if (args.take_lock) {
            auto lock = proc::FileLock::try_lock(paths.runtime + "/server.lock");
            if (!lock) {
                if (lock.error().code == "busy")
                    return fail("busy", std::format("Another Astrala server is already using the data folder {}.", paths.data));
                return std::unexpected(Error{"io", lock.error().message, 500});
            }
            impl->lock = std::move(*lock);
        }
        // Steps before the database (old data-folder upgrade), for the features given, in (order, name) order.
        std::vector<BeforeDatabaseStep> early;
        {
            std::lock_guard lock(before_database_mutex());
            for (const auto& step : before_database_steps()) {
                if (std::ranges::any_of(features, [&step](const Feature* f) { return f != nullptr && f->name == step.feature; }))
                    early.push_back(step);
            }
        }
        std::ranges::sort(early, [](const BeforeDatabaseStep& a, const BeforeDatabaseStep& b) {
            return std::pair(a.order, std::string_view(a.feature)) < std::pair(b.order, std::string_view(b.feature));
        });
        for (const auto& step : early) {
            if (auto st = step.fn(paths); !st) return std::unexpected(Error{"io", std::format("{}: {}", step.feature, st.error().message), 500});
        }
        auto d = db::Database::open(paths.db_path, db::OpenOptions{});
        if (!d) return std::unexpected(Error{"db", d.error().message, 500});
        database.emplace(std::move(*d));
        settings = FileSettingsStore::open(paths.config_path, paths.workspace);
    }
    if (auto r = db::apply_core_schema(*database); !r) return std::unexpected(Error{"db", r.error().message, 500});

    impl->services = std::make_unique<ServicesImpl>(std::move(config), std::move(paths), std::move(*database), std::move(settings));
    ServicesImpl& svc = *impl->services;
    (void)svc.provide<SettingsListeners>(std::make_shared<SettingsListeners>());

    http::Router& router = *impl->router;
    install_pipeline(router, svc, impl->runtime);
    svc.set_router(impl->router);   // item 32: Services::dispatch runs requests through this router

    // Features sorted by (order, name); the core routes are installed first as feature "core" (order 0).
    std::vector<const Feature*> sorted(features.begin(), features.end());
    std::erase(sorted, nullptr);
    std::ranges::sort(sorted, [](const Feature* a, const Feature* b) { return std::pair(a->order, a->name) < std::pair(b->order, b->name); });
    {
        RoutesImpl core(router, svc, "core");
        const auto cp = router.checkpoint();
        if (auto st = install_core_routes(router, core, svc, impl->runtime); !st) {
            router.rollback(cp);
            return std::unexpected(Error{"io", std::format("core routes: {}", st.error().message), 500});
        }
    }
    // Item 33: a failure of a critical feature puts the server in the refusing state (pipeline.cpp).
    const auto failed = [&](const Feature* f, const std::string& name, std::string message) {
        if (core_critical(*f, svc.config())) {
            svc.log().write(LogLevel::error, "astrala.features",
                            std::format("required feature {} failed ({}); the server will refuse requests", name, message));
            svc.set_critical_failure(name);
        }
        record_error(impl->runtime, name, std::move(message));
    };
    std::vector<std::string_view> in_build;
    for (const Feature* f : sorted) in_build.push_back(f->name);
    for (const Feature* f : sorted) {
        const std::string name(f->name);
        // Item 33: a need that is not in this build at all is a build choice: not installed, never critical.
        if (const auto missing = std::ranges::find_if(f->needs, [&](std::string_view n) { return std::ranges::find(in_build, n) == in_build.end(); });
            missing != f->needs.end()) {
            record_error(impl->runtime, name, std::format("install: needs feature \"{}\", which is not in this build", *missing));
            continue;
        }
        if (!f->install) {
            failed(f, name, "install: missing install function");
            continue;
        }
        Status st;
        for (const auto& rule : f->policy) {
            if (st = svc.policy().append(rule); !st) break;
        }
        if (!st) {
            failed(f, name, std::format("policy: {}", st.error().message));
            continue;
        }
        st = apply_schema_steps(svc.db(), f->schema);
        if (!st) {
            failed(f, name, std::format("schema: {}", st.error().message));
            continue;
        }
        const auto cp = router.checkpoint();
        RoutesImpl routes(router, svc, name);
        try {
            HookScope in_hook("install", name);
            st = f->install(routes, svc);
        } catch (const std::exception& e) {
            st = fail("internal", e.what());
        } catch (...) {
            st = fail("internal", "unknown exception");
        }
        if (!st) {
            router.rollback(cp);
            failed(f, name, std::format("install: {}", st.error().message));
            continue;
        }
        impl->features.push_back(f);
        svc.mark_feature_loaded(std::string(name));   // item 32: Services::feature_loaded
        std::lock_guard lock(impl->runtime.features_mutex);
        impl->runtime.features.loaded.push_back(name);
    }
    (void)svc.provide<SchemaMaintenance>(std::make_shared<SchemaMaintenanceImpl>(svc.db(), impl->features));
    // A redactor from the dataops package (if installed) now handles every core log line and audit detail.
    if (auto redactor = svc.find<feat_dataops::Redactor>()) svc.set_redactor(std::move(redactor));
    return std::unique_ptr<Application>(new Application(std::move(impl)));
}

Services& Application::services() noexcept { return *impl_->services; }
const FeatureReport& Application::feature_report() const noexcept { return impl_->runtime.features; }

Json Application::route_table() const {
    struct Row {
        std::string path, method, role, feature;
        bool is_explicit = false;
    };
    // route_table.py: probe = re.sub(r"\{[^}]+\}", "x", path.replace("/*", "/x")). The policy rules are written
    // against real paths, so the role must be looked up for a path with every placeholder filled in, never for
    // the raw pattern (a rule such as "/api/imagegen/jobs/[^/]+$" does not match "{jid}" spelled with braces in
    // every case, and a rule with a narrower character class never does).
    const auto probe_of = [](std::string_view path) {
        std::string probe;
        probe.reserve(path.size());
        for (std::size_t i = 0; i < path.size();) {
            if (path[i] == '{') {
                const std::size_t close = path.find('}', i + 1);
                if (close != std::string_view::npos && close > i + 1) {
                    probe.push_back('x');
                    i = close + 1;
                    continue;
                }
            }
            if (path[i] == '/' && i + 1 < path.size() && path[i + 1] == '*') {
                probe.append("/x");
                i += 2;
                continue;
            }
            probe.push_back(path[i]);
            ++i;
        }
        return probe;
    };
    std::vector<Row> rows;
    for (const auto& info : impl_->router->routes()) {
        for (const auto& m : info.methods) {
            if (m == "HEAD" || m == "OPTIONS") continue;
            std::string path = info.pattern;
            if (path == "/static/{path:path}") path = "/static/*";
            const std::string probe = probe_of(path);
            const std::optional<Role> named = impl_->services->policy().explicit_role(m, probe);
            const Role role = impl_->services->policy().required_role(m, probe);
            rows.push_back(Row{path, m, std::string(role_name(role)), info.tag, named.has_value()});
        }
    }
    std::ranges::sort(rows, [](const Row& a, const Row& b) { return std::tie(a.path, a.method) < std::tie(b.path, b.method); });
    Json out = Json::array();
    for (auto& r : rows) {
        out.push_back(Json::object({{"method", r.method},
                                    {"path", r.path},
                                    {"role", r.role},
                                    {"explicit", r.is_explicit},
                                    {"feature", r.feature}}));
    }
    return out;
}

Status Application::listen_streams_only() {
    return start_server({}, false, true);
}

Status Application::listen(http::StreamFactory stream_factory, bool is_tls) {
    return start_server(std::move(stream_factory), is_tls, false);
}

Status Application::start_server(http::StreamFactory stream_factory, bool is_tls, bool internal_only) {
    std::lock_guard lock(impl_->lifecycle_mutex);
    if (impl_->server) return fail("conflict", "already listening");
    http::ServerOptions options;
    if (internal_only) {
        options.streams_only = true;   // TLS-only: no plain socket at all; serve_stream() feeds the TLS connections
    } else {
        http::ListenerOptions main;
        main.host = impl_->runtime.args.host;
        main.port = static_cast<std::uint16_t>(impl_->runtime.args.port);
        main.tag = "main";
        main.is_tls = is_tls;
        main.stream_factory = std::move(stream_factory);
        options.listeners.push_back(std::move(main));
    }
    options.max_connections = kMaxConnections;
    options.timeouts.header = kHeaderReadTimeout;
    options.timeouts.idle = kIdleKeepAliveTimeout;
    options.timeouts.read = kBodyReadTimeout;
    options.timeouts.write = kWriteTimeout;
    options.shutdown_grace = kShutdownGrace;
    options.gzip = true;
    ServicesImpl* svc = impl_->services.get();
    options.on_internal_error = [svc](std::string_view what) { svc->log().write(LogLevel::error, "astrala.http", what); };
    // Item 35: the main listener is declared in the guarded clients' registry before it can serve anything: a
    // known port before the bind, the bound one (an ephemeral port, port 0) right after; requests that arrive in
    // between wait in the outer middleware until the registration is complete (ServicesImpl::wait_listeners_ready).
    const std::string& bind_host = impl_->runtime.args.host;
    const auto requested = static_cast<std::uint16_t>(impl_->runtime.args.port);
    if (!internal_only && requested != 0) {
        if (auto st = register_own_listener(bind_host, requested); !st) return st;
        impl_->own_listeners.emplace_back(bind_host, requested);
    }
    auto server = std::make_unique<http::Server>(impl_->router, std::move(options));
    if (auto st = server->start(); !st) {
        for (const auto& [h, p] : impl_->own_listeners) unregister_own_listener(h, p);
        impl_->own_listeners.clear();
        return std::unexpected(Error{"io", st.error().message, 500});
    }
    if (!internal_only) {
        const std::uint16_t bound = server->port(0);
        if (auto st = register_own_listener(bind_host, bound); !st) {
            impl_->services->set_listeners_failed();
            server->stop(std::chrono::milliseconds(0));
            for (const auto& [h, p] : impl_->own_listeners) unregister_own_listener(h, p);
            impl_->own_listeners.clear();
            return st;
        }
        if (bound != requested) impl_->own_listeners.emplace_back(bind_host, bound);
        impl_->services->set_listeners_ready();
    }
    impl_->server = std::move(server);
    impl_->streams_only = internal_only;
    ListenInfo info;
    info.port = internal_only ? std::uint16_t{0} : impl_->server->port();
    info.host = impl_->runtime.args.host;
    info.host_given = impl_->runtime.args.host_given;
    info.server_mode = impl_->services->config().is_server();
    info.tls = is_tls;
    impl_->services->set_listen_info(std::move(info));
    return {};
}

Status Application::serve_stream(std::unique_ptr<ByteStream> stream, std::string peer_address, std::uint16_t peer_port, bool is_tls) {
    if (!impl_->server) return fail("unavailable", "not listening", 503);
    return impl_->server->serve_stream(std::move(stream), std::move(peer_address), peer_port, "main", is_tls);
}

Status Application::add_own_listener(std::string_view host, std::uint16_t port) {
    std::lock_guard lock(impl_->lifecycle_mutex);
    if (impl_->stopped) return fail("io", "The server is stopping.");
    if (auto st = register_own_listener(host, port); !st) {
        impl_->services->set_listeners_failed();
        return st;
    }
    impl_->own_listeners.emplace_back(std::string(host), port);
    impl_->services->set_listeners_ready();   // TLS mode: the first declared listener opens the gate
    return {};
}

std::uint16_t Application::port() const noexcept {
    if (impl_->streams_only) return static_cast<std::uint16_t>(impl_->runtime.args.port);
    return impl_->server ? impl_->server->port(0) : 0;
}

void Application::startup() {
    {
        std::lock_guard lock(impl_->lifecycle_mutex);
        if (impl_->started) return;
        impl_->started = true;
    }
    ServicesImpl& svc = *impl_->services;
    Runtime& rt = impl_->runtime;
    // Item 33: a critical feature failed to install: no startup at all (no runs, schedules, triggers, preload).
    if (svc.degraded()) {
        svc.log().write(LogLevel::error, "astrala.features",
                        std::format("not starting features: {}", svc.critical_message()));
        impl_->shut_down_list.emplace();
        return;
    }
    if (!rt.args.in_memory) {
        const auto* features = &impl_->features;
        svc.background().every("retention", purge_interval(), std::chrono::milliseconds(0),
                               [&svc, features, &rt](std::stop_token) { (void)maintenance_pass(svc, *features, rt); });
    }
    std::vector<const Feature*> started;
    for (const Feature* f : impl_->features) {
        if (!f->startup) {
            started.push_back(f);
            continue;
        }
        Status st;
        try {
            HookScope in_hook("startup", f->name);
            st = f->startup(svc);
        } catch (const std::exception& e) {
            st = fail("internal", e.what());
        } catch (...) {
            st = fail("internal", "unknown exception");
        }
        if (!st) {
            svc.log().write(LogLevel::error, "astrala.features", std::format("{} startup: {}", f->name, st.error().message));
            record_error(rt, f->name, std::format("startup: {}", st.error().message));
            if (core_critical(*f, svc.config())) {   // item 33: refuse from now on and undo what already started
                svc.set_critical_failure(std::string(f->name));
                svc.log().write(LogLevel::error, "astrala.features",
                                std::format("required feature {} failed to start; stopping the features already started", f->name));
                svc.runs_impl().stop_all(std::chrono::seconds(5));
                started.push_back(f);   // its own shutdown too (it may have half-started), as before item 33
                for (auto it = started.rbegin(); it != started.rend(); ++it) {
                    if (!(*it)->shutdown) continue;
                    try {
                        HookScope in_hook("shutdown", (*it)->name);
                        (void)(*it)->shutdown(svc);
                    } catch (...) {
                        svc.log().write(LogLevel::warning, "astrala.features", std::format("{} shutdown failed", (*it)->name));
                    }
                }
                svc.stop_background();
                impl_->shut_down_list.emplace();   // already shut down
                return;                            // rt.ready stays false
            }
            started.push_back(f);   // a non-critical failure: shut down later as before
            continue;
        }
        started.push_back(f);
    }
    // server._startup_model + lifespan: --model preloads one model unless --no-load (server mode forces no_load).
    if (!rt.args.no_load && !rt.args.model.empty()) {
        std::string wanted = rt.args.model;
        if (wanted.find("::") == std::string::npos) {
            const auto presets = svc.find<feat_providers::PresetStore>();
            wanted = (presets && presets->has(wanted) ? "llamacpp::" : "mlx::") + wanted;
        }
        if (auto st = svc.models().load(wanted, std::nullopt); !st)   // Python: manager.error = "<Type>: <message>"
            svc.log().write(LogLevel::warning, "astrala.models", std::format("could not load {}: {}", wanted, st.error().message));
    }
    rt.ready = true;
}

void Application::shutdown() noexcept {
    {
        std::lock_guard lock(impl_->lifecycle_mutex);
        if (impl_->stopped) return;
        impl_->stopped = true;
    }
    impl_->runtime.ready = false;
    ServicesImpl& svc = *impl_->services;
    // 1. stop accepting, let requests finish (streams see stop_requested and end their runs)
    svc.runs_impl().stop_all(std::chrono::milliseconds(0));
    if (impl_->server) impl_->server->stop(kShutdownGrace);
    // 1a. item 35: the sockets are closed (the TLS and redirect listeners are stopped by main before this call)
    {
        std::lock_guard lock(impl_->lifecycle_mutex);
        for (const auto& [h, p] : impl_->own_listeners) unregister_own_listener(h, p);
        impl_->own_listeners.clear();
    }
    // 2. feature shutdown hooks in reverse order
    const auto& to_stop = impl_->shut_down_list ? *impl_->shut_down_list : impl_->features;
    for (auto it = to_stop.rbegin(); it != to_stop.rend(); ++it) {
        if (!(*it)->shutdown) continue;
        try {
            HookScope in_hook("shutdown", (*it)->name);
            if (auto st = (*it)->shutdown(svc); !st)
                svc.log().write(LogLevel::warning, "astrala.features", std::format("{} shutdown: {}", (*it)->name, st.error().message));
        } catch (...) {
            svc.log().write(LogLevel::warning, "astrala.features", std::format("{} shutdown failed", (*it)->name));
        }
    }
    // 2a. in-process calls (item 32): refuse new ones, wait for the running ones
    svc.stop_dispatch();
    // 3. runs, loops, helpers, models, database
    svc.runs_impl().stop_all(std::chrono::seconds(5));
    svc.stop_background();
    svc.helpers().stop_all();
    svc.models().shutdown();
    (void)svc.db().checkpoint();
}

}   // namespace astrala::app
