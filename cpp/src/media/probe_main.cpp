// astrala-media-probe: decode untrusted media in a short-lived child so that a crash or hang inside Apple's ImageIO
// or AudioToolbox cannot take the server down. The parent writes the file to stdin and reads the result on stdout.
//
//   astrala-media-probe image-info            -> one JSON line: kind, width, height, frames, alpha, orientation
//   astrala-media-probe image-png [max_side]  -> PNG bytes (first frame, orientation applied, metadata stripped)
//   astrala-media-probe audio-info [MAX_SECONDS]         -> one JSON line: container, codec, rate, channels, seconds
//   astrala-media-probe audio-wav RATE CH [MAX_SECONDS]  -> 16-bit WAV bytes at RATE Hz with CH (1|2) channels
// MAX_SECONDS (a decimal in (0, 86400], default media::kAudioMaxSeconds) is the duration cap, enforced on the header
// and while samples arrive (AudioLimits.max_seconds); anything else there is a usage error (exit 64).
//   astrala-media-probe webm-poster           -> WebP bytes of the first VP8 key frame
//
// Exit status: 0 ok, 2 the input was refused (message on stderr), 64 usage. The parent should also apply a
// wall-clock timeout and kill the child; this program limits its own CPU time (RLIMIT_CPU) and input size, and
// restricts ImageIO to PNG/JPEG/WebP/GIF for its whole process.
#include <astrala/media/audio.hpp>
#include <astrala/media/image.hpp>
#include <astrala/media/webm.hpp>

#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::size_t kMaxInput = 64u * 1024 * 1024;
constexpr unsigned kCpuSeconds = 60;

using astrala::media::Bytes;

#if ASTRALA_WINDOWS
// Windows: the standard handles directly (the C runtime descriptors would translate line endings in text mode).
bool read_stdin(std::vector<std::uint8_t>& out) {
    HANDLE in = ::GetStdHandle(STD_INPUT_HANDLE);
    std::vector<std::uint8_t> buf(1 << 16);
    while (true) {
        DWORD n = 0;
        if (::ReadFile(in, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) == FALSE) {
            return ::GetLastError() == ERROR_BROKEN_PIPE;   // the writer closed its end: end of input
        }
        if (n == 0) return true;
        if (out.size() + n > kMaxInput) return false;
        out.insert(out.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
    }
}

bool write_stdout(std::span<const std::uint8_t> d) {
    HANDLE h = ::GetStdHandle(STD_OUTPUT_HANDLE);
    while (!d.empty()) {
        DWORD n = 0;
        const auto want = static_cast<DWORD>(std::min<std::size_t>(d.size(), 1U << 30));
        if (::WriteFile(h, d.data(), want, &n, nullptr) == FALSE || n == 0) return false;
        d = d.subspan(n);
    }
    return true;
}

// RLIMIT_CPU: this process alone in a job (nested in the host's) with a per-process user-time limit.
void limit_cpu(unsigned seconds) {
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) return;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_TIME;
    li.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart = static_cast<LONGLONG>(seconds) * 10'000'000;
    if (::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li) != FALSE) {
        (void)::AssignProcessToJobObject(job, ::GetCurrentProcess());
    }
}
#else
bool read_stdin(std::vector<std::uint8_t>& out) {
    std::vector<std::uint8_t> buf(1 << 16);
    while (true) {
        const ssize_t n = ::read(STDIN_FILENO, buf.data(), buf.size());
        if (n < 0) return false;
        if (n == 0) return true;
        const auto got = static_cast<std::size_t>(n);
        if (out.size() + got > kMaxInput) return false;
        out.insert(out.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(got));
    }
}

bool write_stdout(std::span<const std::uint8_t> d) {
    while (!d.empty()) {
        const ssize_t n = ::write(STDOUT_FILENO, d.data(), d.size());
        if (n <= 0) return false;
        d = d.subspan(static_cast<std::size_t>(n));
    }
    return true;
}

void limit_cpu(unsigned seconds) {
    const rlimit cpu{seconds, seconds};
    setrlimit(RLIMIT_CPU, &cpu);
}
#endif

bool write_text(std::string_view s) {
    return write_stdout(std::span(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()));   // C API boundary: write(2)
}

int refuse(const astrala::Error& e) {
    std::fputs(std::format("{}: {}\n", e.code, e.message).c_str(), stderr);
    return 2;
}

