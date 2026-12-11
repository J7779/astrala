// The acestep.cpp and whisper.cpp child flows (engines.hpp) against the fake engine program (fake_engine.cpp, C++):
// success, cancel, time limit, engine failure, hostile output (links, hard links, not-WAV, not-JSON, oversized),
// a missing program, the sandbox (no write outside the job folder), progress parsing and a mutation loop over the
// whisper JSON parser.
#if ASTRALA_WINDOWS
#include "astrala/proc/process.hpp"
#else
#include <signal.h>
#include <sys/stat.h>
#endif

#include <random>

#include "a3support.hpp"
#include "astrala/feat_audio3d/engines.hpp"

namespace {
using namespace a3t;
namespace E = A3::engines;

// The program file name of a fake (Windows: with ".exe", which CreateProcessW needs and the fake strips).
std::string exe(std::string_view n) {
#if ASTRALA_WINDOWS
    return std::string(n) + ".exe";
#else
    return std::string(n);
#endif
}

// The fake copied under the three program names (a copy: the engines refuse nothing here, but names matter).
stdfs::path fake_dir() {
    static const stdfs::path dir = [] {
        const stdfs::path d = stdfs::weakly_canonical(ASTRALA_APP_SCRATCH) / "fake-engines";
        std::error_code ec;
        stdfs::create_directories(d, ec);
        for (const char* n : {"ace-lm", "ace-synth", "whisper-cli"}) {
            // A fresh file, not an overwrite in place: macOS kills (SIGKILL) a program whose signed file was rewritten
            // under the kernel's cached signature (a rebuilt fake copied over the copy of an earlier run).
            stdfs::remove(d / exe(n), ec);
            stdfs::copy_file(ASTRALA_A3_FAKE_ENGINE, d / exe(n), stdfs::copy_options::overwrite_existing, ec);
#if !ASTRALA_WINDOWS
            ::chmod((d / n).c_str(), 0700);
#endif
        }
        return d;
    }();
    return dir;
}

stdfs::path data_dir(std::string_view name) {
    const stdfs::path d = stdfs::weakly_canonical(ASTRALA_APP_SCRATCH) / "engines-data" / std::string(name);
    std::error_code ec;
    stdfs::remove_all(d, ec);
    stdfs::create_directories(d / "models", ec);
    return d;
}

E::MusicJob music(std::string_view name, std::string caption) {
    E::MusicJob j;
    j.data = data_dir(name);
    j.models = j.data / "models";
    j.request = Json::object({{"caption", Json(std::move(caption))}, {"lyrics", Json("[Instrumental]")}, {"duration", Json(10)},
                              {"seed", Json(7)}});
    j.lm = fake_dir() / exe("ace-lm");
    j.synth = fake_dir() / exe("ace-synth");
    j.limit = std::chrono::milliseconds(20'000);
    return j;
}

bool job_folders_gone(const stdfs::path& data, std::string_view kind) {
    std::error_code ec;
    const stdfs::path base = data / "runtime" / std::string(kind);
    if (!stdfs::exists(base, ec)) return true;
    return stdfs::directory_iterator(base, ec) == stdfs::directory_iterator();
}

std::string ggml_model(const stdfs::path& data) {
    const stdfs::path m = data / "models" / "ggml-base.en-q8_0.bin";
    write_file(m, std::string("lmgg\x01\x02\x03\x04", 8));
    return m.string();
}

E::TranscribeJob stt(std::string_view name, std::string prompt) {
    E::TranscribeJob j;
    j.data = data_dir(name);
    j.model = ggml_model(j.data);
    j.wav = wav_tone(1.0, 16000);
    j.prompt = std::move(prompt);
    j.binary = fake_dir() / exe("whisper-cli");
    j.limit = std::chrono::milliseconds(20'000);
    return j;
}
}   // namespace

TEST(music_runs_lm_then_synth_and_reads_the_wav) {
    auto j = music("ok", "calm piano");
    std::vector<std::string> phases;
    std::vector<std::pair<long long, long long>> progress;
    j.on_event = [&](const Json& ev) {
        if (ev["event"].str() == "phase") phases.push_back(ev["phase"].str());
        if (ev["event"].str() == "progress") progress.emplace_back(ev["done"].int_or(-1), ev["total"].int_or(-1));
    };
    int pids = 0;
    j.on_pid = [&](pid_t p) { pids += p > 0 ? 1 : 0; };
    auto wav = E::run_music(j);
    if (!wav) std::fprintf(stderr, "  run_music: %s: %s\n", wav.error().code.c_str(), wav.error().message.c_str());
    REQUIRE(wav.has_value());
    CHECK(wav->starts_with("RIFF"));
    CHECK_EQ(phases.size(), 2u);
    CHECK_EQ(pids, 2);
    CHECK(std::ranges::find(progress, std::pair<long long, long long>{4, 8}) != progress.end());
    CHECK(job_folders_gone(j.data, "acestep"));
    // no child record is left behind
    std::error_code ec;
    CHECK(!stdfs::exists(j.data / "runtime" / "gen", ec) || stdfs::directory_iterator(j.data / "runtime" / "gen", ec) == stdfs::directory_iterator());
}

TEST(music_engine_failures_and_hostile_outputs) {
    auto code = [](std::string_view name, std::string caption) {
        auto r = E::run_music(music(name, std::move(caption)));
        return r ? std::string("ok") : std::format("{} {}", r.error().status, r.error().code);
    };
    CHECK_EQ(code("lmfail", "x lm-fail"), "500 engine");
    CHECK_EQ(code("lmnone", "x lm-nooutput"), "500 engine");
    CHECK_EQ(code("lmlink", "x lm-symlink"), "500 engine");       // a link is never followed
    CHECK_EQ(code("fail", "x fail"), "500 engine");
    CHECK_EQ(code("none", "x nooutput"), "500 engine");
    CHECK_EQ(code("link", "x symlink"), "500 engine");
    CHECK_EQ(code("hard", "x hardlink"), "500 engine");           // a second hard link: refused
    CHECK_EQ(code("notwav", "x notwav"), "500 engine");
    CHECK_EQ(code("spam", "x spam"), "ok");                       // a 3 MiB line and 2000 lines do not hurt
    std::optional<std::string> detail;
    auto j = music("detail", "x fail");
    j.error_detail = &detail;
    CHECK(!E::run_music(j));
    REQUIRE(detail.has_value());
    CHECK(detail->contains("FATAL"));
    // A request without a caption, and a models folder that does not exist.
    auto k = music("nocap", "x");
    k.request = Json::object();
    CHECK_EQ(E::run_music(k).error().status, 400);
    auto m = music("nomodels", "x");
    m.models = m.data / "missing";
    CHECK_EQ(E::run_music(m).error().status, 503);
}

TEST(music_missing_program) {
    auto j = music("missing", "x");
    j.lm = stdfs::path("/nonexistent/ace-lm");
    auto r = E::run_music(j);
    REQUIRE(!r);
    CHECK_EQ(r.error().status, 503);
    CHECK_EQ(r.error().code, "unavailable");
    j.lm = stdfs::path("relative/ace-lm");
    CHECK_EQ(E::run_music(j).error().status, 503);
}

TEST(music_cancel_and_time_limit_kill_the_child) {
    auto j = music("cancel", "x hang");
    pid_t pid = 0;
    j.on_pid = [&](pid_t p) { pid = p; };
    std::stop_source ss;
    std::jthread canceller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        ss.request_stop();
    });
    const auto t0 = std::chrono::steady_clock::now();
    auto r = E::run_music(j, ss.get_token());
    REQUIRE(!r);
    CHECK_EQ(r.error().code, "cancelled");
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(15));
    REQUIRE(pid > 0);
