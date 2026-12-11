// C++ port of FAKE_CLI in tests/unit/test_imagegen.py (the fake stable-diffusion.cpp `sd-cli`; I5 conformance ports,
// never shipped). Prints sd.cpp-like progress, writes `-b` PNGs of (W/16 x H/16) to the `-o` pattern with the command
// line in a tEXt chunk, and a "pid" file next to them. A prompt with "hang" sleeps 0.5 s per step; "fail" exits 3.
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "i5_util.hpp"

namespace {

std::vector<std::string> a;

std::string opt(std::string_view k, std::string d = {}) {
    for (std::size_t i = 0; i + 1 < a.size(); ++i)
        if (a[i] == k) return a[i + 1];
    return d;
}

std::string png_with_args(int w, int h) {
    std::string raw;
    for (int y = 0; y < h; ++y) {
        raw.push_back('\0');
        for (int x = 0; x < w; ++x) raw += "\x10\x20\x30";
    }
    auto chunk = [](std::string& s, std::string_view type, std::string_view data) {
        i5::be32(s, static_cast<std::uint32_t>(data.size()));
        std::string td(type);
        td.append(data);
        s += td;
        i5::be32(s, i5::crc32(td));
    };
    astrala::Json args = astrala::Json::array();
    for (const auto& x : a) args.push_back(astrala::Json(x));
    std::string s("\x89PNG\r\n\x1a\n", 8);
    std::string ihdr;
    i5::be32(ihdr, static_cast<std::uint32_t>(w));
    i5::be32(ihdr, static_cast<std::uint32_t>(h));
    ihdr.append(std::string("\x08\x02\x00\x00\x00", 5));
    chunk(s, "IHDR", ihdr);
    chunk(s, "tEXt", std::string("sdargs") + '\0' + astrala::python_json_dumps(args));   // the command line, for tests
    chunk(s, "IDAT", i5::zlib_stored(raw));
    chunk(s, "IEND", "");
    return s;
}

}   // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) a.emplace_back(argv[i]);
    if (const char* e = std::getenv("SECRET_FOR_TEST"); e && *e) std::cout << "leaked env\n" << std::flush;
    const int steps = std::stoi(opt("--steps", "4"));
    const std::string out = opt("-o");
    const int n = std::stoi(opt("-b", "1"));
    const int w = std::stoi(opt("-W")), h = std::stoi(opt("-H"));
    std::ofstream(std::filesystem::path(out).parent_path() / "pid") << ::getpid();
    std::cout << std::format("loading model from '{}'\n", opt("--diffusion-model")) << std::flush;
    std::cout << "get_learned_condition completed\n" << std::flush;
    std::cout << std::format("sampling started: method=euler, steps={}\n", steps) << std::flush;
    std::cout << "\r  |#####   | 17/265 - 347.41MB/s\x1b[K\r  |########| 265/265 - 1.39GB/s\x1b[K\n" << std::flush;
    const std::string prompt = opt("-p");
    const char* fd = std::getenv("FAKE_DELAY");
    const double shown = fd ? std::atof(fd) : 0.01;
    const std::string fake_delay = opt("--fake-delay", "0");
    double delay = fake_delay.empty() ? 0 : std::atof(fake_delay.c_str());
    if (delay == 0) delay = 0.02;
    if (prompt.find("hang") != std::string::npos) delay = 0.5;
    for (int i = 1; i <= steps; ++i) {
        std::cout << std::format("\r  |=====>     | {}/{} - {:.2f}s/it", i, steps, shown) << std::flush;
        std::this_thread::sleep_for(std::chrono::duration<double>(delay));
    }
    std::cout << "\ndecode_first_stage completed\n" << std::flush;
    if (prompt.find("fail") != std::string::npos) {
        std::cout << "error: out of memory\n" << std::flush;
        return 3;
    }
    for (int i = 0; i < n; ++i) {
        // out % i: the pattern holds one %d
        std::string name = out;
        if (auto p = name.find('%'); p != std::string::npos) {   // %d or %0Nd
            auto q = p + 1;
            std::size_t width = 0;
            while (q < name.size() && name[q] >= '0' && name[q] <= '9') width = width * 10 + static_cast<std::size_t>(name[q++] - '0');
            if (q < name.size() && name[q] == 'd') {
                std::string num = std::to_string(i);
                if (num.size() < width) num.insert(0, width - num.size(), '0');
                name.replace(p, q + 1 - p, num);
            }
        }
        std::ofstream(name, std::ios::binary) << png_with_args(w / 16, h / 16);
    }
    return 0;
}
