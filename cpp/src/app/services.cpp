// Python matched: server.py Services / module globals (svc.cfg, svc.db, svc.auth, svc.store, manager, agent, studio,
// knowledge, mcp, PUBLISHER, STATE), features/__init__.py summary(); the null slots stand in for packages not linked.
#include <format>

#include "astrala/app/feature.hpp"
#include "astrala/app/limits.hpp"
#include "astrala/app/version.hpp"
#include "astrala/base/clock.hpp"
#include "astrala/base/log.hpp"
#include "astrala/db/value.hpp"
#include "internal.hpp"

namespace astrala::app {

namespace {

Error unavailable(std::string_view what) {
    return Error{"unavailable", std::format("{} is not available in this build.", what), 503};
}

class NullModels final : public ModelManager {
public:
    void add_provider(std::shared_ptr<Provider>) override {}
    [[nodiscard]] std::shared_ptr<Provider> provider(std::string_view) const override { return nullptr; }
    [[nodiscard]] std::vector<std::shared_ptr<Provider>> providers() const override { return {}; }
    [[nodiscard]] Result<Json> list_models(bool, std::stop_token) override { return std::unexpected(unavailable("The model manager")); }
    [[nodiscard]] std::string resolve(std::string_view wanted) const override { return std::string(wanted); }
    [[nodiscard]] std::string default_model() const override { return {}; }
    [[nodiscard]] Status load(std::string_view, std::optional<std::int64_t>) override { return std::unexpected(unavailable("The model manager")); }
    [[nodiscard]] Status unload(std::string_view) override { return std::unexpected(unavailable("The model manager")); }
    [[nodiscard]] Result<std::unique_ptr<Lease>> acquire(std::string_view, const StreamOptions&, std::stop_token) override {
        return std::unexpected(unavailable("The model manager"));
    }
    void stream(std::string_view, const ChatRequest&, const StreamOptions&, const ProviderSink& sink, std::stop_token) override {
        ProviderEvent ev;
        ev.kind = ProviderEvent::Kind::error;
        ev.text = unavailable("The model manager").message;
        (void)sink(ev);
    }
    [[nodiscard]] Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>&, std::stop_token) override {
        return std::unexpected(unavailable("The model manager"));
    }
    [[nodiscard]] std::optional<std::int64_t> context_size(std::string_view) const override { return std::nullopt; }
    [[nodiscard]] bool supports_vision(std::string_view) const override { return false; }
    [[nodiscard]] std::set<std::string> request_features(std::string_view) const override { return {}; }
    [[nodiscard]] Json status() const override { return Json::object(); }
    void shutdown() noexcept override {}
};

class NullAgent final : public AgentLoop {
public:
    [[nodiscard]] std::expected<Json, HttpError> prepare(const Context&, Json) override { return std::unexpected(to_http_error(unavailable("The agent"))); }
    [[nodiscard]] std::expected<Json, HttpError> prepare_for(const Principal&, Json) override { return std::unexpected(to_http_error(unavailable("The agent"))); }
    [[nodiscard]] Status run(const Json&, const EmitFn&, std::stop_token) override { return std::unexpected(unavailable("The agent")); }
    [[nodiscard]] Status compact(const Json&, const EmitFn&, std::stop_token) override { return std::unexpected(unavailable("The agent")); }
    bool resolve_permission(std::string_view, std::string_view, const Principal&, const Json&) override { return false; }
    void add_prompt_part(PromptPart) override {}
    void add_pre_tool_hook(PreToolHook) override {}
    void add_post_tool_hook(PostToolHook) override {}
    void add_session_start_hook(SessionHook) override {}
    void add_session_stop_hook(SessionHook) override {}
    void add_turn_handler(TurnHandler) override {}
    void add_before_run(std::function<Status(const Json&)>) override {}
};

class NullTools final : public ToolRegistry {
public:
    [[nodiscard]] Status add(ToolDef) override { return std::unexpected(unavailable("The tool registry")); }
    [[nodiscard]] Json describe(const Json&) const override { return Json::array(); }
    [[nodiscard]] const ToolDef* find(std::string_view) const noexcept override { return nullptr; }
};

class NullStudio final : public Studio {
public:
    [[nodiscard]] Result<Json> get(std::string_view) const override { return std::unexpected(unavailable("Agent Studio")); }
    [[nodiscard]] Result<Json> list(const Principal&) const override { return std::unexpected(unavailable("Agent Studio")); }
    [[nodiscard]] Result<Json> save(const Principal&, Json) override { return std::unexpected(unavailable("Agent Studio")); }
    [[nodiscard]] Status remove(const Principal&, std::string_view) override { return std::unexpected(unavailable("Agent Studio")); }
    [[nodiscard]] Json match_topic(const Json&, std::string_view) const override { return Json(); }
    void on_deleted(std::function<void(std::string_view)>) override {}
};

class NullEmbeddings final : public Embeddings {
public:
    [[nodiscard]] Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>&, std::string_view,
                                                                std::stop_token) override {
        return std::unexpected(unavailable("Embeddings"));
    }
    [[nodiscard]] Json available() const override { return Json::array(); }
};