#if ASTRALA_WINDOWS
    CHECK(!astrala::proc::pid_alive(pid));   // gone
#else
    CHECK(::kill(pid, 0) != 0);   // gone (and reaped)
#endif
    CHECK(job_folders_gone(j.data, "acestep"));

    auto t = music("timeout", "x lm-hang");
    t.limit = std::chrono::milliseconds(700);
    auto r2 = E::run_music(t);
    REQUIRE(!r2);
    CHECK_EQ(r2.error().code, "timeout");
    CHECK_EQ(r2.error().status, 504);
}

TEST(music_sandbox_refuses_writes_outside_the_job_folder) {
    const stdfs::path outside = stdfs::weakly_canonical(ASTRALA_APP_SCRATCH) / "escaped.txt";
    std::error_code ec;
    stdfs::remove(outside, ec);
    auto r = E::run_music(music("escape", "x escape:" + outside.string()));
    CHECK(r.has_value());
    CHECK(!stdfs::exists(outside, ec));
}

TEST(whisper_transcribes_and_cleans_the_result) {
    auto j = stt("stt-ok", "names: Astrala");
    j.language = "de";
    auto t = E::run_whisper(j);
    REQUIRE(t.has_value());
    CHECK_EQ(t->language, "de");
    CHECK(t->text.starts_with("Hello there."));
    CHECK_EQ(t->segments.size(), 2u);   // the non-text entries are skipped
    CHECK_EQ(t->segments[0]["end"].double_or(0), 1.5);
    CHECK_EQ(t->segments[1]["end"].double_or(-1), 0.0);   // a negative offset is not passed on
    CHECK(job_folders_gone(j.data, "whisper"));
}

TEST(whisper_failures_hostile_output_and_bad_input) {
    auto code = [](std::string_view name, std::string prompt) {
        auto r = E::run_whisper(stt(name, std::move(prompt)));
        return r ? std::string("ok") : std::format("{} {}", r.error().status, r.error().code);
    };
    CHECK_EQ(code("w-fail", "fail"), "500 engine");
    CHECK_EQ(code("w-none", "nooutput"), "500 engine");
    CHECK_EQ(code("w-link", "symlink"), "500 engine");
    CHECK_EQ(code("w-json", "notwav"), "500 engine");
    CHECK_EQ(code("w-huge", "huge"), "500 engine");
    CHECK_EQ(code("w-spam", "spam"), "ok");
    auto bad_lang = stt("w-lang", "");
    bad_lang.language = "../x";
    CHECK_EQ(E::run_whisper(bad_lang).error().status, 400);
    // The model must be GGML / GGUF data: a pickle under a ggml name and a .pt file are refused before any run.
    auto pk = stt("w-pickle", "");
    write_file(pk.model, std::string("\x80\x04\x95", 3));
    CHECK_EQ(E::run_whisper(pk).error().status, 422);
    auto pt = stt("w-pt", "");
    pt.model = pt.data / "models" / "model.pt";
    write_file(pt.model, "x");
    CHECK_EQ(E::run_whisper(pt).error().status, 422);
    auto missing = stt("w-missing", "");
    missing.binary = stdfs::path("/nonexistent/whisper-cli");
    CHECK_EQ(E::run_whisper(missing).error().status, 503);
}

