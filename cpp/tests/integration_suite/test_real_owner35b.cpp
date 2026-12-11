// The owner's own preset, exactly: Qwen4-35B-A3B Heretic Q4_K_M with ctx-size 131072, its mmproj, MTP speculative
// decoding (spec-type draft-mtp, the mtp file, n-max 2, p-min 0.75), ubatch-size 2048 and the DenseOnly LoRA at 1.5
// (copied read-only from the owner's LoRA folder into scratch). It must load with the memory fit, keep at least 1 GiB of
// the Mac available while loading and chatting (sampled every 250 ms), and answer, text and image.
// Slow: ASTRALA_REAL_SKIP_SLOW=1 skips it. Skips when the Mac already has under 2 GiB available or the weights clearly
// cannot fit. Skips unless ASTRALA_REAL_MODEL=1 (cpp/tests/run_real_models.sh).
#include <csignal>

#include "rm_util.hpp"
#if ASTRALA_WINDOWS
#include "astrala/proc/process.hpp"   // SIGKILL
#include "astrala/proc/sandbox.hpp"   // signal_sandboxed (no kill() on Windows)
#endif

using namespace rm;

namespace {

const std::string M = "llamacpp::qwen4-35b";

std::string ps_command(int pid) {
    auto r = run_command({"/bin/ps", "-ww", "-o", "command=", "-p", std::to_string(pid)}, environ_pairs());
    return trim(r.output);
}
std::string arg_after(const std::string& cmd, std::string_view flag) {
    const std::string f = " " + std::string(flag) + " ";
    const auto at = cmd.find(f);
    if (at == std::string::npos) return {};
    const auto b = at + f.size();
    return cmd.substr(b, cmd.find(' ', b) - b);
}

// a 64x64 PNG, green with a white stripe, stored (zlib level 0) so no compressor is needed
std::string tiny_png() {
    auto crc = [](std::string_view d) {
        std::uint32_t c = 0xFFFFFFFFu;
        for (const char sc : d) {
            const auto ch = static_cast<unsigned char>(sc); {
            c ^= ch;
            for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
        }
        return c ^ 0xFFFFFFFFu;
    };
    auto be = [](std::string& s, std::uint32_t v) {
        for (int i = 3; i >= 0; --i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    };
    auto chunk = [&](std::string& out, std::string_view type, const std::string& data) {
        be(out, static_cast<std::uint32_t>(data.size()));
        std::string td = std::string(type) + data;
        out += td;
        be(out, crc(td));
    };
    const int W = 64, H = 64;
    std::string raw;
    for (int y = 0; y < H; ++y) {
        raw.push_back('\0');
        for (int x = 0; x < W; ++x) {
            const bool stripe = y >= 28 && y < 36;
            raw.push_back(static_cast<char>(stripe ? 255 : 0));
            raw.push_back(static_cast<char>(stripe ? 255 : 200));
            raw.push_back(static_cast<char>(stripe ? 255 : 0));
        }
    }
    std::string z = "\x78\x01";
    z.push_back('\x01');
    const auto len = static_cast<std::uint16_t>(raw.size());
    z.push_back(static_cast<char>(len & 0xFF));
    z.push_back(static_cast<char>(len >> 8));
    z.push_back(static_cast<char>(~len & 0xFF));
    z.push_back(static_cast<char>((~len >> 8) & 0xFF));
    z += raw;
    std::uint32_t a = 1, b = 0;
    for (const char sc : raw) {
        const auto ch = static_cast<unsigned char>(sc);
        a = (a + ch) % 65521;
        b = (b + a) % 65521;
    }
    be(z, (b << 16) | a);
    std::string png("\x89PNG\r\n\x1a\n", 8), ihdr;
    be(ihdr, W);
    be(ihdr, H);
    ihdr += std::string("\x08\x02\x00\x00\x00", 5);
    chunk(png, "IHDR", ihdr);
    chunk(png, "IDAT", z);
    chunk(png, "IEND", "");
    return png;
}

}   // namespace

TEST(test_real_owner35b_preset_loads_fits_and_answers) {
    require_real();
    require_not_slow("Qwen4-35B-A3B owner preset");
    require_engine();
    const auto& g = gguf();
    if (g.q35.empty() || g.q35_mmproj.empty() || g.q35_mtp.empty()) skip("Qwen4-35B-A3B Heretic files are not all in the Hugging Face cache");
    const stdfs::path lora_src = stdfs::path(std::getenv("HOME") ? std::getenv("HOME") : "") / "Library" / "Application Support" / "Astrala" / "lora" / "Qwen4-35B-A3B-Heretic-V2-DenseOnly.gguf";
    if (!stdfs::exists(lora_src)) skip("the owner's DenseOnly LoRA is not present");
    const std::uint64_t weights = file_size_or0(g.q35) + file_size_or0(g.q35_mmproj) + file_size_or0(g.q35_mtp);
    const std::uint64_t before = available_bytes();
    metric("available_before_gb", gb(before));
    if (before < 2 * kGiB) skip(std::format("the Mac has only {:.1f} GB available before the load (other apps)", gb(before)));
    require_memory(weights, "Qwen4-35B-A3B Q4_K_M + mmproj + MTP");

    // scratch site with the preset; the LoRA is a copy (read only from the owner's folder)
    RealSite site = make_site("real-owner35b", "", Json::object());
    const auto lora = site.work / "Qwen4-35B-A3B-Heretic-V2-DenseOnly.gguf";
    stdfs::create_directories(site.work);
    stdfs::copy_file(lora_src, lora, stdfs::copy_options::overwrite_existing);
    write_file(site.data / "models.ini",
               "[*]\nfit-target = 1024\n\n" + section("qwen4-35b", {{"model", g.q35},
                                                                     {"mmproj", g.q35_mmproj},
                                                                     {"ctx-size", "131072"},
                                                                     {"spec-type", "draft-mtp"},
                                                                     {"spec-draft-model", g.q35_mtp},
                                                                     {"spec-draft-n-max", "2"},
                                                                     {"spec-draft-p-min", "0.75"},
                                                                     {"ubatch-size", "2048"},
                                                                     {"lora-scaled", lora.string() + ":1.5"}}));
    Server srv(site.data, real_options(site));
    srv.start();
    Client c(srv.base(), HttpOptions{.timeout = 1200});
    MemorySampler mem(0.25);
    const double t0 = now_s();
    Json st;
    try {
        st = c.load(M, 1200);
    } catch (const std::exception& e) {
        metric("load_error", std::string(e.what()).substr(0, 600));
        throw;
    }
    metric("load_seconds", now_s() - t0);
    metric("load_status", st.dump().substr(0, 700));
    for (const auto& w : st["warnings"].items()) metric("fit_warning", w.str());
    metric("fit_warning_count", static_cast<double>(st["warnings"].size()));
    if (st["context"].is_number()) metric("context_reported", st["context"].double_or(0));
    if (st["memory_bytes"].is_number()) metric("server_footprint_gb", st["memory_bytes"].double_or(0) / 1e9);
    if (st["pid"].is_number()) {
        const std::string cmd = ps_command(static_cast<int>(st["pid"].int_or(0)));
        metric("llama_ctx_size", arg_after(cmd, "--ctx-size").empty() ? arg_after(cmd, "-c") : arg_after(cmd, "--ctx-size"));
        metric("llama_cache_ram", arg_after(cmd, "--cache-ram"));
        metric("llama_ubatch", arg_after(cmd, "--ubatch-size"));
        metric("llama_cache_type_k", arg_after(cmd, "--cache-type-k"));
        metric("llama_fit", arg_after(cmd, "--fit"));
        CHECK(has(cmd, "draft-mtp") && has(cmd, "lora-scaled") && has(cmd, "mmproj"));
    }
    ASSERT_MSG(st["state"] == Json("ready"), st.dump().substr(0, 1500));

    // Watchdog (protects the owner's Mac, which ran out of memory with this preset): when available memory falls under
    // 12 GiB while this test's llama-server runs, kill that process (a child of this test's own server) at once.
    int llama_pid = 0;
    for (const auto& m : c.get("/api/models/loaded")["loaded"].items())
        if (m["pid"].is_number()) llama_pid = static_cast<int>(m["pid"].int_or(0));
    REQUIRE(llama_pid > 0);
    const double t_ready = now_s();
    std::atomic<double> killed_after{-1};
    std::atomic<std::uint64_t> killed_at{0};
    std::jthread watchdog([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            const auto a = available_bytes();
            if (a > 0 && a < 12 * kGiB) {
#if ASTRALA_WINDOWS
                (void)astrala::proc::signal_sandboxed(llama_pid, SIGKILL);
#else
                (void)::kill(llama_pid, SIGKILL);
#endif
                killed_at = a;
                killed_after = now_s() - t_ready;
                return;
            }
            sleep_s(0.05);
        }
    });
    auto stop_watchdog = [&] {
        watchdog.request_stop();
        if (watchdog.joinable()) watchdog.join();
    };
    auto watchdog_note = [&] {
        return killed_after.load() < 0 ? std::string()
                                       : std::format(" | WATCHDOG: available memory fell to {:.2f} GB {:.1f} s after the load; this test "
                                                     "killed llama-server", gb(killed_at.load()), killed_after.load());
    };

    // on a failure: what the server says about the model, and the memory low point so far
    auto why = [&] {
        metric("memory_min_available_gb", gb(mem.min()));
        if (killed_after.load() >= 0) metric("watchdog", watchdog_note());
        return std::format(" | status: {} | memory min so far {:.2f} GB, now {:.2f} GB", c.get("/api/models/loaded").dump().substr(0, 1500),
                           gb(mem.min()), gb(available_bytes())) + watchdog_note();
    };
    if (const char* settle = std::getenv("ASTRALA_REAL_35B_SETTLE")) {   // diagnostics: idle after the load
        for (int i = 0; i < std::atoi(settle) * 4; ++i) {
            sleep_s(0.25);
            if (i % 4 == 0) metric("idle_available_gb", gb(available_bytes()));
        }
    }
    // text: a short answer, then a longer one for a stable tok/s
    auto r = c.chat(user_msg("What is the capital of France? One word."),
                    chat_body(M, obj({{"max_tokens", Json(400)}}), obj({{"session_id", Json("o35-1")}})));
    ASSERT_MSG(r.errors.empty() && has(lower(r.text), "paris"), r.text + " " + join(r.errors) + why());
    r = c.chat(user_msg("Write about 200 words on why the sky is blue."),
               chat_body(M, obj({{"max_tokens", Json(400)}}), obj({{"session_id", Json("o35-2")}})));
    ASSERT_MSG(r.errors.empty() && r.text.size() > 300, r.text + " " + join(r.errors) + why());
    const Json stats = last_stats(r);
    metric("tok_per_s", stats["tps"].double_or(0));
    metric("output_tokens", stats["output_tokens"].double_or(0));
    // image through the mmproj
    Json msg = arr({obj({{"role", "user"}, {"content", "What colour is the background of this image? One word."},
                         {"images", arr({Json("data:image/png;base64," + b64(tiny_png()))})}})});
    r = c.chat(msg, chat_body(M, obj({{"max_tokens", Json(400)}}), obj({{"session_id", Json("o35-3")}})));
    metric("vision_answer", trim(r.text).substr(0, 80));
    CHECK(r.errors.empty() && has(lower(r.text), "green"));

    const std::uint64_t low = mem.min();
    metric("memory_min_available_gb", gb(low));
    metric("memory_samples", static_cast<double>(mem.samples()));
    stop_watchdog();
    if (killed_after.load() >= 0) metric("watchdog", watchdog_note());
    unload_all(c);
    srv.stop();
    std::error_code ec;
    stdfs::remove(lora, ec);
    ASSERT_MSG(low >= kGiB, std::format("available memory fell to {:.2f} GB during the load/chat", gb(low)));
}

KIT_MAIN
