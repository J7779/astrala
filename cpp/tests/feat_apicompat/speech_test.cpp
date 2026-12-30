// Local speech over real HTTP: speech-to-text runs whisper.cpp (whisper-cli, one process per request) with a fake
// whisper-cli that this test writes as a small shell script (no model, nothing downloaded). Covered: the model-safety
// check of the whisper model file, the before-start hook, the job time limit killing the engine's process group,
// uploads probed in the sandboxed media child (a file that is not audio never reaches the engine), a missing engine
// program, and text-to-speech, which was removed, answering 410.
#include <signal.h>
#include <sys/stat.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>

#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "astrala/feat_localmodels/presets.hpp"
#include "fakes.hpp"
#include "test.hpp"

astrala::app::FeatureSet astrala_features_apicompat();
astrala::app::FeatureSet astrala_features_helpers();

using namespace astrala;
using namespace apitest;
namespace stdfs = std::filesystem;
namespace LM = feat_localmodels;

namespace {

constexpr std::string_view kRev = "abcdefabcdefabcdefabcdefabcdefabcdefabcd";

// The fake whisper-cli: reads the arguments the engine runner passes and writes <-of>.json as whisper-cli -oj does.
// A model path containing "hang" starts `sleep 6107` as a grandchild and waits (the time limit must kill the group).
constexpr std::string_view kFakeWhisper = R"SH(#!/bin/sh
model=""; wav=""; out=""; lang="en"
while [ $# -gt 0 ]; do
  case "$1" in
    -m) model="$2"; shift 2 ;;
    -f) wav="$2"; shift 2 ;;
    -of) out="$2"; shift 2 ;;
    -l) lang="$2"; shift 2 ;;
    *) shift ;;
  esac
done
[ -f "$model" ] && [ -f "$wav" ] && [ -n "$out" ] || exit 2
case "$model" in *hang*) /bin/sleep 6107 & wait; exit 1 ;; esac
[ "$lang" = auto ] && lang=en
bytes=$(/usr/bin/wc -c < "$wav" | /usr/bin/tr -d ' ')
printf '{"result":{"language":"%s"},"transcription":[{"offsets":{"from":0,"to":500},"text":"  heard %s bytes  "}]}' "$lang" "$bytes" > "$out.json"
)SH";

void write(const stdfs::path& p, std::string_view data) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << data;
}

std::string ggml() { return std::string("lmgg\x01\0\0\0", 8); }   // the GGML magic: what the safety check needs

struct SpeechWorld {
    std::unique_ptr<testing::TestApp> app;
    stdfs::path hub;
    stdfs::path engine;
    std::shared_ptr<FakeModels> models = std::make_shared<FakeModels>();

    explicit SpeechWorld(bool with_engine = true) {
        const stdfs::path base = stdfs::path(ASTRALA_APP_SCRATCH) / "speech";
        hub = base / "hub";
        std::error_code ec;
        stdfs::remove_all(base, ec);
        model("someone/whisper-fake");
        model("someone/whisper-hang");
        const auto bad = model("someone/whisper-unsafe");
        write(bad / "ggml-base.bin", std::string("\x80\x04\x95pickle", 9));   // a pickle under a whisper.cpp name
        engine = base / "engine" / "whisper-cli";
        if (with_engine) {
            write(engine, kFakeWhisper);
#if !ASTRALA_WINDOWS   // a script engine; Windows runs no shell script (see the note in the port report)
            ::chmod(engine.c_str(), 0700);
#endif
        }
        testing::TestAppOptions o;
        o.name = "apicompat-speech";
        o.scratch = ASTRALA_APP_SCRATCH;
        for (const auto* f : astrala_features_helpers()) o.features.push_back(f);
        for (const auto* f : astrala_features_apicompat()) o.features.push_back(f);
        app = std::make_unique<testing::TestApp>(std::move(o));
        if (!app->ok()) return;
        app::Services& svc = app->services();
        auto lm = std::make_shared<LM::LocalModels>();
        lm->presets = std::make_shared<LM::Presets>(base / "models.ini");
        lm->library = std::make_shared<LM::Library>(LM::LibraryPaths{hub, base / "models", [] { return std::string(); }}, lm->presets);
        (void)svc.provide<LM::LocalModels>(lm);
        (void)svc.provide<feat_apicompat::Models>(models);
        (void)svc.provide<feat_apicompat::SpeechEngine>(feat_apicompat::make_local_speech(svc, engine.string()));
    }
    stdfs::path model(const std::string& repo) {
        std::string dir = "models--";
        for (char c : repo) dir += c == '/' ? std::string("--") : std::string(1, c);
        write(hub / dir / "refs" / "main", kRev);
        const stdfs::path snap = hub / dir / "snapshots" / std::string(kRev);
        write(snap / "ggml-base.bin", ggml());
        return snap;
    }
    testing::HttpReply post(std::string_view path, std::string_view body, std::string_view head = "Content-Type: application/json\r\n") {
        return testing::http_request(app->port(), "POST", path, body, head);
    }
    testing::HttpReply transcribe(std::string_view model, std::string_view file) {
        const std::string bnd = "XyZbound";
        return post("/v1/audio/transcriptions", multipart(bnd, {{"file", "a.wav", std::string(file)}, {"model", "", std::string(model)}}),
                    std::format("Content-Type: multipart/form-data; boundary={}\r\n", bnd));
    }
    bool grandchild_alive() {   // the hanging fake's `sleep 6107`
        FILE* p = ::popen("/usr/bin/pgrep -f 'slee[p] 6107'", "r");   // [p]: never matches the sh -c line itself (Linux's dash keeps it)
        if (p == nullptr) return false;
        char buf[64];
        const bool any = std::fgets(buf, sizeof buf, p) != nullptr;
        ::pclose(p);
        return any;
    }
};

}   // namespace