TEST(whisper_cancel_kills_the_child) {
    auto j = stt("w-cancel", "hang");
    std::stop_source ss;
    std::jthread canceller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        ss.request_stop();
    });
    auto r = E::run_whisper(j, ss.get_token());
    REQUIRE(!r);
    CHECK_EQ(r.error().code, "cancelled");
    auto t = stt("w-timeout", "hang");
    t.limit = std::chrono::milliseconds(600);
    CHECK_EQ(E::run_whisper(t).error().code, "timeout");
}

TEST(progress_lines) {
    using P = std::optional<std::pair<std::int64_t, std::int64_t>>;
    CHECK(E::parse_progress("[DiT] Step 3/8 t=0.512") == P(std::pair<std::int64_t, std::int64_t>{3, 8}));
    CHECK(E::parse_progress("step 2 / 10") == P(std::pair<std::int64_t, std::int64_t>{2, 10}));
    CHECK(E::parse_progress("whisper_print_progress_callback: progress =  40%") == P(std::pair<std::int64_t, std::int64_t>{40, 100}));
    CHECK(!E::parse_progress("[Load] DiT: 24 layers, H=2048, Nh=16/16, D=128"));
    CHECK(!E::parse_progress("Step 9/8"));
    CHECK(!E::parse_progress("Step 1/0"));
    CHECK(!E::parse_progress("Step 1/99999999999999999999"));
    CHECK(!E::parse_progress("progress = 400%"));
    CHECK(!E::parse_progress(""));
}

TEST(whisper_json_parser_survives_mutation) {
    const std::string seed =
        R"({"result":{"language":"en"},"transcription":[{"offsets":{"from":0,"to":1500},"text":" Hello"},{"offsets":{"from":1500,"to":3000},"text":" world"}]})";
    std::mt19937 rng(1210);
    const std::string alphabet = "{}[]\":,-.0123456789eE+ntrufals\\x\x00\xff\xc3";
    int ok = 0;
    for (int i = 0; i < 5000; ++i) {
        std::string s = seed;
        const int edits = 1 + static_cast<int>(rng() % 5);
        for (int k = 0; k < edits && !s.empty(); ++k) {
            const std::size_t pos = rng() % s.size();
            switch (rng() % 3) {
                case 0: s[pos] = alphabet[rng() % alphabet.size()]; break;
                case 1: s.erase(pos, 1); break;
                default: s.insert(pos, 1, alphabet[rng() % alphabet.size()]); break;
            }
        }
        auto r = E::parse_whisper_json(s);
        if (r) {
            ++ok;
            CHECK(r->text.size() <= E::kMaxTranscriptBytes);
        } else {
            CHECK_EQ(r.error().status, 500);
        }
    }
    CHECK(ok > 100);
    // every truncation of the seed
    for (std::size_t n = 0; n < seed.size(); ++n) (void)E::parse_whisper_json(seed.substr(0, n));
    // deep nesting and an oversized input
    CHECK(!E::parse_whisper_json(std::string(10000, '[') + std::string(10000, ']')));
    CHECK(!E::parse_whisper_json(std::string(E::kMaxTranscriptJson + 1, ' ')));
}

TEST(music_models_ready_only_with_every_file_and_no_pickle) {
    // main.cpp puts the four ACE-Step files in the scratch hub: the model is ready.
    Harness h;
    REQUIRE(h.app->ok());
    Json st = h.get("alice", "/api/audiogen/status").json();
    REQUIRE(st["models"].size() == 1u);
    CHECK(st["models"][0]["ready"].truthy());
    // A pickle dropped into the snapshot makes it unsafe (not ready, with the reason).
    const Json all = h.state()->audio->models();
    const stdfs::path snap = all[0]["_path"].str();
    write_file(snap / "extra.pt", "x");
    const Json after = h.state()->audio->models();
    CHECK(!after[0]["ready"].truthy());
    CHECK(after[0]["unsafe"].str().contains("pickle"));
    std::error_code ec;
    stdfs::remove(snap / "extra.pt", ec);
    // A missing file: not ready either.
    stdfs::rename(snap / "vae-BF16.gguf", snap / "vae.moved", ec);
    CHECK(!h.state()->audio->models()[0]["ready"].truthy());
    stdfs::rename(snap / "vae.moved", snap / "vae-BF16.gguf", ec);
    CHECK(h.state()->audio->models()[0]["ready"].truthy());
}
