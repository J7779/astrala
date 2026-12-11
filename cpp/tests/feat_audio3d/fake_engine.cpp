// A fake of the C++ audio engines for the tests (never a model, never the network): it behaves as ace-lm, ace-synth
// or whisper-cli depending on the name it is started as, with the command lines engines.cpp uses. What it does is
// chosen by a word in the request: the caption (ace-*) or the --prompt (whisper-cli):
//   (ace-lm only looks at lm-hang, lm-fail, lm-nooutput, lm-symlink; ace-synth and whisper-cli at the words below)
//   hang      sleep for ten minutes (cancel and time limit)
//   fail      print an engine line and exit 3
//   spam      print a 3 MiB line and 2000 short lines first
//   nooutput  exit 0 without writing the output
//   symlink   write the output as a symbolic link to /etc/hosts
//   hardlink  write the output, then a second hard link to it
//   notwav    write bytes that are not a WAV (ace-synth) / not JSON (whisper-cli)
//   huge      whisper-cli: 200000 segments (over the limit)
//   escape:<path>  try to create <path> (outside the job folder: the sandbox must refuse), then go on normally
#ifndef _WIN32
#include <unistd.h>
#endif

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::string read_all(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_all(const std::string& path, std::string_view data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

void put_le(std::string& s, std::uint32_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xffU));
}

// One second of a 440 Hz-ish square tone, 48 kHz stereo 16-bit.
std::string wav() {
    const std::uint32_t rate = 48000, frames = rate, channels = 2, bytes = frames * channels * 2;
    std::string s = "RIFF";
    put_le(s, 36 + bytes, 4);
    s += "WAVEfmt ";
    put_le(s, 16, 4);
    put_le(s, 1, 2);
    put_le(s, channels, 2);
    put_le(s, rate, 4);
    put_le(s, rate * channels * 2, 4);
    put_le(s, channels * 2, 2);
    put_le(s, 16, 2);
    s += "data";
    put_le(s, bytes, 4);
    for (std::uint32_t i = 0; i < frames; ++i) {
        const std::uint32_t v = (i / 55) % 2 == 0 ? 8000U : static_cast<std::uint32_t>(65536 - 8000);
        put_le(s, v, 2);
        put_le(s, v, 2);
    }
    return s;
}

std::string arg_after(const std::vector<std::string>& a, std::string_view flag) {
    for (std::size_t i = 0; i + 1 < a.size(); ++i)
        if (a[i] == flag) return a[i + 1];
    return {};
}

bool has(std::string_view text, std::string_view word) { return text.find(word) != std::string_view::npos; }

void common_behaviour(std::string_view text) {
    if (const auto at = text.find("escape:"); at != std::string_view::npos) {
        std::string_view p = text.substr(at + 7);
        const auto end = p.find_first_of("\" \n");
        write_all(std::string(p.substr(0, end)), "escaped");
    }
    if (has(text, "spam")) {
        std::string big(3u << 20, 'x');
        std::fwrite(big.data(), 1, big.size(), stdout);
        std::fputc('\n', stdout);
        for (int i = 0; i < 2000; ++i) std::fprintf(stdout, "line %d\n", i);
        std::fflush(stdout);
    }
    if (has(text, "hang")) std::this_thread::sleep_for(std::chrono::minutes(10));
}

// Writes `data` as `path` in the way the request asks (plain, symlink, extra hard link).
void emit(std::string_view text, const std::string& path, std::string_view data) {
    if (has(text, "nooutput")) return;
    if (has(text, "symlink")) {
#ifdef _WIN32
        std::error_code ec;   // needs the symlink privilege or developer mode; without it no output is written
        std::filesystem::create_symlink("C:/Windows/System32/drivers/etc/hosts", path, ec);
#else
        (void)::symlink("/etc/hosts", path.c_str());
#endif
        return;
    }
    write_all(path, data);
    if (has(text, "hardlink")) {
#ifdef _WIN32
        std::error_code ec;
        std::filesystem::create_hard_link(path, path + ".link", ec);
#else
        (void)::link(path.c_str(), (path + ".link").c_str());
#endif
    }
}