class NullKnowledge final : public Knowledge {
public:
    [[nodiscard]] Result<Json> search(const Json&, std::string_view, std::int64_t, std::string_view, std::stop_token) override {
        return std::unexpected(unavailable("Knowledge"));
    }
};

class NullMcp final : public McpClients {
public:
    [[nodiscard]] Json tool_schemas() const override { return Json::array(); }
    [[nodiscard]] Result<ToolResult> call(std::string_view, const Json&, RunContext&) override { return std::unexpected(unavailable("MCP")); }
};

class NullPublisher final : public Publisher {
public:
    [[nodiscard]] Result<Principal> authenticate(std::string_view) override { return std::unexpected(Error{"unauthorized", "Invalid key.", 401}); }
};

class NullHelpers final : public HelperHost {
public:
    [[nodiscard]] Result<std::shared_ptr<proc::Helper>> shared(const HelperSpec&) override { return std::unexpected(unavailable("Helper processes")); }
    [[nodiscard]] Result<std::unique_ptr<proc::Helper>> once(const HelperSpec&) override { return std::unexpected(unavailable("Helper processes")); }
    [[nodiscard]] std::string program(std::string_view) const override { return {}; }
    [[nodiscard]] Json status() const override { return Json::object(); }
    void stop_all() noexcept override {}
};

// AuthService until WP-02 provides one (auth/service.py in local mode: everybody is LOCAL_OWNER).
class LocalOnlyAuth final : public AuthService {
public:
    explicit LocalOnlyAuth(const Config& config) : config_(config) {}
    [[nodiscard]] Result<std::optional<Principal>> authenticate(const Context&) override {
        if (config_.is_server()) return std::optional<Principal>();
        return std::optional<Principal>(local_owner());
    }
    [[nodiscard]] bool credential_checks_out(const Context&) override { return false; }
    [[nodiscard]] Status check_csrf(const Context&, const Principal&) override { return {}; }
    // Item 32: local mode has only the owner, who cannot be disabled; server mode has no accounts here at all.
    [[nodiscard]] Result<std::optional<Principal>> refresh(const Principal& p) override {
        if (config_.is_server() || p.id != local_owner().id) return std::optional<Principal>();
        return std::optional<Principal>(p);
    }
    [[nodiscard]] std::string login_url(const Context&) const override { return "/login"; }
    [[nodiscard]] Json describe(const Principal& p) const override {
        const auto& names = config_.tools_for(role_name(p.role));
        std::vector<std::string> tools = config_.is_server() ? names : std::vector<std::string>{"*"};
        std::ranges::sort(tools);
        Json tool_list = Json::array();
        for (auto& t : tools) tool_list.push_back(t);
        const auto in = [](const std::vector<std::string>& v, std::string_view s) { return std::ranges::find(v, s) != v.end(); };
        const std::string role(role_name(p.role));
        return Json::object({
            {"id", p.id}, {"email", p.email}, {"name", p.name}, {"role", role},
            {"via", std::string(via_name(p.via))},
            {"csrf", Json()}, {"mode", config_.mode}, {"is_admin", p.is_admin()}, {"is_builder", p.is_builder()},
            {"tools", std::move(tool_list)}, {"allow_auto_mode", in(config_.tools.allow_auto_mode, role)},
            {"allow_mcp", in(config_.tools.allow_mcp, role)},
            {"can_author_code", p.is_admin() || (p.role == Role::builder && config_.tools.builders_can_author_code)},
            {"quotas", quotas_for(p)}, {"has_password", false}, {"totp_enabled", false},
            {"totp_available", config_.is_server() && config_.auth.totp},
        });
    }
    [[nodiscard]] Json quotas_for(const Principal&) const override { return Json::object(); }
    [[nodiscard]] std::pair<bool, double> hit(std::string_view, std::int64_t, double) override { return {true, 0.0}; }
    [[nodiscard]] Result<Json> api_key(std::string_view) const override { return std::unexpected(Error{"not_found", "Unknown key.", 404}); }
    [[nodiscard]] bool owner_claimed() const override { return false; }
    [[nodiscard]] Result<Json> create_admin(std::string_view, std::string_view) override {
        return std::unexpected(Error{"unavailable", "not available (the accounts package is not part of this build)", 503});
    }
    [[nodiscard]] Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)>) override {}

