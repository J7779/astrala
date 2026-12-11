// astrala-fake-sd-cli: the fake sd-cli of tests/unit/test_imagegen.py (FAKE_CLI, also used by
// tests/integration/test_imagegen_server.py) as a program. Point ASTRALA_SDCPP_BIN at it.
// Same output lines, same pid file, same PNGs: (W/16)x(H/16) solid #102030 with a tEXt chunk "sdargs" holding the
// command line as JSON (json.dumps of argv[1:]), so tests can assert on the arguments. `-o` is a printf pattern
// ("img-%d.png", one file per -b). Prompt words: "fail" exits 3 after sampling, "hang" sleeps 0.5 s per step.
// SECRET_FOR_TEST in the environment prints "leaked env" (the server must not pass it). FAKE_DELAY only changes
// the printed s/it; --fake-delay N sets the step time.
// Not in the Python fake, so off by default: FAKE_SD_IGNORE_TERM=1 ignores SIGTERM (kill-escalation tests).
#define ZLIB_CONST
#include <signal.h>
#include <unistd.h>
#include <zlib.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "astrala/base/json.hpp"

namespace {

void be32(std::string& o, std::uint32_t v) {
    for (int i = 3; i >= 0; --i) o.push_back(static_cast<char>((v >> (8 * i)) & 0xffu));
}

std::string chunk(std::string_view type, const std::string& d) {
    std::string c;
    be32(c, static_cast<std::uint32_t>(d.size()));
    const std::string td = std::string(type) + d;
    c += td;
    be32(c, static_cast<std::uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(td.data()), static_cast<uInt>(td.size()))));
    return c;
}

std::string png(std::uint32_t w, std::uint32_t h, const std::string& args_json) {
    std::string raw;
    for (std::uint32_t y = 0; y < h; ++y) {
        raw.push_back('\0');
        for (std::uint32_t x = 0; x < w; ++x) raw += "\x10\x20\x30";
    }
    uLongf len = compressBound(static_cast<uLong>(raw.size()));
    std::string z(len, '\0');
    compress2(reinterpret_cast<Bytef*>(z.data()), &len, reinterpret_cast<const Bytef*>(raw.data()), static_cast<uLong>(raw.size()), Z_DEFAULT_COMPRESSION);
    z.resize(len);
    std::string ihdr;
    be32(ihdr, w);
    be32(ihdr, h);
    ihdr += std::string("\x08\x02\x00\x00\x00", 5);
    return "\x89PNG\r\n\x1a\n" + chunk("IHDR", ihdr) + chunk("tEXt", std::string("sdargs\0", 7) + args_json) + chunk("IDAT", z) + chunk("IEND", "");
}

// Python's `out % i` for the patterns sd-cli gets: %d and %0Nd (and %% for a percent sign).
std::string expand(const std::string& pattern, int i) {
    std::string o;
    for (std::size_t k = 0; k < pattern.size(); ++k) {
        if (pattern[k] != '%' || k + 1 >= pattern.size()) {
            o.push_back(pattern[k]);
            continue;
        }
        if (pattern[k + 1] == '%') {
            o.push_back('%');
            ++k;
            continue;
        }
        std::size_t j = k + 1;
        int width = 0;
        while (j < pattern.size() && std::isdigit(static_cast<unsigned char>(pattern[j]))) width = width * 10 + (pattern[j++] - '0');
        if (j < pattern.size() && pattern[j] == 'd') {
            o += std::format("{:0{}d}", i, width);
            k = j;
        } else {
            o.push_back('%');
        }
    }
    return o;
}

}   // namespace

int main(int argc, char** argv) {
    if (const char* t = std::getenv("FAKE_SD_IGNORE_TERM"); t != nullptr && std::string_view(t) == "1") ::signal(SIGTERM, SIG_IGN);
    const std::vector<std::string> a(argv + 1, argv + argc);
    auto opt = [&](std::string_view k, std::string d = {}) -> std::string {
        for (std::size_t i = 0; i + 1 < a.size(); ++i)
            if (a[i] == k) return a[i + 1];
        return d;
    };
    if (const char* s = std::getenv("SECRET_FOR_TEST"); s != nullptr && *s != '\0') std::cout << "leaked env\n" << std::flush;
    const int steps = std::atoi(opt("--steps", "4").c_str());
    const std::string out = opt("-o"), prompt = opt("-p");
    const int n = std::atoi(opt("-b", "1").c_str());
    const int w = std::atoi(opt("-W").c_str()), h = std::atoi(opt("-H").c_str());
    if (out.empty() || w <= 0 || h <= 0) {
        std::fputs("Traceback (most recent call last):\nTypeError: missing -o / -W / -H\n", stderr);
        return 1;
    }
    std::ofstream(std::filesystem::path(out).parent_path() / "pid") << ::getpid();
    std::cout << "loading model from '" << opt("--diffusion-model") << "'\n" << std::flush;
    std::cout << "get_learned_condition completed\n" << std::flush;
    std::cout << "sampling started: method=euler, steps=" << steps << "\n" << std::flush;
    std::cout << "\r  |#####   | 17/265 - 347.41MB/s\x1b[K\r  |########| 265/265 - 1.39GB/s\x1b[K\n" << std::flush;
    const char* fd = std::getenv("FAKE_DELAY");
    const double shown = fd != nullptr ? std::atof(fd) : 0.01;
    const double fake_delay = std::atof(opt("--fake-delay", "0").c_str());
    const double step = prompt.find("hang") == std::string::npos ? (fake_delay != 0 ? fake_delay : 0.02) : 0.5;
    for (int i = 1; i <= steps; ++i) {
        std::cout << std::format("\r  |=====>     | {}/{} - {:.2f}s/it", i, steps, shown) << std::flush;
        std::this_thread::sleep_for(std::chrono::duration<double>(step));
    }
    std::cout << "\ndecode_first_stage completed\n" << std::flush;
    if (prompt.find("fail") != std::string::npos) {
        std::cout << "error: out of memory\n" << std::flush;
        return 3;
    }
    astrala::Json args = astrala::Json::array();
    for (const auto& s : a) args.push_back(s);
    const std::string args_json = astrala::python_json_dumps(args);
    for (int i = 0; i < n; ++i) {
        const std::string data = png(static_cast<std::uint32_t>(w / 16), static_cast<std::uint32_t>(h / 16), args_json);
        std::ofstream f(expand(out, i), std::ios::binary | std::ios::trunc);
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!f) return 1;
    }
    return 0;
}
