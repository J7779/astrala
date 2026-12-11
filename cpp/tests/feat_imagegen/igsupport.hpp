// Test support for feat_imagegen: an app with the two features, several accounts chosen per request by an
// "X-Test-User" header (alice, bob, admin), a stand-in for server._prepare_run, a scratch Hugging Face library with
// placeholder weights, and the fake sd-cli (found through ASTRALA_ENGINES_DIR, see main.cpp and fake_sdcli.cpp).
#pragma once

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "app/support.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/json.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "routes.hpp"
#include "test.hpp"

namespace igt {

namespace stdfs = std::filesystem;
using astrala::Json;
using astrala::Result;
using astrala::Status;
using astrala::testing::HttpReply;
namespace app = astrala::app;
namespace IG = astrala::feat_imagegen;

astrala::app::FeatureSet features();

inline Json arr(std::initializer_list<Json> v) {
    Json a = Json::array();
    for (const Json& x : v) a.push_back(x);
    return a;
}
inline std::string scratch() { return stdfs::weakly_canonical(ASTRALA_APP_SCRATCH).string(); }
inline std::string fixture_path(std::string_view f) { return std::format("{}/{}", ASTRALA_IG_FIXTURES, f); }

inline Json load_json(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    auto j = Json::parse(ss.str());
    return j ? *j : Json();
}
inline const Json& python() {
    static const Json j = load_json(fixture_path("python.json"));
    return j;
}

inline app::Principal person(std::string_view id) {
    app::Principal p;
    p.id = std::string(id);
    p.name = std::string(id);
    p.role = id == "admin" ? app::Role::admin : app::Role::user;
    p.via = app::Via::session;
    return p;
}

class MultiAuth final : public app::AuthService {
public:
    Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override {
        auto who = ctx.header("x-test-user");
        if (!who || who->empty()) return std::optional<app::Principal>();
        return std::optional<app::Principal>(person(*who));
    }
    bool credential_checks_out(const app::Context& ctx) override { return ctx.header("x-test-user").has_value(); }
    Status check_csrf(const app::Context&, const app::Principal&) override { return {}; }
    std::string login_url(const app::Context&) const override { return "/login"; }
    Json describe(const app::Principal& p) const override { return Json::object({{"id", Json(p.id)}}); }
    Json quotas_for(const app::Principal&) const override { return Json::object(); }
    std::pair<bool, double> hit(std::string_view, std::int64_t, double) override { return {true, 0.0}; }
    Result<Json> api_key(std::string_view) const override { return astrala::fail("not_found", "no"); }
    bool owner_claimed() const override { return true; }
    Result<Json> create_admin(std::string_view, std::string_view) override { return astrala::fail("unavailable", "no"); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)>) override {}
};

class FakeAgent final : public app::AgentLoop {
public:
    std::mutex mu;
    std::map<std::string, int> calls;
    int limit = 1000;
    std::expected<Json, app::HttpError> prepare(const app::Context& ctx, Json body) override {
        const auto* p = ctx.principal();
        return prepare_for(p ? *p : person("anon"), std::move(body));
    }
    std::expected<Json, app::HttpError> prepare_for(const app::Principal& p, Json body) override {
        std::lock_guard lock(mu);
        if (++calls[p.id] > limit) return std::unexpected(app::http_error(429, "Too many requests. Try again in a minute."));
        return body;
    }
    Status run(const Json&, const app::EmitFn&, std::stop_token) override { return {}; }
    Status compact(const Json&, const app::EmitFn&, std::stop_token) override { return {}; }
    bool resolve_permission(std::string_view, std::string_view, const app::Principal&, const Json&) override { return false; }
    void add_prompt_part(app::PromptPart) override {}
    void add_pre_tool_hook(app::PreToolHook) override {}
    void add_post_tool_hook(app::PostToolHook) override {}
    void add_session_start_hook(app::SessionHook) override {}
    void add_session_stop_hook(app::SessionHook) override {}
    void add_turn_handler(app::TurnHandler) override {}
    void add_before_run(std::function<Status(const Json&)>) override {}
};

inline void write_file(const stdfs::path& p, std::string_view data) {
    (void)astrala::fs::create_directories(p.parent_path(), 0700);
    (void)astrala::fs::write_file_atomic(p, data, 0600);
}