std::optional<std::uint32_t> number(const char* s) {
    const std::string_view v(s);
    std::uint32_t out = 0;
    const auto r = std::from_chars(v.data(), v.data() + v.size(), out);
    if (r.ec != std::errc{} || r.ptr != v.data() + v.size()) return std::nullopt;
    return out;
}

constexpr double kMaxSecondsArg = 86400;   // the largest MAX_SECONDS accepted

// MAX_SECONDS: the whole argument is a finite decimal in (0, kMaxSecondsArg]; nullopt otherwise.
std::optional<double> seconds_arg(const char* s) {
    const std::string_view v(s);
    double out = 0;
    const auto r = std::from_chars(v.data(), v.data() + v.size(), out);
    if (v.empty() || r.ec != std::errc{} || r.ptr != v.data() + v.size()) return std::nullopt;
    if (!std::isfinite(out) || out <= 0 || out > kMaxSecondsArg) return std::nullopt;
    return out;
}

}   // namespace

int main(int argc, char** argv) {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    if (args.size() < 2) {
        std::fputs("usage: astrala-media-probe image-info|image-png [max]|audio-info [MAX_SECONDS]|audio-wav RATE CH [MAX_SECONDS]|webm-poster\n", stderr);
        return 64;
    }
    limit_cpu(kCpuSeconds);
    if (auto s = astrala::media::restrict_image_decoders_process_wide(); !s) return refuse(s.error());
    std::vector<std::uint8_t> in;
    if (!read_stdin(in)) {
        std::fputs("limit: input too large or unreadable\n", stderr);
        return 2;
    }
    const Bytes data(in);
    const std::string_view mode(args[1]);
    if (mode == "image-info") {
        const auto r = astrala::media::probe_image(data);
        if (!r) return refuse(r.error());
        return write_text(std::format("{{\"kind\":\"{}\",\"width\":{},\"height\":{},\"frames\":{},\"alpha\":{},\"orientation\":{}}}\n",
                                      astrala::media::kind_name(r->kind), r->width, r->height, r->frames, r->has_alpha,
                                      r->orientation)) ? 0 : 1;
    }
    if (mode == "image-png") {
        const auto max = args.size() > 2 ? number(args[2]) : std::optional<std::uint32_t>(0);
        if (!max) return 64;
        const auto img = astrala::media::decode_image(data, {}, *max);
        if (!img) return refuse(img.error());
        const auto png = astrala::media::encode_png(*img);
        if (!png) return refuse(png.error());
        return write_stdout(*png) ? 0 : 1;
    }
    if (mode == "audio-info") {
        if (args.size() > 3) return 64;
        const auto cap = args.size() > 2 ? seconds_arg(args[2]) : std::optional<double>(astrala::media::kAudioMaxSeconds);
        if (!cap) return 64;
        const astrala::media::AudioLimits lim{.max_input_bytes = kMaxInput, .max_seconds = *cap};
        const auto r = astrala::media::probe_audio(data, lim);
        if (!r) return refuse(r.error());
        return write_text(std::format("{{\"container\":\"{}\",\"codec\":\"{}\",\"rate\":{},\"channels\":{},\"seconds\":{:.3f}}}\n",
                                      astrala::media::kind_name(r->container), r->codec, r->sample_rate, r->channels,
                                      r->seconds)) ? 0 : 1;
    }
    if (mode == "audio-wav") {
        const auto rate = args.size() > 3 ? number(args[2]) : std::nullopt;
        const auto ch = args.size() > 3 ? number(args[3]) : std::nullopt;
        if (!rate || !ch || (*ch != 1 && *ch != 2) || args.size() > 5) return 64;
        const auto cap = args.size() > 4 ? seconds_arg(args[4]) : std::optional<double>(astrala::media::kAudioMaxSeconds);
        if (!cap) return 64;
        const astrala::media::AudioLimits lim{.max_input_bytes = kMaxInput, .max_seconds = *cap};
        const auto pcm = astrala::media::decode_audio(data, *rate, static_cast<std::uint16_t>(*ch), lim);
        if (!pcm) return refuse(pcm.error());
        const auto wav = astrala::media::write_wav(*pcm);
        if (!wav) return refuse(wav.error());
        return write_stdout(*wav) ? 0 : 1;
    }
    if (mode == "webm-poster") {
        const auto p = astrala::media::poster_from_webm(data);
        if (!p) {
            std::fputs("unsupported: no VP8 key frame\n", stderr);
            return 2;
        }
        return write_stdout(*p) ? 0 : 1;
    }
    return 64;
}