TEST(local_stt_runs_whisper_cli_and_tts_is_gone) {
#if ASTRALA_WINDOWS
    std::fputs("  SKIPPED: the stand-in engine is a shell script (feat_audio3d runs whisper-cli's stand-in on Windows)\n", stderr);
    return;
#endif
    SpeechWorld w;
    REQUIRE(w.app->ok());
    auto st = testing::http_request(w.app->port(), "GET", "/api/media/status");
    CHECK_EQ(st.status, 200);
    const Json s = Json::parse(st.body).value_or(Json());
    CHECK(s["stt"]["available"].truthy() && s["stt"]["source"].str() == "local");
    CHECK(!s["tts"]["available"].truthy());
    auto r = w.transcribe("local::someone/whisper-fake", tone_wav(0.5));
    CHECK_EQ(r.status, 200);
    // 0.5 s at 16 kHz mono 16-bit = 16000 bytes of samples + a 44-byte header; the text comes back stripped.
    CHECK_EQ(Json::parse(r.body).value_or(Json())["text"].str(), "heard 16044 bytes");
    r = w.post("/v1/audio/speech", R"({"input": "Hello there.", "model": "local::someone/whisper-fake"})");
    CHECK(r.status >= 400);
    CHECK(!r.body.starts_with("RIFF"));
}

TEST(unsafe_model_files_never_reach_the_engine) {
    SpeechWorld w;
    REQUIRE(w.app->ok());
    auto r = w.transcribe("local::someone/whisper-unsafe", tone_wav(0.5));
    CHECK_EQ(r.status, 422);
    CHECK(r.body.find("This speech model") != std::string::npos);
}

TEST(missing_engine_program_is_503) {
    SpeechWorld w(false);
    REQUIRE(w.app->ok());
    auto r = w.transcribe("local::someone/whisper-fake", tone_wav(0.25));
    CHECK_EQ(r.status, 503);
}

TEST(not_audio_is_refused_by_the_probe_child) {
    SpeechWorld w;
    REQUIRE(w.app->ok());
    auto r = w.transcribe("local::someone/whisper-fake", std::string("RIFF\x10\0\0\0WAVEjunkjunkjunkjunk", 24));
    CHECK_EQ(r.status, 415);
    r = w.transcribe("local::someone/whisper-fake", "<html>not audio at all</html>");
    CHECK_EQ(r.status, 415);
}

TEST(before_start_hook_refuses_a_job) {
    SpeechWorld w;
    REQUIRE(w.app->ok());
    w.app->services().add_before_start([](std::string_view kind, const Json& info) -> std::optional<app::Refusal> {
        if (kind == "generate" && info["kind"].str() == "stt") return app::Refusal{403, "Licence: speech is off."};
        return std::nullopt;
    });
    auto r = w.transcribe("local::someone/whisper-fake", tone_wav(0.25));
    CHECK_EQ(r.status, 403);
    CHECK(r.body.find("Licence: speech is off.") != std::string::npos);
}

TEST(job_time_limit_kills_the_engine_process_group) {
#if ASTRALA_WINDOWS
    std::fputs("  SKIPPED: the stand-in engine is a shell script (feat_audio3d runs whisper-cli's stand-in on Windows)\n", stderr);
    return;
#endif
    SpeechWorld w;
    REQUIRE(w.app->ok());
    REQUIRE(w.app->services().settings().update_settings(Json::object({{"generation_max_seconds_audio", 2}})).has_value());
    const auto t0 = std::chrono::steady_clock::now();
    auto r = w.transcribe("local::someone/whisper-hang", tone_wav(0.3));
    CHECK_EQ(r.status, 504);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(30));
    bool gone = false;
    for (int i = 0; i < 100 && !gone; ++i) {
        gone = !w.grandchild_alive();
        if (!gone) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    CHECK(gone);
    // The next request starts a fresh engine process and works.
    r = w.transcribe("local::someone/whisper-fake", tone_wav(0.25));
    CHECK_EQ(r.status, 200);
}
