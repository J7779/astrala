// A stand-in for stable-diffusion.cpp's sd-cli (never the real engine). What it does is chosen by words in the
// prompt (-p), so the tests drive it through the normal request path:
//   (default)   progress lines, then -b PNG files at the -o pattern (or a WebM / AVI for -M vid_gen)
//   hang        prints a line, then ignores SIGTERM and sleeps (time limit / cancel: the group must be SIGKILLed)
//   grandchild  forks a child that leaves the process group (setsid) and sleeps, prints "grandchild <pid>", then hangs (descendants must die too)
//   crash       prints an engine error line naming a host path and exits 3
//   garbage     writes out_00.png that is not an image
//   symlink     makes out_00.png a link to a file outside the job folder
//   escape      tries to write outside its job folder (../escape-<pid> and $ESCAPE_DIR) and reports the result
//   network     tries to connect to 127.0.0.1:19461 and reports the result
//   flood       prints 4 MB of output, including one 1 MB line without a newline break
//   noimage     exits 0 and writes nothing
#if ASTRALA_WINDOWS
#include <process.h>

#include <chrono>
#include <filesystem>
#include <thread>

#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include "http/tsock.hpp"   // Winsock on Windows (with windows.h); the POSIX calls themselves elsewhere

#include <array>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace {
std::uint32_t crc32(std::string_view d) {
    std::uint32_t c = 0xffffffffU;
    for (char ch : d) {
        c ^= static_cast<unsigned char>(ch);
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320U & (0U - (c & 1U)));
    }
    return c ^ 0xffffffffU;
}
std::string be32(std::uint32_t v) {
    return {static_cast<char>(v >> 24), static_cast<char>((v >> 16) & 0xff), static_cast<char>((v >> 8) & 0xff), static_cast<char>(v & 0xff)};
}
std::string chunk(std::string_view type, std::string_view data) {
    std::string body = std::string(type) + std::string(data);
    return be32(static_cast<std::uint32_t>(data.size())) + body + be32(crc32(body));
}
// A valid w x h grey PNG (stored deflate blocks).
std::string png(std::uint32_t w, std::uint32_t h, unsigned char grey) {
    std::string raw;
    for (std::uint32_t y = 0; y < h; ++y) {
        raw.push_back('\0');
        raw.append(w, static_cast<char>(grey));
    }
    std::string z = "\x78\x01";
    std::uint32_t a = 1, b = 0;
    for (char ch : raw) {
        a = (a + static_cast<unsigned char>(ch)) % 65521;
        b = (b + a) % 65521;
    }
    for (std::size_t off = 0; off < raw.size() || off == 0; off += 65535) {
        const std::size_t n = std::min<std::size_t>(65535, raw.size() - off);
        const bool last = off + n >= raw.size();
        z.push_back(last ? '\x01' : '\x00');
        z.push_back(static_cast<char>(n & 0xff));
        z.push_back(static_cast<char>(n >> 8));
        z.push_back(static_cast<char>(~n & 0xff));
        z.push_back(static_cast<char>((~n >> 8) & 0xff));
        z.append(raw, off, n);
        if (last) break;
    }
    z += be32((b << 16) | a);
    std::string ihdr = be32(w) + be32(h) + std::string("\x08\x00\x00\x00\x00", 5);
    return std::string("\x89PNG\r\n\x1a\n", 8) + chunk("IHDR", ihdr) + chunk("IDAT", z) + chunk("IEND", "");
}
std::string bytes_be(std::uint64_t v, std::size_t n) {
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) s[n - 1 - i] = static_cast<char>((v >> (8 * i)) & 0xff);
    return s;
}
std::string ebml(std::uint32_t id, std::string_view data) {
    std::size_t n = 1;
    while (n < 4 && (id >> (8 * n)) != 0) ++n;
    return bytes_be(id, n) + std::string("\x01", 1) + bytes_be(data.size(), 7) + std::string(data);
}
// A WebM with `frames` VP8 key frames (enough structure for webm_info and the poster).
std::string webm(std::uint32_t w, std::uint32_t h, int frames) {
    std::string vp8 = std::string("\x10\x02\x00\x9d\x01\x2a", 6) + std::string(1, static_cast<char>(w & 0xff)) +
                      std::string(1, static_cast<char>(w >> 8)) + std::string(1, static_cast<char>(h & 0xff)) +
                      std::string(1, static_cast<char>(h >> 8)) + std::string(32, '\0');
    std::string track = ebml(0xAE, ebml(0xD7, "\x01") + ebml(0x83, "\x01") + ebml(0x86, "V_VP8") +
                                       ebml(0xE0, ebml(0xB0, bytes_be(w, 2)) + ebml(0xBA, bytes_be(h, 2))));
    std::string blocks;
    for (int i = 0; i < frames; ++i)
        blocks += ebml(0xA3, std::string("\x81", 1) + bytes_be(static_cast<std::uint64_t>(i * 40), 2) + std::string("\x80", 1) + vp8);
    std::string head = ebml(0x1A45DFA3, ebml(0x4282, "webm"));
    return head + ebml(0x18538067, ebml(0x1654AE6B, track) + ebml(0x1F43B675, ebml(0xE7, "\x00") + blocks));
}
bool write_file(const std::string& path, std::string_view data) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) return false;
    const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    return std::fclose(f) == 0 && ok;
}
std::string replace_n(std::string pattern, int i) {
    if (auto p = pattern.find("%02d"); p != std::string::npos) {
        char buf[8];
        std::snprintf(buf, sizeof buf, "%02d", i);
        pattern.replace(p, 4, buf);
    }
    return pattern;
}
[[noreturn]] void hang() {
#if ASTRALA_WINDOWS   // no signals to ignore: only TerminateProcess (a job's kill) ends it
    for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
#else
    ::signal(SIGTERM, SIG_IGN);
    for (;;) ::pause();
#endif
}
}   // namespace

