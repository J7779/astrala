// astrala-fake-sd-video: tests/fake_sd_video.py as a program — a fake `sd-cli -M vid_gen` that prints progress the
// way stable-diffusion.cpp does and writes a real, playable WebM (VP8 key frames in a minimal Matroska container).
// Prompt words steer it: "fail" exits with an error, "hang" samples slowly (cancel tests). FAKE_VIDEO_DELAY (seconds
// per step) overrides the step time.
// Deliberate difference: the VP8 key frames are fixed 64x36 frames (a rectangle moving over 8 frames, repeated)
// from cpp/tests/kit/fixtures/vp8_frames.bin, made once with Pillow 13.0.0's WebP encoder (the same recipe the
// Python fake runs on every call); the Python fake encodes frames of (W/8)x(H/8). The container is byte-for-byte
// the Python fake's layout.
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef ASTRALA_KIT_FIXTURES
#error "ASTRALA_KIT_FIXTURES must be defined"
#endif

namespace {

std::string el(std::uint32_t id, const std::string& data) {
    std::string o;
    int n = id > 0xffffff ? 4 : id > 0xffff ? 3 : id > 0xff ? 2 : 1;
    for (int i = n - 1; i >= 0; --i) o.push_back(static_cast<char>((id >> (8 * i)) & 0xffu));
    o.push_back('\x01');
    const std::uint64_t len = data.size();
    for (int i = 6; i >= 0; --i) o.push_back(static_cast<char>((len >> (8 * i)) & 0xffu));
    return o + data;
}
std::string uint_(std::uint64_t v) {
    std::string o;
    do {
        o.insert(o.begin(), static_cast<char>(v & 0xffu));
        v >>= 8;
    } while (v != 0);
    return o;
}
std::string be_double(double d) {
    const auto u = std::bit_cast<std::uint64_t>(d);
    std::string o;
    for (int i = 7; i >= 0; --i) o.push_back(static_cast<char>((u >> (8 * i)) & 0xffu));
    return o;
}

std::string webm(const std::vector<std::string>& frames, unsigned w, unsigned h, unsigned fps) {
    const unsigned ms = 1000 / fps;
    const std::string header = el(0x1A45DFA3, el(0x4286, uint_(1)) + el(0x42F7, uint_(1)) + el(0x42F2, uint_(4)) + el(0x42F3, uint_(8)) +
                                                  el(0x4282, "webm") + el(0x4287, uint_(2)) + el(0x4285, uint_(2)));
    const std::string info = el(0x1549A966, el(0x2AD7B1, uint_(1000000)) + el(0x4489, be_double(static_cast<double>(ms * frames.size()))) +
                                                el(0x4D80, "fake") + el(0x5741, "fake"));
    const std::string track = el(0xAE, el(0xD7, uint_(1)) + el(0x73C5, uint_(1)) + el(0x83, uint_(1)) + el(0x86, "V_VP8") +
                                           el(0xE0, el(0xB0, uint_(w)) + el(0xBA, uint_(h))));
    std::string blocks;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto t = static_cast<std::uint16_t>(i * ms);
        std::string b = "\x81";
        b.push_back(static_cast<char>(t >> 8));
        b.push_back(static_cast<char>(t & 0xffu));
        b.push_back('\x80');
        blocks += el(0xA3, b + frames[i]);
    }
    const std::string cluster = el(0x1F43B675, el(0xE7, uint_(0)) + blocks);
    return header + el(0x18538067, info + el(0x1654AE6B, track) + cluster);
}

}   // namespace