private:
    const Config& config_;
};

}   // namespace

std::shared_ptr<ModelManager> null_models() { return std::make_shared<NullModels>(); }
std::shared_ptr<AgentLoop> null_agent() { return std::make_shared<NullAgent>(); }
std::shared_ptr<ToolRegistry> null_tools() { return std::make_shared<NullTools>(); }
std::shared_ptr<Studio> null_studio() { return std::make_shared<NullStudio>(); }
std::shared_ptr<Embeddings> null_embeddings() { return std::make_shared<NullEmbeddings>(); }
std::shared_ptr<Knowledge> null_knowledge() { return std::make_shared<NullKnowledge>(); }
std::shared_ptr<McpClients> null_mcp() { return std::make_shared<NullMcp>(); }
std::shared_ptr<Publisher> null_publisher() { return std::make_shared<NullPublisher>(); }
std::shared_ptr<HelperHost> null_helpers() { return std::make_shared<NullHelpers>(); }
std::shared_ptr<AuthService> local_only_auth(const Config& config) { return std::make_shared<LocalOnlyAuth>(config); }

// ---------------------------------------------------------------- small services

void StatusBoardImpl::set(std::string_view key, Json value) {
    std::lock_guard lock(mutex_);
    map_.set(key, std::move(value));
}
Json StatusBoardImpl::get(std::string_view key) const {
    std::lock_guard lock(mutex_);
    const Json* v = map_.find(key);
    return v != nullptr ? *v : Json();
}
Json StatusBoardImpl::snapshot() const {
    std::lock_guard lock(mutex_);
    return map_;
}

double SystemClock::now() const noexcept { return static_cast<double>(clock::now_micros()) / 1e6; }

void StderrLog::write(LogLevel level, std::string_view logger, std::string_view message) noexcept {
    const log::Level l = level == LogLevel::debug ? log::Level::debug
                       : level == LogLevel::info ? log::Level::info
                       : level == LogLevel::warning ? log::Level::warning : log::Level::error;
    // base log redacts every message (astrala/redact.py patterns); the dataops redactor, when present, first.
    const std::string_view name = logger.starts_with("astrala") ? logger : std::string_view("astrala");
    try {
        if (redactor()) {
            log::write(l, name, redact(message));
            return;
        }
    } catch (...) {
        log::write(l, name, "[REDACTED]");   // fail closed
        return;
    }
    log::write(l, name, message);
}

std::string StderrLog::redact(std::string_view text) const {
    if (auto r = redactor()) return r->redact(text);
    return log::redact(text);
}

void DbAudit::write(const AuditEntry& entry) noexcept {
    // Database::insert takes bare column names (validated and quoted there), like Python's DB.insert(table, dict).
    db::NamedParams row;
    for (const auto& [k, v] : entry.row.members()) {
        if (v.is_null()) row.emplace_back(k, db::Value());
        else if (v.is_bool()) row.emplace_back(k, db::Value(v.bool_or(false)));
        else if (v.is_int()) row.emplace_back(k, db::Value(v.int_or(0)));
        else if (v.is_number()) row.emplace_back(k, db::Value(v.double_or(0)));
        else if (v.is_string()) row.emplace_back(k, db::Value(k == "detail" ? log_.redact(v.str()) : v.str()));
        else row.emplace_back(k, db::Value(k == "detail" ? log_.redact(python_json_dumps(v)) : python_json_dumps(v)));
    }
    if (auto r = db_.insert(entry.table, row); !r) {
        failures_.fetch_add(1);
        log::write(log::Level::warning, "astrala.audit", std::format("audit write to {} failed: {}", entry.table, r.error().message));
    }
}

// ---------------------------------------------------------------- AccessLog
AccessLog::AccessLog(const StderrLog& log) : log_(log), writer_([this](std::stop_token stop) { run(stop); }) {}

AccessLog::~AccessLog() {
    writer_.request_stop();
    cv_.notify_all();
}

void AccessLog::write(std::string line) noexcept {
    try {
        std::lock_guard lock(mutex_);
        if (queue_.size() >= kCapacity) {
            ++dropped_;
            dropped_total_.fetch_add(1);
            return;
        }
        queue_.push_back(std::move(line));
    } catch (...) {
        return;   // out of memory: drop the line
    }
    cv_.notify_one();
}

std::size_t AccessLog::queued() const noexcept {
    std::lock_guard lock(mutex_);
    return queue_.size();
}