// A Hugging Face cache with placeholder weights: repo -> files (content "w", as the Python fixture library).
inline void make_hub(const stdfs::path& hub, const Json& library) {
    for (const auto& [repo, files] : library.members()) {
        std::string dir = "models--" + repo;
        for (std::size_t p = dir.find('/'); p != std::string::npos; p = dir.find('/')) dir.replace(p, 1, "--");
        const stdfs::path snap = hub / dir / "snapshots" / "0123456789abcdef0123456789abcdef01234567";
        write_file(hub / dir / "refs" / "main", "0123456789abcdef0123456789abcdef01234567");
        for (const Json& f : files.items()) write_file(snap / f.str(), "w");
    }
}

// The smallest ready image library (SD 1.5 checkpoint: no companion files).
inline Json sd1_library() {
    return Json::object({{"stable-diffusion-v1-5/stable-diffusion-v1-5", arr({Json("v1-5-pruned-emaonly.safetensors")})}});
}
// The smallest ready video library (Wan 2.1 T2V 1.3B with its VAE and encoder).
inline Json wan_library() {
    return Json::object({{"Comfy-Org/Wan-2.1", arr({Json("split_files/diffusion_models/wan2.1_t2v_1.3B_fp16.safetensors"),
                                                            Json("split_files/vae/wan_2.1_vae.safetensors")})},
                         {"city96/umt5-xxl-encoder-gguf", arr({Json("umt5-xxl-encoder-Q8_0.gguf")})}});
}

struct Harness {
    std::shared_ptr<FakeAgent> agent = std::make_shared<FakeAgent>();
    app::Feature pre;
    std::vector<const app::Feature*> list;
    std::unique_ptr<astrala::testing::TestApp> app;
    stdfs::path hub;

    explicit Harness(std::string name, Json library = sd1_library(), Json config = Json::object(), std::string mode = "server") {
        hub = stdfs::path(scratch()) / ("hub-" + name);
        std::error_code ec;
        stdfs::remove_all(hub, ec);
        make_hub(hub, library);
        IG::register_classifiers();
        pre.name = "ig_test_setup";
        pre.order = -2;
        pre.install = [this, server = mode == "server"](app::Routes&, app::Services& svc) -> Status {
            if (server)
                if (auto r = svc.provide<app::AuthService>(std::make_shared<MultiAuth>()); !r) return r;
            if (auto r = svc.set_agent(agent); !r) return r;
            auto lm = std::make_shared<astrala::feat_localmodels::LocalModels>();
            lm->library = std::make_shared<astrala::feat_localmodels::Library>(
                astrala::feat_localmodels::LibraryPaths{hub, hub / "models", [] { return std::string(); }}, nullptr);
            return svc.provide<astrala::feat_localmodels::LocalModels>(lm);
        };
        list.push_back(&pre);
        for (const auto* f : features()) list.push_back(f);
        astrala::testing::TestAppOptions o;
        o.features = list;
        o.mode = mode;
        o.config = std::move(config);
        o.scratch = scratch();
        o.name = "ig-" + name;
        app = std::make_unique<astrala::testing::TestApp>(std::move(o));
    }
    app::Services& svc() { return app->services(); }
    std::string data() { return svc().paths().data; }
    static std::string as(std::string_view who) {
        return who.empty() ? std::string() : std::format("X-Test-User: {}\r\nCookie: astrala_test=1\r\n", who);
    }
    HttpReply get(std::string_view who, std::string_view target) { return app->get(target, as(who)); }
    HttpReply post(std::string_view who, std::string_view target, std::string_view body) { return app->post(target, body, as(who)); }
    HttpReply del(std::string_view who, std::string_view target) { return app->del(target, as(who)); }
    std::shared_ptr<IG::State> state() { return svc().find<IG::State>(); }
    void set_setting(std::string_view k, Json v) {
        Json s = svc().settings().config()["settings"];
        if (!s.is_object()) s = Json::object();
        s.set(k, std::move(v));
        (void)svc().settings().set_config("settings", s);
    }
};

// Polls a job until it leaves queued/running/waiting.
inline Json wait_job(Harness& h, std::string_view who, std::string_view url, int ms = 20000) {
    Json j;
    for (int i = 0; i < ms / 20; ++i) {
        j = h.get(who, url).json();
        const std::string st = j["status"].is_string() ? j["status"].str() : "";
        if (st != "queued" && st != "running") return j;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return j;
}

}   // namespace igt
