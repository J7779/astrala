// llama.cpp provider against a fake llama-server (fake_llama.cpp; never a real model). The fake picks its port from
// the command line (free ports from the kernel; the kernel range is outside 18750-18799, but nothing else listens).
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <format>
#include <thread>

#include "http/testenv.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_localmodels/llamacpp.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "fakes.hpp"
#include "programs.hpp"
#include "ps.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_localmodels;
namespace fs = std::filesystem;

namespace {

struct Rig {
    fs::path root;
    std::shared_ptr<Presets> presets;
    LlamaRuntimeConfig config;
    std::unique_ptr<LlamaCppProvider> provider;

    explicit Rig(const std::string& name, bool sandbox = true) : root(wp05::scratch(name)) {
        fs::create_directories(root / "models");
        presets = std::make_shared<Presets>(root / "data" / "models.ini");
        config.root = root;
        config.runtime = root / "data" / "runtime";
        config.logs = root / "data" / "logs";
        config.command_override = LlamaCommand{{wp05::fake_llama()},
                                               "fake"};
        config.sandbox = sandbox;
        provider = std::make_unique<LlamaCppProvider>(presets, config);
    }
    ~Rig() {
        if (provider) provider->shutdown();
    }
    void add(const std::string& name, const std::string& mode = "", bool mmproj = false) {
        // neither "/" nor ":" (a Windows path takes no colon) in the file name
        const auto file = root / "models" / (text::replace_all(text::replace_all(name, "/", "_"), ":", "_") + ".gguf");
        wp05::write(file, "GGUF");
        if (!mode.empty()) wp05::write(fs::path(file.string() + ".mode"), mode);
        KeyValues kv{{"model", file.string()}, {"ctx-size", "8192"}, {"parallel", "2"}};
        if (mmproj) {
            wp05::write(root / "models" / "mm.gguf", "GGUF");
            kv.emplace_back("mmproj", (root / "models" / "mm.gguf").string());
        }
        (void)presets->ensure(name, kv, "");
    }
    std::string wait_state(const std::string& name, std::chrono::milliseconds limit = std::chrono::milliseconds(15000)) {
        const auto until = std::chrono::steady_clock::now() + limit;
        std::string s;
        while (std::chrono::steady_clock::now() < until) {
            s = provider->status(name)["state"].str();
            if (s != "loading") return s;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return s;
    }
};

std::vector<app::ProviderEvent> chat(LlamaCppProvider& p, const std::string& name, const std::string& text, bool tools = false) {
    app::ChatRequest r;
    r.messages = Json::array();
    r.messages.push_back(Json::object({{"role", Json("user")}, {"content", Json(text)}}));
    if (tools) {
        r.tools = Json::array();
        r.tools.push_back(Json::object({{"type", Json("function")}, {"function", Json::object({{"name", Json("get")}})}}));
    }
    r.params = Json::object({{"temperature", Json(0.5)}});
    std::vector<app::ProviderEvent> out;
    p.stream(name, r, [&](const app::ProviderEvent& e) {
        out.push_back(e);
        return true;
    }, {});
    return out;
}

std::string joined(const std::vector<app::ProviderEvent>& ev, app::ProviderEvent::Kind k) {
    std::string s;
    for (const auto& e : ev) if (e.kind == k) s += e.text;
    return s;
}

}   // namespace

TEST(llama_command_line_and_checks) {
    Rig rig("llama_cmd");
    rig.add("org/m:Q4_K_M", "", true);
    const fs::path key = rig.config.runtime / "llama-x.key";
    auto c = rig.provider->command_for("org/m:Q4_K_M", 4096, 18760, key);
    REQUIRE(c.has_value());
    const auto& argv = c->first;
    auto has_pair = [&](std::string_view a, std::string_view b) {
        for (std::size_t i = 0; i + 1 < argv.size(); ++i) if (argv[i] == a && argv[i + 1] == b) return true;
        return false;
    };
    auto has = [&](std::string_view a) { return std::find(argv.begin(), argv.end(), a) != argv.end(); };
    CHECK(has_pair("--host", "127.0.0.1"));
    CHECK(has_pair("--port", "18760"));
    CHECK(has_pair("--alias", "org/m:Q4_K_M"));
    CHECK(has_pair("--api-key-file", key.string()));
    CHECK(has_pair("--cors-origins", "http://127.0.0.1"));
    CHECK(has("--no-webui"));
    CHECK(has("--offline"));
    // The load's context comes last and wins over the preset's ctx-size.
    CHECK_EQ(argv[argv.size() - 2], std::string("--ctx-size"));
    CHECK_EQ(argv.back(), std::string("4096"));
    CHECK(has_pair("--ctx-size", "8192"));
    CHECK(has_pair("--parallel", "2"));
    // The option table was read from --help and cached.
    // (Asked of a copy: the answer of the stand-in itself may be known already from an earlier test.)
    rig.config.command_override = LlamaCommand{{astrala::testing::copy_program(wp05::fake_llama(), rig.root / "fake-llama-options").string()}, "fake"};
    CHECK(llama_options(rig.config).size() >= 6u);
    CHECK(fs::exists(rig.config.runtime / "llama-options.json"));

    // Only GGUF files are passed to llama.cpp.
    wp05::write(rig.root / "models" / "w.bin", "x");
    (void)rig.presets->ensure("org/bad", {{"model", (rig.root / "models" / "w.bin").string()}}, "");
    auto bad = rig.provider->command_for("org/bad", std::nullopt, 18760, key);
    REQUIRE(!bad.has_value());
    CHECK(bad.error().message.find("is not a GGUF file") != std::string::npos);
    wp05::write(rig.root / "models" / "lora.safetensors", "x");
    (void)rig.presets->ensure("org/lora", {{"model", (rig.root / "models" / "org_m_Q4_K_M.gguf").string()},
                                     {"lora", (rig.root / "models" / "lora.safetensors").string()}}, "");
    auto lora = rig.provider->command_for("org/lora", std::nullopt, 18760, key);
    REQUIRE(!lora.has_value());
    CHECK(lora.error().message.starts_with("lora:"));
    // lora-scaled holds "path:scale" entries: the scale is not part of the file name, and every entry is checked.
    const std::string good_model = (rig.root / "models" / "org_m_Q4_K_M.gguf").string();
    wp05::write(rig.root / "models" / "Qwen4-35B-A3B-Heretic-V2-DenseOnly.gguf", "GGUF");
    const std::string adapter = (rig.root / "models" / "Qwen4-35B-A3B-Heretic-V2-DenseOnly.gguf").string();
    int case_no = 0;
    for (const std::string& v : {adapter + ":1.5", adapter + ":-0.5", adapter + ":2", adapter, adapter + ":1.5, " + adapter + ":.25"}) {
        const std::string section = std::format("org/lscaled{}", case_no++);
        REQUIRE(rig.presets->ensure(section, {{"model", good_model}, {"lora-scaled", v}}, "").has_value());
        auto ok = rig.provider->command_for(section, std::nullopt, 18760, key);
        CHECK(ok.has_value());
        if (!ok) std::fprintf(stderr, "lora-scaled '%s': %s\n", v.c_str(), ok.error().message.c_str());
    }
    (void)rig.presets->ensure("org/lscaled-bad", {{"model", good_model},
                                         {"lora-scaled", adapter + ":1.5," + (rig.root / "models" / "lora.safetensors").string() + ":1"}}, "");
    auto later = rig.provider->command_for("org/lscaled-bad", std::nullopt, 18760, key);
    REQUIRE(!later.has_value());
    CHECK(later.error().message.starts_with("lora-scaled: lora.safetensors is not a GGUF file"));
    (void)rig.presets->ensure("org/lplain", {{"model", good_model}, {"lora", adapter + "," + (rig.root / "models" / "w.bin").string()}}, "");
    auto plain = rig.provider->command_for("org/lplain", std::nullopt, 18760, key);
    REQUIRE(!plain.has_value());
    CHECK(plain.error().message.starts_with("lora: w.bin"));
    (void)rig.presets->ensure("org/cv", {{"model", good_model}, {"control-vector-scaled", (rig.root / "models" / "w.bin").string() + ":0.8"}}, "");
    CHECK(!rig.provider->command_for("org/cv", std::nullopt, 18760, key).has_value());
    auto missing = rig.provider->command_for("org/none", std::nullopt, 18760, key);
    CHECK(!missing.has_value());
    (void)rig.presets->ensure("org/gone", {{"model", (rig.root / "models" / "gone.gguf").string()}}, "");
    auto gone = rig.provider->command_for("org/gone", std::nullopt, 18760, key);
    REQUIRE(!gone.has_value());
    CHECK(gone.error().message.starts_with("model file not found"));
    // llama.cpp never downloads: an hf-repo / model-url preset is refused, and so are download options in any form.
    (void)rig.presets->ensure("org/hf", {{"hf-repo", "someone/model-GGUF"}}, "");
    auto hf = rig.provider->command_for("org/hf", std::nullopt, 18760, key);
    REQUIRE(!hf.has_value());
    CHECK(hf.error().message.find("download") != std::string::npos);
    (void)rig.presets->ensure("org/url", {{"model", (rig.root / "models" / "org_m_Q4_K_M.gguf").string()}, {"model-url", "https://x/y.gguf"}}, "");
    CHECK(!rig.provider->command_for("org/url", std::nullopt, 18760, key).has_value());
    for (const auto& a : argv) CHECK(a != "-hf" && a != "-mu" && a != "--model-url" && !a.starts_with("--hf-"));
    // The sandbox profile denies outbound network beyond loopback and writes outside logs/runtime.
    const auto prof = llama_sandbox_profile(rig.config);
    CHECK(prof.find("(deny network-outbound)") != std::string::npos);
    CHECK(prof.find("(deny file-write*)") != std::string::npos);
}

// A 1M-token model starts with the default cap unless its preset or the load says otherwise; a smaller one is left alone.
TEST(llama_default_context_is_capped) {
    Rig rig("llama_ctx");
    const fs::path key = rig.config.runtime / "llama-x.key";
    const auto section = [&](const std::string& name, std::uint32_t trained, KeyValues extra) {
        const auto file = rig.root / "models" / (name + ".gguf");
        wp05::Gguf g;
        g.head(2).kv_str("general.architecture", "muse-glimmer").kv_u32("muse-glimmer.context_length", trained);
        wp05::write(file, g.b);
        KeyValues kv{{"model", file.string()}};
        for (auto& e : extra) kv.push_back(std::move(e));
        (void)rig.presets->ensure(name, kv, "");
    };
    const auto ctx = [&](const std::string& name, std::optional<std::int64_t> asked) {
        auto c = rig.provider->command_for(name, asked, 18760, key);
        return c ? last_ctx(c->first) : std::nullopt;
    };
    section("big", 1048576, {});
    section("all", 1048576, {{"ctx-size", "0"}});
    section("set", 1048576, {{"ctx-size", "500000"}});
    section("small", 131072, {});
    CHECK(ctx("big", std::nullopt) == std::optional<std::int64_t>(feat_providers::kDefaultContextCap));
    CHECK(ctx("big", 1048576) == std::optional<std::int64_t>(1048576));
    CHECK(ctx("all", std::nullopt) == std::optional<std::int64_t>(0));
    CHECK(ctx("set", std::nullopt) == std::optional<std::int64_t>(500000));
    CHECK(!ctx("small", std::nullopt).has_value());
    // A drafter that an older version added as a model is no longer listed.
    section("dflash-big", 1048576, {});
    auto listed = rig.provider->list_models({});
    REQUIRE(listed.has_value());
    CHECK_EQ(listed->size(), 4u);
}

// llama.cpp moves and reads the config.ini of the user's configuration folder on every start: Astrala's never see it.
TEST(llama_never_touches_the_users_config) {
    Rig rig("llama_xdg", false);   // no sandbox: the environment alone has to do it
    const fs::path mine = rig.root / "home" / ".config" / "llama.cpp" / "config.ini";
    wp05::write(mine, "ctx-size = 1\n");
    struct Var {   // sets a variable of this process and puts it back
        const char* name;
        std::optional<std::string> old;
        Var(const char* n, const std::string& v) : name(n) {
            if (const char* o = std::getenv(n)) old = o;
            ::setenv(n, v.c_str(), 1);
        }
        ~Var() {
            if (old) ::setenv(name, old->c_str(), 1);
            else ::unsetenv(name);
        }
    };
    const Var home("HOME", (rig.root / "home").string());
    const Var xdg("XDG_CONFIG_HOME", (rig.root / "home" / ".config").string());
    // A copy of the fake: the option table of the original may already be cached in this process.
    const fs::path exe = astrala::testing::copy_program(wp05::fake_llama(), rig.root / "fake-llama-copy");
    rig.config.command_override = LlamaCommand{{exe.string()}, "fake"};
    rig.provider = std::make_unique<LlamaCppProvider>(rig.presets, rig.config);
    CHECK(llama_options(rig.config).size() >= 6u);
    CHECK(fs::exists(mine));
    rig.add("org/x");
    REQUIRE(rig.provider->load("org/x", 2048).has_value());
    CHECK_EQ(rig.wait_state("org/x"), std::string("ready"));
    CHECK(fs::exists(mine));
    CHECK(!fs::exists(rig.root / "home" / ".config" / "llama"));
#if !ASTRALA_WINDOWS   // there the folder inherits the private access list of the data folder
    struct stat st {};
    REQUIRE(::stat((rig.config.runtime / "engine-config").c_str(), &st) == 0);
    CHECK_EQ(static_cast<int>(st.st_mode & 0777), 0700);
#endif
    CHECK(fs::is_empty(rig.config.runtime / "engine-config"));
}

TEST(llama_load_stream_unload) {
    Rig rig("llama_run");
    rig.add("org/m:Q4_K_M", "", true);
    REQUIRE(rig.provider->load("org/m:Q4_K_M", 2048).has_value());
    CHECK_EQ(rig.wait_state("org/m:Q4_K_M"), std::string("ready"));
    const Json st = rig.provider->status("org/m:Q4_K_M");
    CHECK_EQ(std::string(st["backend"].str()), std::string("llama.cpp"));
    CHECK(st["pid"].is_int());
    CHECK_EQ(st["context"].int_or(0), 2048);
    CHECK_EQ(rig.provider->context_size("org/m:Q4_K_M").value_or(0), 2048);   // from /props
    CHECK(rig.provider->supports_vision("org/m:Q4_K_M"));
    CHECK_EQ(rig.provider->concurrency("org/m:Q4_K_M").value_or(0), 2);
    const int pid = static_cast<int>(st["pid"].int_or(0));
    // Key file 0600 under runtime, the registry names the model, find_servers sees it by its key-file path.
    fs::path key;
    for (const auto& e : fs::directory_iterator(rig.config.runtime))
        if (e.path().extension() == ".key") key = e.path();
    REQUIRE(!key.empty());
#if ASTRALA_WINDOWS   // no POSIX mode bits: the key file is private through its DACL
    CHECK(fs::is_regular_file(key));
#else
    struct stat sb {};
    REQUIRE(::stat(key.c_str(), &sb) == 0);
    CHECK_EQ(sb.st_mode & 0777, 0600u);
#endif
    CHECK(key.filename().string().starts_with("llama-org-m-Q4-K-M-"));
    const auto reg = wp05::read(rig.config.runtime / "llama-servers.json");
    CHECK(reg.find("\"org/m:Q4_K_M\"") != std::string::npos);
    bool seen = false;
    for (const auto& s : find_servers(rig.config.runtime)) if (s.pid == pid) seen = (s.model == std::optional<std::string>("org/m:Q4_K_M"));
    CHECK(seen);
    // A guardian watches this process and the server.
    {
        CHECK(astrala::testing::ps_any(std::format("--astrala-guardian {} {}", ::getpid(), pid)));
    }
    {
        // The server process itself: sandbox-exec exec'd into the server (still confined). Only this pid is looked at:
        // other programs on the machine may run sandbox-exec too.
        const std::string command = astrala::testing::ps_command(pid);
        CHECK(!command.empty());
#if ASTRALA_MACOS
        CHECK(command.find("sandbox-exec") == std::string::npos);
#endif
    }
    // Stream: reasoning, text, tool call, done with stats.
    auto ev = chat(*rig.provider, "org/m:Q4_K_M", "hello", true);
    CHECK_EQ(joined(ev, app::ProviderEvent::Kind::reasoning), std::string("hmm"));
    CHECK_EQ(joined(ev, app::ProviderEvent::Kind::text), std::string("echo: hello"));
    REQUIRE(!ev.empty());
    CHECK(ev.back().kind == app::ProviderEvent::Kind::done);
    CHECK_EQ(ev.back().stats.output_tokens.value_or(0), 3);
    CHECK_EQ(ev.back().stats.finish_reason, std::string("tool_calls"));   // openai_compat: calls made
    bool tool = false;
    for (const auto& e : ev) {
        if (e.kind == app::ProviderEvent::Kind::tool_call) {
            tool = e.call_name == "get" && e.arguments["a"].int_or(0) == 1 && e.call_id == "c1";
        }
    }
    CHECK(tool);
    auto emb = rig.provider->embed("org/m:Q4_K_M", {"abc", "de"}, {});
    REQUIRE(emb.has_value());
    CHECK_EQ((*emb)[0][0], 3.0f);
    CHECK_EQ((*emb)[1][0], 2.0f);
    // The log was captured.
    bool logged = false;
    for (const auto& e : fs::directory_iterator(rig.config.logs))
        if (wp05::read(e.path()).find("fake llama-server") != std::string::npos) logged = true;
    CHECK(logged);
    auto list = rig.provider->list_models({});
    REQUIRE(list.has_value());
    CHECK((*list)[0]["loaded"].truthy());
    CHECK_EQ(rig.provider->loaded().size(), 1u);
    REQUIRE(rig.provider->unload("org/m:Q4_K_M").has_value());
    CHECK(!fs::exists(key));
    CHECK(rig.provider->verify_unloaded("org/m:Q4_K_M"));
    CHECK(test_kill0(pid) != 0);
    CHECK_EQ(std::string(rig.provider->status("org/m:Q4_K_M")["state"].str()), std::string("idle"));
    auto after = chat(*rig.provider, "org/m:Q4_K_M", "x");
    REQUIRE(after.size() == 1u);
    CHECK(after[0].kind == app::ProviderEvent::Kind::error);
    CHECK(after[0].text.find("is not loaded") != std::string::npos);
}

TEST(llama_misbehaving_servers) {
    Rig rig("llama_bad");
    rig.add("a:crash", "crash_start");
    rig.add("b:slow", "slow_start");
    rig.add("c:stream", "crash_stream");
    rig.add("d:hang", "hang_shutdown");
    rig.add("e:port", "wrong_port");
    REQUIRE(rig.provider->load("a:crash", std::nullopt).has_value());
    REQUIRE(rig.provider->load("b:slow", std::nullopt).has_value());
    REQUIRE(rig.provider->load("c:stream", std::nullopt).has_value());
    REQUIRE(rig.provider->load("d:hang", std::nullopt).has_value());
    REQUIRE(rig.provider->load("e:port", std::nullopt).has_value());
    CHECK_EQ(rig.wait_state("a:crash"), std::string("error"));
    const std::string err(rig.provider->status("a:crash")["error"].string_or(""));
    CHECK(err.find("exited with code 3 while loading") != std::string::npos);
    CHECK(err.find("failed to load model") != std::string::npos);   // the log tail
    CHECK(std::string(rig.provider->status("b:slow")["state"].str()) == "loading");
    CHECK_EQ(rig.wait_state("b:slow"), std::string("ready"));
    CHECK_EQ(rig.wait_state("c:stream"), std::string("ready"));
    auto ev = chat(*rig.provider, "c:stream", "x");
    REQUIRE(!ev.empty());
    // The fake's stream has no length (read to EOF), so its death looks like a clean end, to httpx as to
    // chat_stream: the stream ends with one terminal event and the server's state turns to error below.
    CHECK(ev.back().kind == app::ProviderEvent::Kind::error || ev.back().kind == app::ProviderEvent::Kind::done);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const Json cs = rig.provider->status("c:stream");
    CHECK_EQ(std::string(cs["state"].str()), std::string("error"));
    CHECK(std::string(cs["error"].string_or("")).find("stopped unexpectedly (exit code 9)") != std::string::npos);
    // Never healthy: still loading; unload stops it.
    CHECK_EQ(std::string(rig.provider->status("e:port")["state"].str()), std::string("loading"));
    CHECK_EQ(rig.wait_state("d:hang"), std::string("ready"));
    const int hang = static_cast<int>(rig.provider->status("d:hang")["pid"].int_or(0));
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(rig.provider->unload("d:hang").has_value());
    const auto took = std::chrono::steady_clock::now() - t0;
#if ASTRALA_WINDOWS   // a program cannot ignore being ended there
    CHECK(took < std::chrono::milliseconds(5500));
#else
    CHECK(took >= std::chrono::milliseconds(5500));   // SIGTERM ignored: 6 s grace, then SIGKILL
#endif
    CHECK(test_kill0(hang) != 0);
    rig.provider->shutdown();
    CHECK(find_servers(rig.config.runtime).empty());
}

TEST(llama_orphans_reaped) {
    auto root = wp05::scratch("llama_orphan");
    const fs::path runtime = root / "runtime";
    fs::create_directories(runtime);
    wp05::write(runtime / "llama-orphan.key", "k\n");
    wp05::write(root / "m.gguf", "GGUF");
    // A server whose owner is gone: recorded with a dead owner pid.
    proc::SpawnOptions o;
    o.argv = {wp05::fake_llama(), "--model",
              (root / "m.gguf").string(), "--port", "0", "--api-key-file", (runtime / "llama-orphan.key").string()};
    o.env = proc::Environment::engine();
    auto p = proc::Process::spawn(o);
    REQUIRE(p.has_value());
    for (int i = 0; i < 40 && find_servers(runtime).empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    wp05::write(runtime / "llama-servers.json",
                std::format(R"({{"{}": {{"owner": 999999, "model": "x"}}}})", p->pid()));
    auto servers = find_servers(runtime);
    REQUIRE(servers.size() == 1u);
    CHECK_EQ(servers[0].owner.value_or(0), 999999);
    // A server of this Astrala that is alive and owned is kept.
    CHECK(reap_orphans(root / "other-runtime").empty());
    // A real orphan is not our child; here a thread reaps it so it does not linger as a zombie.
    const auto pid = p->pid();
    std::jthread reaper([&] { (void)p->wait_for(std::chrono::milliseconds(10000)); });
    const auto killed = reap_orphans(runtime);
    reaper.join();
    REQUIRE(killed.size() == 1u);
    CHECK_EQ(killed[0], pid);
    CHECK(find_servers(runtime).empty());
    CHECK_EQ(wp05::read(runtime / "llama-servers.json"), std::string("{}"));
}

TEST(llama_stray_sweep) {
    Rig rig("llama_stray");
    const fs::path runtime = rig.config.runtime;
    fs::create_directories(runtime);
    wp05::write(runtime / "llama-stray.key", "k\n");
    wp05::write(rig.root / "m.gguf", "GGUF");
    proc::SpawnOptions o;
    o.argv = {wp05::fake_llama(), "--model",
              (rig.root / "m.gguf").string(), "--port", "0", "--api-key-file", (runtime / "llama-stray.key").string()};
    o.env = proc::Environment::engine();
    auto p = proc::Process::spawn(o);
    REQUIRE(p.has_value());
    for (int i = 0; i < 40 && find_servers(runtime).empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // Owned by this process but unknown to the provider: a stray.
    wp05::write(runtime / "llama-servers.json", std::format(R"({{"{}": {{"owner": {}, "model": "s"}}}})", p->pid(), test_pid()));
    CHECK(reap_orphans(runtime).empty());   // not an orphan: its owner is alive
    const auto pid = p->pid();
    std::jthread reaper([&] { (void)p->wait_for(std::chrono::milliseconds(10000)); });
    const auto swept = rig.provider->sweep_strays();
    reaper.join();
    REQUIRE(swept.size() == 1u);
    CHECK_EQ(swept[0], std::string("llamacpp::s"));
    CHECK(test_kill0(pid) != 0);
}

TEST(llama_restore_leaves_running_server_alone) {
    Rig rig("llama_restore");
    rig.add("org/m:Q4_K_M");
    REQUIRE(rig.provider->load("org/m:Q4_K_M", std::nullopt).has_value());
    REQUIRE(rig.wait_state("org/m:Q4_K_M") == "ready");
    const auto pid = rig.provider->status("org/m:Q4_K_M")["pid"].int_or(0);
    LocalModels lm;
    lm.presets = rig.presets;
    lm.library = std::make_shared<Library>(LibraryPaths{rig.root / "hub", rig.root / "models", [] { return std::string(); }}, rig.presets);
    // The restored models.ini changes this model's settings; the running server keeps going until the next load.
    std::string ini = wp05::read(rig.presets->path());
    ini += "\n[org/other:Q8_0]\nmodel = /y.gguf\n";
    wp05::write(rig.presets->path(), ini);
    REQUIRE(reload_after_restore(lm).has_value());
    CHECK(rig.presets->has("org/other:Q8_0"));
    const Json st = rig.provider->status("org/m:Q4_K_M");
    CHECK_EQ(std::string(st["state"].str()), std::string("ready"));
    CHECK_EQ(st["pid"].int_or(-1), pid);
    auto ev = chat(*rig.provider, "org/m:Q4_K_M", "still here");
    CHECK_EQ(joined(ev, app::ProviderEvent::Kind::text), std::string("echo: still here"));
}
