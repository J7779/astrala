// Test support for feat_audio3d: an app with the three features, several accounts chosen per request by an
// "X-Test-User" header (alice, bob, admin; none = anonymous), a stand-in for server._prepare_run with a rate limit,
// in-process fake engines, a fake speech-to-text engine and WAV / PNG / GLB builders.
#pragma once

#include "db/win_posix.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <print>
#include <string>
#include <thread>
#include <vector>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/media/audio.hpp"
#include "astrala/feat_audio3d/audio3d.hpp"
#include "routes.hpp"
#include "app/support.hpp"
#include "test.hpp"

namespace a3t {

namespace stdfs = std::filesystem;
using astrala::Json;
using astrala::python_json_dumps;
using astrala::Result;
using astrala::Status;
using astrala::testing::HttpReply;
namespace app = astrala::app;
namespace A3 = astrala::feat_audio3d;

astrala::app::FeatureSet features();   // the library's FeatureSet (register.cpp)

inline std::string repo() { return stdfs::weakly_canonical(ASTRALA_REPO_ROOT).string(); }
inline std::string fixture(std::string_view f) { return std::format("{}/{}", ASTRALA_A3_FIXTURES, f); }
inline std::string scratch() { return stdfs::weakly_canonical(ASTRALA_APP_SCRATCH).string(); }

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

// server._prepare_run stand-in: counts calls per account and answers 429 past `limit` (the account's rate limit).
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
    int count(const std::string& who) {
        std::lock_guard lock(mu);
        return calls[who];
    }
};

class FakeStt final : public A3::MediaEngine {
public:
    std::atomic<int> calls{0};
    Result<Json> transcribe(std::span<const std::uint8_t> wav, std::string_view, std::stop_token) override {
        ++calls;
        const double secs = static_cast<double>(wav.size() > 44 ? wav.size() - 44 : 0) / 2.0 / 16000.0;
        return Json::object({{"text", Json("hello there")}, {"model", Json("fake-stt")}, {"duration", Json(secs)}});
    }
    bool stt_available() override { return true; }
    void unload_all() noexcept override {}
};

