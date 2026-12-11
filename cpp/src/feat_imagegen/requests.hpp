// Requests (validation exactly as Python), the sd-cli argument vectors per family and mode, and the progress lines.
// Python reference: astrala/imagegen.py (ENGINE_TAG_RE, has_engine_tags, strip_engine_tags, MAX_*, ImageRequest.parse,
// sdcpp_args, PROGRESS_RE, ANSI_RE, _read_progress), astrala/videogen.py (VideoRequest.parse / resolved, sdcpp_args,
// PROGRESS_RE, _read_progress, Job.percent / eta / phase_seconds).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_imagegen {

inline constexpr std::size_t kImageMaxPrompt = 4000;
inline constexpr std::int64_t kImageMaxSide = 2048, kImageMinSide = 256, kImageMaxN = 4;
inline constexpr std::size_t kVideoMaxPrompt = 2000;
inline constexpr std::int64_t kVideoMinSide = 256, kVideoMaxSide = 1280, kVideoMaxPixels = 1280 * 704;
inline constexpr std::int64_t kVideoMaxFrames = 121, kVideoMaxSteps = 60;
inline constexpr std::size_t kVideoMaxUpload = 20u * 1024 * 1024;
inline constexpr std::size_t kTailLines = 40;                    // tail kept from the engine's output
inline constexpr std::size_t kMaxLine = 64 * 1024;               // longest engine line kept (the rest is dropped)

// G2: `<lora:...>` (any case, spaces) in user text.
[[nodiscard]] bool has_engine_tags(std::string_view text);
[[nodiscard]] std::string strip_engine_tags(std::string_view text);

struct ImageRequest {
    std::string prompt, model, negative;
    std::int64_t width = 1024, height = 1024;
    std::optional<std::int64_t> steps;
    std::optional<double> cfg;
    std::int64_t seed = -1;
    std::int64_t n = 1;
    std::optional<std::string> init_image;   // editing: the probed reference picture
    std::optional<double> strength;
    bool size_given = false;
};
// ImageRequest.parse: errors carry Python's texts and statuses (400; 502 for a picture that is not PNG/JPEG/WebP).
[[nodiscard]] Result<ImageRequest> parse_image_request(const Json& body, std::optional<std::string> init_image = std::nullopt);

struct VideoRequest {
    std::string prompt, model, negative;
    std::optional<std::int64_t> width, height, frames, fps, steps;
    std::optional<double> cfg, flow_shift;
    std::int64_t seed = -1;
    std::optional<std::string> init_image;
    std::optional<std::string> source_id;
};
[[nodiscard]] Result<VideoRequest> parse_video_request(const Json& body, std::optional<std::string> init_image = std::nullopt);
// VideoRequest.resolved(model): {"width","height","frames","fps","steps","cfg","flow_shift"}.
[[nodiscard]] Json resolve_video(const VideoRequest& r, const Json& model);

// sd-cli command lines (argv[0] = binary). Every weights file is safety-checked (safetensors / GGUF only, never
// pickle); "unsafe" 422 with modelsafety's text otherwise. `preview` / `ref` empty = none.
[[nodiscard]] Result<std::vector<std::string>> image_args(const std::string& binary, const Json& model, const ImageRequest& req,
                                                          const std::string& out, std::int64_t seed, const std::string& preview,
                                                          const std::string& ref);
[[nodiscard]] Result<std::vector<std::string>> video_args(const std::string& binary, const Json& model, const VideoRequest& req,
                                                          const Json& settings, const std::string& out, std::int64_t seed,
                                                          const std::string& init);

// One output line as Python sees it: ANSI escapes removed, invalid UTF-8 replaced, stripped.
[[nodiscard]] std::string clean_line(std::string_view raw);
// Splits a byte stream on \r and \n (lines longer than kMaxLine are cut; the excess is dropped).
class LineSplitter {
public:
    template <class F>
    void feed(std::string_view chunk, F&& sink) {
        for (char c : chunk) {
            if (c == '\r' || c == '\n') {
                sink(std::string_view(buf_));
                buf_.clear();
                over_ = false;
            } else if (buf_.size() < kMaxLine) {
                buf_.push_back(c);
            } else {
                over_ = true;
            }
        }
    }
    [[nodiscard]] bool truncated() const noexcept { return over_; }

private:
    std::string buf_;
    bool over_ = false;
};

struct ImageProgress {
    std::string phase = "queued";
    std::int64_t step = 0, steps = 0, index = 0, n = 1;
};
// One cleaned non-empty line (imagegen._read_progress).
void image_progress_line(ImageProgress& p, std::string_view line);

struct VideoProgress {
    std::string phase = "queued";
    std::int64_t step = 0, steps = 0, settings_steps = 0;
    std::vector<std::pair<std::string, double>> marks;   // phase -> first time seen
    std::optional<double> first_step_at, sampling_since, sec_per_step;
};
void video_progress_line(VideoProgress& p, std::string_view line, double now);

}   // namespace astrala::feat_imagegen