void AccessLog::pause_for_test(bool paused) noexcept {
    {
        std::lock_guard lock(mutex_);
        paused_ = paused;
    }
    cv_.notify_all();
}

void AccessLog::flush_for_test() noexcept {
    for (int i = 0; i < 6000; ++i) {
        {
            std::lock_guard lock(mutex_);
            if (queue_.empty() && dropped_ == 0 && !writing_) return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void AccessLog::run(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    while (true) {
        cv_.wait(lock, stop, [this] { return !paused_ && (!queue_.empty() || dropped_ != 0); });
        if (stop.stop_requested() && queue_.empty()) return;
        if (paused_) continue;
        std::deque<std::string> batch;
        batch.swap(queue_);
        const std::size_t dropped = std::exchange(dropped_, 0);
        writing_ = true;
        lock.unlock();
        for (const auto& line : batch) log::write(log::Level::info, "uvicorn.access", log_.redact(line));
        if (dropped != 0)
            log::write(log::Level::warning, "astrala.http", std::format("{} access log line(s) dropped: the log output was too slow", dropped));
        lock.lock();
        writing_ = false;
    }
}

// ---------------------------------------------------------------- Background

BackgroundImpl::BackgroundImpl(Log& log) : log_(log) {}
BackgroundImpl::~BackgroundImpl() { stop(); }

void BackgroundImpl::every(std::string name, std::chrono::milliseconds interval, std::chrono::milliseconds first_delay,
                           std::function<void(std::stop_token)> fn) {
    std::lock_guard lock(mutex_);
    if (stopped_) return;
    loops_.emplace_back([this, name = std::move(name), interval, first_delay, fn = std::move(fn)](std::stop_token st) {
        std::mutex m;
        std::condition_variable_any cv;
        auto wait = [&](std::chrono::milliseconds d) {
            std::unique_lock l(m);
            return !cv.wait_for(l, st, d, [] { return false; });
        };
        if (!wait(first_delay) || st.stop_requested()) return;
        while (!st.stop_requested()) {
            try {
                fn(st);
            } catch (const std::exception& e) {
                log_.write(LogLevel::error, "astrala.background", std::format("{} failed: {}", name, e.what()));
            } catch (...) {
                log_.write(LogLevel::error, "astrala.background", std::format("{} failed", name));
            }
            if (!wait(interval)) return;
        }
    });
}

Status BackgroundImpl::submit(std::string name, std::function<void(std::stop_token)> fn) {
    std::lock_guard lock(mutex_);
    if (stopped_) return fail("unavailable", "The server is stopping.", 503);
    if (jobs_.size() >= kBackgroundQueue) return fail("limit", "Too many background jobs are waiting.", 429);
    jobs_.push_back(Job{std::move(name), std::move(fn)});
    if (workers_.size() < kBackgroundWorkers) workers_.emplace_back([this](std::stop_token st) { worker(st); });
    cv_.notify_one();
    return {};
}

void BackgroundImpl::worker(std::stop_token st) {
    while (true) {
        Job job;
        {
            std::unique_lock lock(mutex_);
            if (!cv_.wait(lock, st, [this] { return !jobs_.empty(); })) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        try {
            job.fn(st);
        } catch (const std::exception& e) {
            log_.write(LogLevel::error, "astrala.background", std::format("{} failed: {}", job.name, e.what()));
        } catch (...) {
            log_.write(LogLevel::error, "astrala.background", std::format("{} failed", job.name));
        }
    }
}

void BackgroundImpl::stop() noexcept {
    std::vector<std::jthread> loops, workers;
    {
        std::lock_guard lock(mutex_);
        stopped_ = true;
        jobs_.clear();
        loops.swap(loops_);
        workers.swap(workers_);
    }
    for (auto& t : loops) t.request_stop();
    for (auto& t : workers) t.request_stop();
    cv_.notify_all();
    // jthread destructors join
}

// ---------------------------------------------------------------- Services

ServicesImpl::ServicesImpl(Config config, Paths paths, db::Database db, std::unique_ptr<SettingsStore> settings)
    : config_(std::move(config)), paths_(std::move(paths)), db_(std::move(db)), settings_(std::move(settings)),
      audit_(db_, log_), runs_(log_), background_(log_), auth_default_(local_only_auth(config_)), models_(null_models()),
      agent_(null_agent()), tools_(null_tools()), studio_(null_studio()), embeddings_(null_embeddings()),
      knowledge_(null_knowledge()), mcp_(null_mcp()), publisher_(null_publisher()), helpers_(null_helpers()) {
    auth_.store(auth_default_.get());
    for (const auto& rule : base_policy()) {
        // The base table is a compile-time constant; a rule that fails to compile is a build defect (test_app checks).
        if (auto st = policy_.append(rule); !st) log_.write(LogLevel::error, "astrala.access", st.error().message);
    }
}

ServicesImpl::~ServicesImpl() {
    runs_.stop_all(std::chrono::seconds(5));
    background_.stop();
}

AuthService& ServicesImpl::auth() noexcept { return *auth_.load(); }
HelperHost& ServicesImpl::helpers() noexcept { return *helpers_; }
std::string_view ServicesImpl::version() const noexcept { return kVersion; }
ModelManager& ServicesImpl::models() noexcept { return *models_; }
AgentLoop& ServicesImpl::agent() noexcept { return *agent_; }
ToolRegistry& ServicesImpl::tools() noexcept { return *tools_; }
Studio& ServicesImpl::studio() noexcept { return *studio_; }
Embeddings& ServicesImpl::embeddings() noexcept { return *embeddings_; }
Knowledge& ServicesImpl::knowledge() noexcept { return *knowledge_; }
McpClients& ServicesImpl::mcp() noexcept { return *mcp_; }
Publisher& ServicesImpl::publisher() noexcept { return *publisher_; }

template <class T>
Status ServicesImpl::plug(std::shared_ptr<T>& slot, bool& plugged, std::shared_ptr<T> impl, std::string_view what) {
    std::lock_guard lock(mutex_);
    if (!impl) return fail("invalid", std::format("{}: empty implementation", what));
    if (plugged) return fail("conflict", std::format("{} was already provided by another package", what), 409);
    slot = std::move(impl);
    plugged = true;
    return {};
}

Status ServicesImpl::set_models(std::shared_ptr<ModelManager> i) { return plug(models_, models_plugged_, std::move(i), "models"); }
Status ServicesImpl::set_agent(std::shared_ptr<AgentLoop> i) { return plug(agent_, agent_plugged_, std::move(i), "agent"); }
Status ServicesImpl::set_tools(std::shared_ptr<ToolRegistry> i) { return plug(tools_, tools_plugged_, std::move(i), "tools"); }
Status ServicesImpl::set_studio(std::shared_ptr<Studio> i) { return plug(studio_, studio_plugged_, std::move(i), "studio"); }
Status ServicesImpl::set_embeddings(std::shared_ptr<Embeddings> i) { return plug(embeddings_, embeddings_plugged_, std::move(i), "embeddings"); }
Status ServicesImpl::set_knowledge(std::shared_ptr<Knowledge> i) { return plug(knowledge_, knowledge_plugged_, std::move(i), "knowledge"); }
Status ServicesImpl::set_mcp(std::shared_ptr<McpClients> i) { return plug(mcp_, mcp_plugged_, std::move(i), "mcp"); }
Status ServicesImpl::set_publisher(std::shared_ptr<Publisher> i) { return plug(publisher_, publisher_plugged_, std::move(i), "publisher"); }
Status ServicesImpl::set_helpers(std::shared_ptr<HelperHost> i) { return plug(helpers_, helpers_plugged_, std::move(i), "helpers"); }

Status ServicesImpl::set_request_gate(RequestGate gate) {
    std::lock_guard lock(mutex_);
    if (gate_) return fail("conflict", "the request gate was already set by another package", 409);
    gate_ = std::move(gate);
    return {};
}

const RequestGate* ServicesImpl::request_gate() const noexcept { return gate_ ? &*gate_ : nullptr; }

Status ServicesImpl::provide_any(std::type_index type, std::shared_ptr<void> service) {
    std::lock_guard lock(registry_mutex_);
    if (!service) return fail("invalid", "empty service");
    if (registry_.contains(type)) return fail("conflict", std::format("a service of type {} was already provided", type.name()), 409);
    if (type == std::type_index(typeid(AuthService))) auth_.store(static_cast<AuthService*>(service.get()));
    registry_.emplace(type, std::move(service));
    return {};
}

std::shared_ptr<void> ServicesImpl::find_any(std::type_index type) const {
    std::lock_guard lock(registry_mutex_);
    const auto it = registry_.find(type);
    return it != registry_.end() ? it->second : nullptr;
}

// ---------------------------------------------------------------- FeatureReport

Json FeatureReport::to_json() const {
    std::vector<std::string> names = loaded;
    std::ranges::sort(names);
    Json l = Json::array();
    for (auto& n : names) l.push_back(n);
    Json e = Json::object();
    for (const auto& [k, v] : errors) e.set(k, v);
    return Json::object({{"loaded", std::move(l)}, {"errors", std::move(e)}});
}

}   // namespace astrala::app