// ---------------------------------------------------------------------------------------------- media builders
inline std::string wav_tone(double seconds, std::uint32_t rate = 24000, double amp = 0.3, double hz = 220) {
    astrala::media::Pcm pcm;
    pcm.rate = rate;
    pcm.channels = 1;
    const auto n = static_cast<std::size_t>(seconds * rate);
    pcm.samples.resize(n);
    for (std::size_t i = 0; i < n; ++i)
        pcm.samples[i] = static_cast<float>(amp * std::sin(2.0 * 3.14159265358979 * hz * static_cast<double>(i) / rate));
    auto w = astrala::media::write_wav(pcm, astrala::media::WavFormat::pcm16);
    return w ? std::string(w->begin(), w->end()) : std::string();
}
// A WAV header that claims `seconds` of 16-bit mono audio but carries little data (hostile declared duration).
inline std::string wav_liar(double seconds, std::uint32_t rate = 16000) {
    const double want = seconds * rate * 2;
    const auto data_bytes = want >= 4.0e9 ? std::uint32_t{4'000'000'000} : static_cast<std::uint32_t>(want);
    std::string h = "RIFF";
    auto u32 = [&](std::uint32_t v) { for (int i = 0; i < 4; ++i) h.push_back(static_cast<char>((v >> (8 * i)) & 0xff)); };
    auto u16 = [&](std::uint16_t v) { for (int i = 0; i < 2; ++i) h.push_back(static_cast<char>((v >> (8 * i)) & 0xff)); };
    u32(36 + data_bytes);
    h += "WAVEfmt ";
    u32(16); u16(1); u16(1); u32(rate); u32(rate * 2); u16(2); u16(16);
    h += "data";
    u32(data_bytes);
    h += std::string(4096, '\x01');
    return h;
}
inline std::string png_of(std::uint32_t w, std::uint32_t h) {   // header only: enough for the bounded probe
    std::string s = "\x89PNG\r\n\x1a\n";
    s += std::string("\0\0\0\x0dIHDR", 8);
    for (std::uint32_t v : {w, h})
        for (int i = 3; i >= 0; --i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
    s += std::string("\x08\x02\0\0\0", 5);
    s += std::string("\0\0\0\0", 4);   // CRC (not checked by the probe)
    s += std::string("\0\0\0\x01IDAT\0\0\0\0\0", 13);
    s += std::string("\0\0\0\0IEND\xae\x42\x60\x82", 12);
    return s;
}
inline std::string glb_bytes() {
    std::string s = "glTF";
    s += std::string("\x02\0\0\0", 4);
    s += std::string("\x14\0\0\0", 4);
    s += std::string(8, '\0');
    return s;
}

// ---------------------------------------------------------------------------------------------- engines
struct Engines {
    std::mutex mu;
    std::condition_variable_any cv;
    bool hold = false;              // engines wait while true (queue / cancel tests)
    std::atomic<int> running{0}, max_running{0}, calls{0};
    std::vector<std::string> order;
    std::string fail_with;          // non-empty: the engine fails with this engine line
    void wait_released(std::stop_token stop) {
        std::unique_lock lock(mu);
        cv.wait(lock, stop, [&] { return !hold; });
    }
    void release() {
        std::lock_guard lock(mu);
        hold = false;
        cv.notify_all();
    }
    void enter(std::string label) {
        int now = ++running;
        int m = max_running.load();
        while (now > m && !max_running.compare_exchange_weak(m, now)) {}
        std::lock_guard lock(mu);
        order.push_back(std::move(label));
    }
};

inline std::shared_ptr<A3::EngineOverrides> fake_engines(std::shared_ptr<Engines> e, app::Services* svc_for_errors) {
    auto o = std::make_shared<A3::EngineOverrides>();
    o->audio = [e, svc_for_errors](A3::audiogen::EngineCall& call) -> Result<A3::audiogen::EngineOutput> {
        ++e->calls;
        e->enter(call.payload["text"].is_string() ? call.payload["text"].str() : call.payload["caption"].str());
        e->wait_released(call.stop);
        --e->running;
        if (call.stop.stop_requested()) return astrala::fail("cancelled", "cancelled", 499);
        if (!e->fail_with.empty())
            return astrala::fail("engine", A3::engine_failure(svc_for_errors, "audio engine", 1, e->fail_with, call.error_detail), 500);
        if (call.on_event) call.on_event(Json::object({{"event", Json("phase")}, {"phase", Json("generating")}}));
        return A3::audiogen::EngineOutput{wav_tone(1.0), Json::object({{"peak_memory_gb", Json(0.5)}})};
    };
    return o;
}

// ---------------------------------------------------------------------------------------------- the app
inline void write_file(const stdfs::path& p, std::string_view data);

// The pinned ACE-Step snapshot with placeholder GGUF files (never given to a real engine).
inline void put_acestep_snapshot(const stdfs::path& hub) {
    const stdfs::path snap = hub / "models--Serveurperso--ACE-Step-1.5-GGUF" / "snapshots" / "666ac70204440867d8c01ba4b119cc79c95b370a";
    std::error_code ec;
    stdfs::create_directories(snap, ec);
    for (const char* f : {"acestep-5Hz-lm-4B-Q8_0.gguf", "Qwen3-Embedding-0.6B-Q8_0.gguf", "acestep-v15-turbo-Q8_0.gguf", "vae-BF16.gguf"})
        write_file(snap / f, std::string("GGUF\x03\0\0\0", 8));
}

struct Harness {
    std::shared_ptr<FakeAgent> agent = std::make_shared<FakeAgent>();
    std::shared_ptr<FakeStt> stt = std::make_shared<FakeStt>();
    std::shared_ptr<Engines> engines = std::make_shared<Engines>();
    std::shared_ptr<A3::EngineOverrides> overrides;
    std::shared_ptr<app::HelperHost> helpers;   // set before construction through the constructor argument
    bool with_stt = true;
    app::Feature pre;
    std::vector<const app::Feature*> list;
    std::unique_ptr<astrala::testing::TestApp> app;

    std::function<Status(app::Services&)> provide_more;   // more provides before the features install (local models)

    explicit Harness(std::string mode = "server", Json config = Json::object(), bool with_fake_stt = true, bool fake_engines_on = true,
                     std::shared_ptr<app::HelperHost> host = nullptr, std::function<Status(app::Services&)> more = {})
        : helpers(std::move(host)), with_stt(with_fake_stt), provide_more(std::move(more)) {
        pre.name = "a3_test_setup";
        pre.order = -2;
        pre.install = [this, fake_engines_on, server = mode == "server"](app::Routes&, app::Services& svc) -> Status {
            if (server)
                if (auto r = svc.provide<app::AuthService>(std::make_shared<MultiAuth>()); !r) return r;
            if (auto r = svc.set_agent(agent); !r) return r;
            if (helpers)
                if (auto r = svc.set_helpers(helpers); !r) return r;
            if (with_stt)
                if (auto r = svc.provide<A3::MediaEngine>(stt); !r) return r;
            if (provide_more)
                if (auto r = provide_more(svc); !r) return r;
            if (fake_engines_on) {
                put_acestep_snapshot(stdfs::path(svc.paths().hf_hub));   // placeholder files: the in-process fake runs
                overrides = fake_engines(engines, &svc);
                if (auto r = svc.provide<A3::EngineOverrides>(overrides); !r) return r;
            }
            return {};
        };
        list.push_back(&pre);
        for (const auto* f : features()) list.push_back(f);
        astrala::testing::TestAppOptions o;
        o.features = list;
        o.mode = mode;
        o.config = std::move(config);
        o.scratch = scratch();
        o.name = "a3";
        app = std::make_unique<astrala::testing::TestApp>(std::move(o));
    }
    app::Services& svc() { return app->services(); }
    static std::string as(std::string_view who) { return who.empty() ? std::string() : std::format("X-Test-User: {}\r\nCookie: astrala_test=1\r\n", who); }
    HttpReply get(std::string_view who, std::string_view target, std::string_view extra = {}) {
        return app->get(target, as(who) + std::string(extra));
    }
    HttpReply post(std::string_view who, std::string_view target, std::string_view body, std::string_view extra = {}) {
        return app->post(target, body, as(who) + std::string(extra));
    }
    HttpReply raw(std::string_view who, std::string_view method, std::string_view target, std::string_view body,
                  std::string_view head) {
        return astrala::testing::http_request(app->port(), method, target, body, as(who) + std::string(head));
    }
    HttpReply del(std::string_view who, std::string_view target) { return app->del(target, as(who)); }
    std::shared_ptr<A3::State> state() { return svc().find<A3::State>(); }
};

inline std::string multipart(const std::vector<std::pair<std::string, std::string>>& fields, const std::string& file,
                             const std::string& filename = "voice.wav", const std::string& boundary = "XyZ123boundary") {
    std::string b;
    for (const auto& [k, v] : fields)
        b += std::format("--{}\r\nContent-Disposition: form-data; name=\"{}\"\r\n\r\n{}\r\n", boundary, k, v);
    if (!filename.empty() || !file.empty())
        b += std::format("--{}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"{}\"\r\nContent-Type: audio/wav\r\n\r\n",
                         boundary, filename) + file + "\r\n";
    b += std::format("--{}--\r\n", boundary);
    return b;
}
inline std::string mp_head(std::size_t, const std::string& boundary = "XyZ123boundary") {
    return std::format("Content-Type: multipart/form-data; boundary={}\r\n", boundary);
}

struct EnvGuard {
    std::string name;
    std::optional<std::string> old;
    EnvGuard(std::string n, const char* value) : name(std::move(n)) {
        if (const char* v = std::getenv(name.c_str())) old = v;
        if (value) ::setenv(name.c_str(), value, 1);
        else ::unsetenv(name.c_str());
    }
    ~EnvGuard() {
        if (old) ::setenv(name.c_str(), old->c_str(), 1);
        else ::unsetenv(name.c_str());
    }
    EnvGuard(const EnvGuard&) = delete;
    EnvGuard& operator=(const EnvGuard&) = delete;
};

inline void write_file(const stdfs::path& p, std::string_view data) {
    (void)astrala::fs::create_directories(p.parent_path(), 0700);
    (void)astrala::fs::write_file_atomic(p, data, 0600);
}
inline std::string safetensors_bytes() { return std::string("\x02\0\0\0\0\0\0\0{}", 10); }

// Polls a job until it leaves queued/running.
inline Json wait_job(Harness& h, std::string_view who, std::string_view url, int ms = 15000) {
    Json j;
    for (int i = 0; i < ms / 20; ++i) {
        j = h.get(who, url).json();
        const std::string st = j["status"].is_string() ? j["status"].str() : "";
        if (st != "queued" && st != "running") return j;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return j;
}

}   // namespace a3t
