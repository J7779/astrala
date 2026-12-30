// WP-16 test rig.
#include "http/testenv.hpp"
#include "rig.hpp"

#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <format>
#include <fstream>
#include <mutex>
#include <sstream>

#include "app/internal.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_devtools/gitops.hpp"
#include "astrala/proc/process.hpp"
#include "first_cleanup.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_devtools();

namespace wp16 {

namespace app = astrala::app;
namespace git = astrala::feat_devtools::git;

namespace {
std::atomic<int> g_n{0};
std::once_flag g_home;

stdfs::path base() {
    static const stdfs::path b = [] {
        std::error_code ec;
        stdfs::create_directories(WP16_SCRATCH, ec);
        return stdfs::canonical(WP16_SCRATCH);
    }();
    return b;
}

bool inside_scratch(const stdfs::path& p) {
    std::error_code ec;
    const auto c = stdfs::weakly_canonical(p, ec);
    const std::string s = c.generic_string(), b = base().generic_string();
    return !ec && (s == b || s.starts_with(b + "/"));
}

class SwitchAuth final : public app::AuthService {
public:
    explicit SwitchAuth(std::vector<app::Principal> people) {
        for (auto& p : people) people_[p.id] = std::move(p);
    }
    astrala::Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override {
        auto who = ctx.header("x-as");
        if (!who) return std::optional<app::Principal>();
        auto it = people_.find(std::string(*who));
        if (it == people_.end()) return std::optional<app::Principal>();
        return std::optional<app::Principal>(it->second);
    }
    bool credential_checks_out(const app::Context& ctx) override { return ctx.header("x-as").has_value(); }
    astrala::Status check_csrf(const app::Context&, const app::Principal&) override { return {}; }
    std::string login_url(const app::Context&) const override { return "/login"; }
    Json describe(const app::Principal& p) const override {
        return Json::object({{"id", p.id}, {"role", std::string(app::role_name(p.role))}});
    }
    Json quotas_for(const app::Principal&) const override { return Json::object(); }
    std::pair<bool, double> hit(std::string_view, std::int64_t, double) override { return {true, 0.0}; }
    astrala::Result<Json> api_key(std::string_view) const override { return astrala::fail("not_found", "no"); }
    bool owner_claimed() const override { return true; }
    astrala::Result<Json> create_admin(std::string_view, std::string_view) override { return astrala::fail("unavailable", "no"); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)>) override {}

private:
    std::map<std::string, app::Principal> people_;
};

}   // namespace

stdfs::path fresh(std::string_view name) {
    const stdfs::path p = base() / std::format("{}-{}-{}", name, ::getpid(), g_n.fetch_add(1));
    std::error_code ec;
    stdfs::remove_all(p, ec);
    stdfs::create_directories(p, ec);
    return stdfs::canonical(p);
}

void isolate_home() {
    std::call_once(g_home, [] {
        const stdfs::path home = base() / std::format("home-{}", ::getpid());
        std::error_code ec;
        stdfs::create_directories(home, ec);
        ::setenv("HOME", home.string().c_str(), 1);   // NOLINT(concurrency-mt-unsafe): once, before any thread
        ::setenv("HF_HOME", (home / "hf").string().c_str(), 1);
        ::unsetenv("GIT_DIR");
        ::unsetenv("GIT_WORK_TREE");
        git::clear_global_cache();
    });
}

std::string sh_git(const stdfs::path& cwd, const std::vector<std::string>& args, int* code) {
    isolate_home();
    if (!inside_scratch(cwd)) {
        ::astrala::test::report("sh_git", "refusing to run git outside the scratch folder", std::source_location::current());
        std::abort();
    }
    astrala::proc::SpawnOptions o;
    o.argv = {git::program().string(), "--no-pager"};
    o.argv.insert(o.argv.end(), args.begin(), args.end());
    o.env = git::env(false);
    git::add_config_env(o.env, git::safe_config());
    o.env.set("GIT_AUTHOR_NAME", "T").set("GIT_AUTHOR_EMAIL", "t@example.invalid").set("GIT_COMMITTER_NAME", "T")
        .set("GIT_COMMITTER_EMAIL", "t@example.invalid");
    o.cwd = cwd;
    auto r = astrala::proc::run_capture(std::move(o), {});
    if (!r) return "<spawn failed: " + r.error().message + ">";
    if (code) *code = r->status.returncode();
    return r->head + r->tail;
}

