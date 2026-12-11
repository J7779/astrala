// C++ port of tests/fake_audiogen_engine.py (I5/I6 conformance ports; never shipped).
// A stand-in for the audiogen worker: same stdin/stdout protocol, no model. Writes a tone WAV.
// Text containing "hang" sleeps (for cancel tests); "explode" reports an error; "silence" writes silence.
// The server starts legacy workers as `<ASTRALA_HELPER_PYTHON> <ASTRALA_AUDIOGEN_WORKER>`: point the first at this
// program; every argument is ignored.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <numbers>
#include <string>
#include <thread>

#include "astrala/base/json.hpp"

using astrala::Json;

namespace {

void emit(const Json& j) { std::cout << astrala::python_json_dumps(j) << '\n' << std::flush; }

void le(std::string& s, std::uint32_t v, int n) {
    for (int i = 0; i < n; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

}   // namespace

int main() {
    std::string in((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
    auto parsed = Json::parse(in);
    if (!parsed || !parsed->is_object()) {
        std::cerr << "json.decoder.JSONDecodeError\n";
        return 1;
    }
    const Json job = *parsed;
    std::string text = job["text"].truthy() ? std::string(job["text"].string_or("")) : std::string(job["caption"].string_or(""));
    emit(Json::object({{"event", "phase"}, {"phase", "loading"}}));
    if (job["ref_audio"].truthy()) {
        if (!std::filesystem::is_regular_file(job["ref_audio"].str())) {
            std::cerr << "AssertionError: reference clip missing\n";
            return 1;
        }
        const bool has_cache = job["cond_cache"].truthy();
        const std::filesystem::path cache = has_cache ? std::filesystem::path(job["cond_cache"].str()) : std::filesystem::path();
        emit(Json::object({{"event", "phase"}, {"phase", "conditioning"}}));
        emit(Json::object({{"event", "cache"}, {"hit", has_cache && std::filesystem::is_regular_file(cache)}}));
        if (has_cache && !std::filesystem::is_regular_file(cache)) std::ofstream(cache, std::ios::binary) << "fake conditioning";
    }
    if (text.find("explode") != std::string::npos) {
        emit(Json::object({{"event", "error"}, {"message", "the fake engine exploded"}}));
        return 1;
    }
    const bool speech = job["kind"] == Json("speech");
    const int rate = speech ? 24000 : 44100;
    double seconds = !speech ? job["duration"].double_or(0) : std::min(8.0, std::max(1.0, static_cast<double>(text.size()) / 14));
    seconds = std::min(seconds, 6.0);
    const int total = 3;
    emit(Json::object({{"event", "phase"}, {"phase", "generating"}}));
    for (int i = 0; i < total; ++i) {
        emit(Json::object({{"event", "progress"}, {"done", i}, {"total", total}}));
        std::this_thread::sleep_for(text.find("hang") != std::string::npos ? std::chrono::milliseconds(30000) : std::chrono::milliseconds(50));
    }
    emit(Json::object({{"event", "progress"}, {"done", total}, {"total", total}}));
    const double amp = text.find("silence") != std::string::npos ? 0 : 0.3;
    const auto n = static_cast<std::uint32_t>(rate * seconds);
    std::string frames;
    frames.reserve(n * 2u);
    for (std::uint32_t i = 0; i < n; ++i) {
        const auto v = static_cast<std::int16_t>(static_cast<int>(amp * 32767 * std::sin(2 * std::numbers::pi * 220 * i / rate)));
        le(frames, static_cast<std::uint16_t>(v), 2);
    }
    std::string wav = "RIFF";
    le(wav, static_cast<std::uint32_t>(36 + frames.size()), 4);
    wav += "WAVEfmt ";
    le(wav, 16, 4);
    le(wav, 1, 2);
    le(wav, 1, 2);
    le(wav, static_cast<std::uint32_t>(rate), 4);
    le(wav, static_cast<std::uint32_t>(rate * 2), 4);
    le(wav, 2, 2);
    le(wav, 16, 2);
    wav += "data";
    le(wav, static_cast<std::uint32_t>(frames.size()), 4);
    wav += frames;
    std::ofstream(job["out"].str(), std::ios::binary) << wav;
    emit(Json::object({{"event", "done"}, {"outputs", Json(Json::Array{job["out"]})}, {"sample_rate", rate}, {"seconds", seconds},
                       {"peak_memory_gb", 0.01}, {"elapsed", 0.2}}));
    return 0;
}
