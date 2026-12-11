// Model families stable-diffusion.cpp runs (image and video), model recognition for the hub, and the library ->
// runnable models resolution (companion files, defaults, pinned bundles).
// Python reference: astrala/imagegen.py (FAMILIES, KNOWN_UNCONFIGURED, NOT_DENOISER, OTHER_KINDS, family_for, is_turbo,
// named_steps, denoisers, classify_image, local_models, defaults_for, bundle_status, bundle_families,
// local_rerankers), astrala/videogen.py (FAMILIES, RECOGNISED, COMPONENT, family_for, denoisers, classify_video,
// local_models, converted_dir, bundle_status).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"

namespace astrala::feat_imagegen {

struct Part {
    std::string key, flag, label;
    std::vector<std::string> patterns;
    bool required = true;
};
struct BundleFile {
    std::string repo, revision, path;
    std::int64_t size = 0;
    std::string role;
};
struct LoraVariant {
    std::string id, label;
    std::vector<std::string> patterns;
    Json defaults;
};
struct ImageFamily {
    std::string id, label, match;
    bool edit = false;
    std::string edit_mode;               // "ref" | "img2img"
    bool edit_only = false, tested = false;
    std::string model_flag = "--diffusion-model";
    std::vector<Part> parts;
    std::vector<std::string> llm_9b;
    Json defaults = Json::object();
    Json turbo;                          // null or {"steps", "cfg", "sigmas", "fixed_steps", ...}
    std::vector<LoraVariant> lora_variants;
    std::vector<std::string> sizes;
    std::vector<BundleFile> bundle;
};
struct VideoFamily {
    std::string id, label, match;
    bool i2v = false, tested = false, audio = false;
    std::vector<std::string> vae, audio_vae, t5;
    std::vector<std::string> clip_vision;    // Wan 2.1 I2V 14B: --clip_vision (required when not empty)
    bool high_noise = false;                 // Wan 2.2 A14B: a LowNoise denoiser paired with its HighNoise file
    bool offload = false;                    // --offload-to-cpu (14B models, LTX)
    std::string te_flag;
    std::int64_t frame_step = 4;
    std::string negative;                // "" = the Wan negative prompt
    Json defaults = Json::object();
    std::vector<std::string> sizes;
    std::vector<BundleFile> bundle;
};

// videogen.NEGATIVE_WAN
[[nodiscard]] std::string_view negative_wan() noexcept;

[[nodiscard]] const std::vector<ImageFamily>& image_families();
[[nodiscard]] const std::vector<VideoFamily>& video_families();
// imagegen.family_for (id first, then the match patterns in order)
[[nodiscard]] const ImageFamily* image_family_for(std::string_view text);
// videogen.family_for
[[nodiscard]] const VideoFamily* video_family_for(std::string_view text);
[[nodiscard]] const VideoFamily* video_family_by_id(std::string_view id);
[[nodiscard]] bool is_turbo(std::string_view text);
[[nodiscard]] std::optional<std::int64_t> named_steps(std::string_view text);
[[nodiscard]] Json defaults_for(const ImageFamily& fam, bool turbo);
[[nodiscard]] std::vector<std::string> image_denoisers(const std::vector<std::string>& files, std::string_view repo = {});
[[nodiscard]] std::vector<std::string> video_denoisers(const std::vector<std::string>& files);

// classify_image (with classify_video as the first KIND_HOOK, as the server installs it): null = not ours.
[[nodiscard]] Json classify_image(const std::vector<std::string>& files, const Json& config, const std::vector<std::string>& tags,
                                  const std::optional<std::string>& library, const std::optional<std::string>& pipeline,
                                  std::string_view repo);
[[nodiscard]] Json classify_video(const std::vector<std::string>& files, const std::vector<std::string>& tags,
                                  const std::optional<std::string>& pipeline, std::string_view repo);

// _snapshot_files: every file or symlink below the snapshot, relative POSIX paths, sorted.
[[nodiscard]] std::vector<std::string> snapshot_files(const std::string& snapshot);
// imagegen.local_models over library items [{"repo","snapshot","task","type"}]: entries with server paths.
[[nodiscard]] Json image_local_models(const Json& library_items);
// videogen.local_models; `converted` is <HF cache parent>/astrala-converted (searched for companions first).
[[nodiscard]] Json video_local_models(const Json& library_items, const std::string& converted);
// The picker data: the entries without server paths.
[[nodiscard]] Json strip_keys(const Json& models, std::initializer_list<std::string_view> hide);
[[nodiscard]] Json image_bundle_status(const Json& library_items, std::string_view family = {});
[[nodiscard]] Json image_bundle_families();
[[nodiscard]] Json video_bundle_status(const Json& library_items);
// imagegen.local_rerankers
[[nodiscard]] Json local_rerankers(const Json& library_items);

}   // namespace astrala::feat_imagegen