void write(const stdfs::path& p, std::string_view text) {
    std::error_code ec;
    stdfs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string slurp(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool present(const stdfs::path& p) {
    std::error_code ec;
    return stdfs::exists(stdfs::symlink_status(p, ec));
}

stdfs::path make_repo(std::string_view name) {
    const stdfs::path r = fresh(name);
    sh_git(r, {"init", "-q", "-b", "main"});
    sh_git(r, {"config", "user.name", "T"});
    sh_git(r, {"config", "user.email", "t@example.invalid"});
    write(r / "a.txt", "one\ntwo\nthree\n");
    sh_git(r, {"add", "a.txt"});
    sh_git(r, {"commit", "-q", "-m", "first"});
    return r;
}

app::Principal person(std::string id, app::Role role, app::Via via) {
    app::Principal p;
    p.id = std::move(id);
    p.name = p.id;
    p.role = role;
    p.via = via;
    if (via == app::Via::api_key || via == app::Via::web_key) {
        app::KeyScope k;
        k.key_id = "k1";
        p.key = k;
    }
    return p;
}

DevApp::DevApp(Options options) {
    isolate_home();
    folder_ = fresh("app");
    Json cfg = Json::object({{"mode", options.mode}});
    if (options.mode == "server") cfg.set("server", Json::object({{"allow_insecure_http", true}}));
    auto config = app::config_from_json(std::move(cfg), "");
    if (!config) {
        error_ = config.error().message;
        return;
    }
    app::Paths paths = app::resolve_paths(astrala::testing::repo_root());
    const std::string data = (folder_ / "data").string();
    paths.data = data;
    paths.workspace = (folder_ / "workspace").string();
    paths.models = (folder_ / "models").string();
    for (auto* p : {&paths.chats_legacy, &paths.uploads, &paths.agents, &paths.runtime, &paths.logs, &paths.lora, &paths.kb_files,
                    &paths.icons, &paths.backups}) {
        *p = data + p->substr(p->rfind('/'));
    }
    paths.db_path = data + "/astrala.db";
    paths.legacy_db_path = data + "/orrery.db";
    paths.presets_path = data + "/models.ini";
    paths.config_path = data + "/config.json";
    std::vector<const app::Feature*> features = {&astrala_feature_devtools()};
    for (const auto* f : options.extra) features.push_back(f);
    if (options.mode == "server") {
        auto auth = std::make_shared<SwitchAuth>(options.people);
        auth_ = std::make_unique<app::Feature>();
        auth_->name = "test_auth";
        auth_->order = -1;
        auth_->install = [auth](app::Routes&, app::Services& svc) { return svc.provide<app::AuthService>(auth); };
        features.push_back(auth_.get());
    }
    // Ports 19300..19349 only (the package's range).
    static std::atomic<int> next{0};
    for (int attempt = 0; attempt < 50 && !app_; ++attempt) {
        app::ServerArgs args;
        args.host = "127.0.0.1";
        args.port = static_cast<std::uint16_t>(19300 + (next.fetch_add(1) % 50));
        auto created = app::Application::create(*config, paths, args, features);
        if (!created) {
            error_ = created.error().message;
            return;
        }
        if (auto st = (*created)->listen(); !st) {
            error_ = st.error().message;
            (*created)->shutdown();
            continue;
        }
        app_ = std::move(*created);
        port_ = static_cast<std::uint16_t>(args.port);
    }
    if (app_) {
        app_->startup();
        astrala::testing::wait_first_cleanup(*app_);
        error_.clear();
        for (const auto& [n, e] : app_->feature_report().errors) std::fprintf(stderr, "feature %s failed: %s\n", n.c_str(), e.c_str());
    }
}

DevApp::~DevApp() {
    if (app_) app_->shutdown();
    app_.reset();
}

astrala::testing::HttpReply DevApp::call(std::string_view as, std::string_view method, std::string_view target,
                                         std::string_view body) {
    std::string head;
    if (!as.empty()) head = std::format("X-As: {}\r\n", as);
    return astrala::testing::http_request(port_, method, target, body, head);
}

}   // namespace wp16