int main(int argc, char** argv) {
    std::vector<std::string> a(argv + 1, argv + argc);
    auto opt = [&](std::string_view flag, std::string def = {}) {
        for (std::size_t i = 0; i + 1 < a.size(); ++i)
            if (a[i] == flag) return a[i + 1];
        return def;
    };
    const std::string prompt = opt("-p"), out = opt("-o"), mode = opt("-M", "img_gen");
    const bool video = mode == "vid_gen";
    auto has = [&](std::string_view w) { return prompt.find(w) != std::string::npos; };
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("loading model from '%s'\n", opt(video ? "--diffusion-model" : "--diffusion-model", opt("-m")).c_str());
    if (has("hang")) hang();
    if (has("grandchild")) {
#if ASTRALA_WINDOWS
        // No fork: a second copy of this program that hangs (only the job / descendant walk reaches it).
        std::wstring self(32768, L'\0');
        self.resize(::GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
        std::wstring cmd = L"\"" + self + L"\" -p hang";
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi) != 0) {
            std::printf("grandchild %lu\n", static_cast<unsigned long>(pi.dwProcessId));
            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);
        }
        hang();
#else
        const pid_t p = ::fork();
        if (p == 0) {   // leaves the group: only the descendant walk (kill_tree) reaches it
            (void)::setsid();
            hang();
        }
        std::printf("grandchild %d\n", static_cast<int>(p));
        hang();
#endif
    }
    if (has("crash")) {
        std::printf("[ERROR] model.cpp:123 - error: out of memory while loading /Users/someone/secret/model.gguf\n");
        return 3;
    }
    if (has("flood")) {
        std::string line(1024 * 1024, 'x');
        std::fwrite(line.data(), 1, line.size(), stdout);
        std::printf("\n");
        for (int i = 0; i < 3000; ++i) std::printf("%s\n", std::string(1000, 'y').c_str());
    }
    if (has("escape")) {
        const std::string up = "../escape-" + std::to_string(
#if ASTRALA_WINDOWS
            ::_getpid()
#else
            ::getpid()
#endif
        );
        std::printf("escape-up %s\n", write_file(up, "x") ? "wrote" : "refused");
        if (const char* d = std::getenv("ESCAPE_DIR"))
            std::printf("escape-dir %s\n", write_file(std::string(d) + "/escape", "x") ? "wrote" : "refused");
        std::printf("escape-tmp %s\n", write_file("/tmp/astrala-wp21-escape", "x") ? "wrote" : "refused");
    }
    if (has("network")) {
        const int s = tsock::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(19461);
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const int rc = s >= 0 ? tsock::connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof to) : -1;   // NOLINT
        std::printf("network %s\n", rc == 0 ? "connected" : "refused");
        if (s >= 0) tsock::close(s);
    }
    const int steps = std::atoi(opt("--steps", "4").c_str());
    std::printf("get_learned_condition completed\nsampling started\n");
    for (int i = 1; i <= steps; ++i) std::printf("  |=====>     | %d/%d - 0.10s/it\r", i, steps);
    std::printf("\ndecode_first_stage completed\n");
    if (has("noimage")) return 0;
    if (video) {
        const auto w = static_cast<std::uint32_t>(std::atoi(opt("-W", "832").c_str()));
        const auto h = static_cast<std::uint32_t>(std::atoi(opt("-H", "480").c_str()));
        const int frames = std::atoi(opt("--video-frames", "9").c_str());
        if (out.ends_with(".avi")) {
            std::printf("error: this fake does not write AVI\n");
            return 4;
        }
        return write_file(out, webm(w, h, frames)) ? 0 : 5;
    }
    const int n = std::atoi(opt("-b", "1").c_str());
    for (int i = 0; i < n; ++i) {
        const std::string path = replace_n(out, i);
        if (has("garbage")) {
            write_file(path, "this is not an image at all");
        } else if (has("symlink")) {
#if ASTRALA_WINDOWS
            std::error_code ec;
            std::filesystem::create_symlink("C:/Windows/System32/drivers/etc/hosts", path, ec);
#else
            ::symlink("/etc/hosts", path.c_str());
#endif
        } else {
            write_file(path, png(64, 48, static_cast<unsigned char>(40 * (i + 1))));
        }
    }
    return 0;
}