int ace_lm(const std::vector<std::string>& a) {
    const std::string req = arg_after(a, "--request");
    const std::string text = read_all(req);
    if (arg_after(a, "--models").empty() || text.empty()) return 2;
    if (has(text, "lm-hang")) std::this_thread::sleep_for(std::chrono::minutes(10));
    std::fprintf(stderr, "[LM] Step 3/10\n");
    if (has(text, "lm-fail")) {
        std::fprintf(stderr, "[Ace-LM] FATAL: the fake failed\n");
        return 3;
    }
    const std::string base = req.substr(0, req.rfind('.'));
    if (has(text, "lm-nooutput")) return 0;
    if (has(text, "lm-symlink")) {
#ifdef _WIN32
        std::error_code ec;
        std::filesystem::create_symlink("C:/Windows/System32/drivers/etc/hosts", base + "0.json", ec);
        return ec ? 1 : 0;
#else
        return ::symlink("/etc/hosts", (base + "0.json").c_str()) == 0 ? 0 : 1;
#endif
    }
    write_all(base + "0.json", text);
    return 0;
}

int ace_synth(const std::vector<std::string>& a) {
    const std::string req = arg_after(a, "--request");
    const std::string text = read_all(req);
    if (arg_after(a, "--models").empty() || text.empty() || !has(text, "\"wav16\"")) return 2;
    common_behaviour(text);
    std::fprintf(stderr, "[DiT] Step 4/8 t=0.5\n");
    if (has(text, "fail")) {
        std::fprintf(stderr, "[Ace-Synth] FATAL: the fake failed\n");
        return 3;
    }
    const std::string base = req.substr(0, req.rfind('.'));
    emit(text, base + "0.wav", has(text, "notwav") ? std::string_view("not a wav at all, just text") : std::string_view(wav()));
    return 0;
}

int whisper(const std::vector<std::string>& a) {
    const std::string prompt = arg_after(a, "--prompt");
    const std::string out = arg_after(a, "-of");
    if (arg_after(a, "-m").empty() || read_all(arg_after(a, "-f")).substr(0, 4) != "RIFF" || out.empty()) return 2;
    common_behaviour(prompt);
    if (has(prompt, "fail")) {
        std::fprintf(stderr, "error: failed to process audio\n");
        return 3;
    }
    std::string json;
    if (has(prompt, "notwav")) {
        json = "{\"transcription\": [ this is not json";
    } else if (has(prompt, "huge")) {
        json = "{\"result\":{\"language\":\"en\"},\"transcription\":[";
        for (int i = 0; i < 200000; ++i) json += std::string(i ? "," : "") + "{\"text\":\"a\"}";
        json += "]}";
    } else {
        json = "{\"result\":{\"language\":\"" + std::string(arg_after(a, "-l") == "auto" ? "en" : arg_after(a, "-l")) +
               "\"},\"transcription\":[{\"timestamps\":{\"from\":\"00:00:00,000\",\"to\":\"00:00:01,500\"},"
               "\"offsets\":{\"from\":0,\"to\":1500},\"text\":\" Hello there.\"},{\"offsets\":{\"from\":1500,\"to\":-7},"
               "\"text\":\" Bad \\u00ff bytes\"},{\"text\":42},\"junk\"]}";
    }
    emit(prompt, out + ".json", json);
    return 0;
}

}   // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> a(argv, argv + argc);
#ifdef _WIN32
    const std::string name = std::filesystem::path(a.empty() ? std::string() : a.front()).stem().string();   // "ace-lm.exe"
#else
    const std::string name = std::filesystem::path(a.empty() ? std::string() : a.front()).filename().string();
#endif
    if (name == "ace-lm") return ace_lm(a);
    if (name == "ace-synth") return ace_synth(a);
    if (name == "whisper-cli") return whisper(a);
    return 64;
}
