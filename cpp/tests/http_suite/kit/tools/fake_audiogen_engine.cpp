// astrala-fake-audiogen-engine: tests/fake_audiogen_engine.py as a program — a stand-in for the audio worker with
// the same stdin/stdout protocol, no model. Reads the job JSON on stdin, prints {"event": ...} lines, writes a tone
// WAV to job["out"]. Text containing "hang" sleeps (cancel tests); "explode" reports an error; "silence" writes
// silence. Arguments are ignored, so it also works where the server still runs "<interpreter> <worker>" (point the
// interpreter variable at this program).
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <numbers>
#include <string>
#include <thread>

#include "astrala/base/json.hpp"

using astrala::Json;

namespace {
constexpr std::size_t kMaxJob = 16u * 1024u * 1024u;

void emit(Json o) { std::cout << astrala::python_json_dumps(o) << "\n" << std::flush; }

bool is_file(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return static_cast<bool>(f);
}

void put_le(std::string& o, std::uint32_t v, int n) {
    for (int i = 0; i < n; ++i) o.push_back(static_cast<char>((v >> (8 * i)) & 0xffu));
}
}   // namespace

int main() {
    std::string raw((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
    if (raw.size() > kMaxJob) return 2;
    auto parsed = Json::parse(raw);
    if (!parsed || !parsed->is_object()) {
        std::fputs("json.decoder.JSONDecodeError: the job is not JSON\n", stderr);
        return 1;
    }
    const Json& job = *parsed;
    const std::string text = job["text"].truthy() ? job["text"].str() : job["caption"].truthy() ? job["caption"].str() : "";
    emit(Json::object({{"event", "phase"}, {"phase", "loading"}}));
    if (job["ref_audio"].truthy()) {
        if (!is_file(job["ref_audio"].str())) {
            std::fputs("AssertionError: reference clip missing\n", stderr);
            return 1;
        }
        const std::string cache = job["cond_cache"].truthy() ? job["cond_cache"].str() : "";
        emit(Json::object({{"event", "phase"}, {"phase", "conditioning"}}));
        const bool hit = !cache.empty() && is_file(cache);
        emit(Json::object({{"event", "cache"}, {"hit", hit}}));
        if (!cache.empty() && !hit) std::ofstream(cache, std::ios::binary) << "fake conditioning";
    }
    if (text.find("explode") != std::string::npos) {
        emit(Json::object({{"event", "error"}, {"message", "the fake engine exploded"}}));
        return 1;
    }
    const bool speech = job["kind"].str() == "speech";
    const int rate = speech ? 24000 : 44100;
    double seconds = job["kind"].str() == "music" ? (job["duration"].truthy() ? job["duration"].double_or(0) : 0.0)
                                                  : std::min(8.0, std::max(1.0, static_cast<double>(text.size()) / 14.0));
    seconds = std::min(seconds, 6.0);
    const int total = 3;
    emit(Json::object({{"event", "phase"}, {"phase", "generating"}}));
    for (int i = 0; i < total; ++i) {
        emit(Json::object({{"event", "progress"}, {"done", i}, {"total", total}}));
        std::this_thread::sleep_for(std::chrono::milliseconds(text.find("hang") != std::string::npos ? 30000 : 50));
    }
    emit(Json::object({{"event", "progress"}, {"done", total}, {"total", total}}));
    const double amp = text.find("silence") != std::string::npos ? 0.0 : 0.3;
    const auto n = static_cast<std::uint32_t>(rate * seconds);
    std::string wav = "RIFF";
    put_le(wav, 36 + n * 2, 4);
    wav += "WAVEfmt ";
    put_le(wav, 16, 4);
    put_le(wav, 1, 2);
    put_le(wav, 1, 2);
    put_le(wav, static_cast<std::uint32_t>(rate), 4);
    put_le(wav, static_cast<std::uint32_t>(rate) * 2, 4);
    put_le(wav, 2, 2);
    put_le(wav, 16, 2);
    wav += "data";
    put_le(wav, n * 2, 4);
    for (std::uint32_t i = 0; i < n; ++i) {
        const auto s = static_cast<std::int16_t>(amp * 32767 * std::sin(2 * std::numbers::pi * 220 * i / rate));
        put_le(wav, static_cast<std::uint16_t>(s), 2);
    }
    const std::string out = job["out"].str();
    std::ofstream f(out, std::ios::binary | std::ios::trunc);
    f.write(wav.data(), static_cast<std::streamsize>(wav.size()));
    if (!f) return 1;
    f.close();
    emit(Json::object({{"event", "done"}, {"outputs", Json(Json::Array{Json(out)})}, {"sample_rate", rate}, {"seconds", seconds},
                       {"peak_memory_gb", 0.01}, {"elapsed", 0.2}}));
    return 0;
}