int main(int argc, char** argv) {
    // Run as `astrala-engine sd-cli args...` (the single engine program): the tool name in argv[1] is skipped.
    const int first = argc > 1 && std::string_view(argv[1]) == "sd-cli" ? 2 : 1;
    std::vector<std::string> a(argv + first, argv + argc);
    auto opt = [&](std::string_view k, std::string d = {}) -> std::string {
        for (std::size_t i = 0; i + 1 < a.size(); ++i)
            if (a[i] == k) return a[i + 1];
        return d;
    };
    auto has = [&](std::string_view k) { return std::find(a.begin(), a.end(), k) != a.end(); };
    if (opt("-M") != "vid_gen") {
        std::cout << "error: expected -M vid_gen\n" << std::flush;
        return 2;
    }
    const std::string out = opt("-o"), prompt = opt("-p");
    const unsigned n = static_cast<unsigned>(std::max(1, std::atoi(opt("--video-frames", "33").c_str())));
    const unsigned fps = static_cast<unsigned>(std::max(1, std::atoi(opt("--fps", "16").c_str())));
    const int steps = std::atoi(opt("--steps", "20").c_str());
    for (const char* k : {"--diffusion-model", "--vae", "--t5xxl"})
        if (opt(k).empty()) {
            std::cout << "error: " << k << " is required\n" << std::flush;
            return 2;
        }
    if (has("-i") && !std::filesystem::is_regular_file(opt("-i"))) {
        std::cout << "error: init image not found\n" << std::flush;
        return 2;
    }
    std::ofstream(std::filesystem::path(out).parent_path() / "pid") << ::getpid();
    std::cout << "loading diffusion model from '" << opt("--diffusion-model") << "'\n" << std::flush;
    std::cout << "\r  |#####   | 17/265 - 347.41MB/s\x1b[K\r  |########| 265/265 - 1.39GB/s\x1b[K\n";
    std::cout << "get_learned_condition completed, taking 120 ms\n" << std::flush;
    std::cout << "sampling using Euler method\n" << std::flush;
    const char* env = std::getenv("FAKE_VIDEO_DELAY");
    const double delay = env != nullptr && *env != '\0' ? std::atof(env) : (prompt.find("hang") != std::string::npos ? 0.5 : 0.02);
    for (int i = 1; i <= steps; ++i) {
        std::cout << std::format("\r  |=====>     | {}/{} - {:.2f}s/it", i, steps, delay) << std::flush;
        std::this_thread::sleep_for(std::chrono::duration<double>(delay));
    }
    std::cout << "\nsampling completed\n" << std::flush;
    if (prompt.find("fail") != std::string::npos) {
        std::cout << "error: out of memory\n" << std::flush;
        return 3;
    }
    std::cout << "decoding " << ((n - 1) / 4 + 1) << " latents\n" << std::flush;
    std::ifstream fx(std::string(ASTRALA_KIT_FIXTURES) + "/vp8_frames.bin", std::ios::binary);
    std::stringstream ss;
    ss << fx.rdbuf();
    const std::string fix = ss.str();
    if (fix.size() < 10 || fix.substr(0, 4) != "VP8F") {
        std::cout << "error: fixture vp8_frames.bin missing\n" << std::flush;
        return 4;
    }
    auto u16 = [&](std::size_t at) { return static_cast<unsigned>(static_cast<unsigned char>(fix[at])) | (static_cast<unsigned>(static_cast<unsigned char>(fix[at + 1])) << 8); };
    const unsigned fw = u16(4), fh = u16(6), count = u16(8);
    std::vector<std::string> base;
    std::size_t pos = 10;
    for (unsigned i = 0; i < count && pos + 4 <= fix.size(); ++i) {
        const std::size_t len = u16(pos) | (static_cast<std::size_t>(u16(pos + 2)) << 16);
        if (pos + 4 + len > fix.size()) break;
        base.push_back(fix.substr(pos + 4, len));
        pos += 4 + len;
    }
    if (base.empty()) return 4;
    std::vector<std::string> frames;
    for (unsigned i = 0; i < n; ++i) frames.push_back(base[i % base.size()]);
    std::ofstream f(out, std::ios::binary | std::ios::trunc);
    const std::string data = webm(frames, fw, fh, fps);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!f) return 1;
    std::cout << "save result video to '" << out << "'\n" << std::flush;
    return 0;
}
