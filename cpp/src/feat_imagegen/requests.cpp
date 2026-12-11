// Python matched: astrala/imagegen.py (ENGINE_TAG_RE, has_engine_tags, strip_engine_tags, ImageRequest.parse, sdcpp_args,
// PROGRESS_RE, ANSI_RE, _read_progress), astrala/videogen.py (VideoRequest.parse, VideoRequest.resolved, sdcpp_args,
// PROGRESS_RE, _read_progress), astrala/modelsafety.py (require_safe_file through feat_localmodels).
#include "requests.hpp"

#include <algorithm>
#include <charconv>
#include <map>
#include <mutex>
#include <cmath>
#include <format>

#include "astrala/feat_localmodels/modelsafety.hpp"
#include "astrala/textlib/regex.hpp"
#include "common.hpp"
#include "families.hpp"

namespace astrala::feat_imagegen {

namespace {
const textlib::Regex& rx(std::string_view pattern, unsigned flags = 0) {
    // Fixed patterns of this file only (compiled once; a failure is a programming error caught by the tests).
    static std::mutex mu;
    static std::map<std::pair<std::string, unsigned>, textlib::Regex> cache;
    std::lock_guard lock(mu);
    auto key = std::pair{std::string(pattern), flags};
    auto it = cache.find(key);
    if (it == cache.end()) {
        auto r = textlib::Regex::compile(pattern, {.flags = flags});
        if (!r) r = textlib::Regex::compile("(?!)x");   // never matches
        if (!r) r = textlib::Regex::compile("[^\\s\\S]");
        it = cache.emplace(key, std::move(*r)).first;
    }
    return it->second;
}

constexpr std::string_view kEngineTag = R"(<\s*lora\s*:[^>]*>?)";

Error bad(std::string message, int status = 400) { return Error{"invalid", std::move(message), status}; }

// Python int(x) where the caller already excluded None / "".
std::optional<std::int64_t> to_int(const Json& v) {
    if (v.is_number() && !v.is_int()) {
        const double d = v.double_or(0);
        if (!std::isfinite(d)) return std::nullopt;   // int(inf) raises OverflowError (not caught: 500 in Python)
    }
    return py_int(v);
}

std::optional<std::int64_t> group_int(const textlib::Match& m, std::size_t i) {
    auto g = m.group(i);
    if (!g) return std::nullopt;
    std::int64_t v = 0;
    const auto r = std::from_chars(g->data(), g->data() + g->size(), v);
    if (r.ec != std::errc{} || r.ptr != g->data() + g->size()) return std::nullopt;
    return v;
}

Status safe(const std::string& path, std::string_view what) {
    if (path.empty()) return {};
    return feat_localmodels::require_safe_file(path, what);
}

std::string str_of(const Json& v) { return py_str(v); }
}   // namespace

bool has_engine_tags(std::string_view text) {
    auto m = rx(kEngineTag, textlib::kIgnoreCase).search(text);
    return m && m->has_value();
}

std::string strip_engine_tags(std::string_view text) {
    auto r = rx(kEngineTag, textlib::kIgnoreCase).sub(std::string_view(""), text);
    return strip(r ? *r : std::string());
}

Result<ImageRequest> parse_image_request(const Json& body, std::optional<std::string> init_image) {
    ImageRequest out;
    const Json& p = body["prompt"];
    out.prompt = strip(p.truthy() ? str_of(p) : std::string());
    if (out.prompt.empty()) return std::unexpected(bad("prompt is required."));
    if (char_len(out.prompt) > kImageMaxPrompt)
        return std::unexpected(bad(std::format("prompt is longer than {} characters.", kImageMaxPrompt)));
    const Json& np = body["negative_prompt"].truthy() ? body["negative_prompt"] : body["negative"];
    out.negative = strip(np.truthy() ? str_of(np) : std::string());
    if (char_len(out.negative) > kImageMaxPrompt)
        return std::unexpected(bad(std::format("negative_prompt is longer than {} characters.", kImageMaxPrompt)));
    if (has_engine_tags(out.prompt) || has_engine_tags(out.negative))
        return std::unexpected(bad("Prompts cannot contain <lora:...> tags."));
    Json w = body["width"], h = body["height"];
    const Json& size = body["size"];
    const bool size_set = size.truthy() && !(size.is_string() && size.str() == "auto");
    if (size_set) {
        const std::string s = str_of(size);
        auto m = rx(R"(^(\d{2,4})x(\d{2,4})$)").match(s);
        if (!m || !*m) return std::unexpected(bad("size must look like 1024x1024."));
        w = Json(static_cast<long long>(group_int(**m, 1).value_or(0)));
        h = Json(static_cast<long long>(group_int(**m, 2).value_or(0)));
    }
    const std::string type_msg = "width, height, steps, n and seed must be integers; cfg_scale and strength numbers.";
    auto wi = w.truthy() ? to_int(w) : std::optional<std::int64_t>(1024);
    auto hi = h.truthy() ? to_int(h) : std::optional<std::int64_t>(1024);
    if (!wi || !hi) return std::unexpected(bad(type_msg));
    if (!none_or_empty(body["steps"])) {
        out.steps = to_int(body["steps"]);
        if (!out.steps) return std::unexpected(bad(type_msg));
    }
    const Json& cfgv = body.contains("cfg_scale") ? body["cfg_scale"] : body["guidance"];
    if (!none_or_empty(cfgv)) {
        out.cfg = py_float(cfgv);
        if (!out.cfg) return std::unexpected(bad(type_msg));
    }
    const Json& sv = body["seed"];
    const bool seed_default = none_or_empty(sv) || (sv.is_number() && sv.double_or(0) == -1.0) || (sv.is_bool() && false);
    if (!seed_default) {
        auto s = to_int(sv);
        if (!s) return std::unexpected(bad(type_msg));
        out.seed = *s;
    }
    {
        auto n = body["n"].truthy() ? to_int(body["n"]) : std::optional<std::int64_t>(1);
        if (!n) return std::unexpected(bad(type_msg));
        out.n = *n;
    }
    if (!none_or_empty(body["strength"])) {
        out.strength = py_float(body["strength"]);
        if (!out.strength) return std::unexpected(bad(type_msg));
    }
    if (out.strength && !(*out.strength >= 0.05 && *out.strength <= 1.0))
        return std::unexpected(bad("strength must be between 0.05 and 1."));
    if (!(*wi >= kImageMinSide && *wi <= kImageMaxSide && *hi >= kImageMinSide && *hi <= kImageMaxSide))
        return std::unexpected(bad(std::format("width and height must be between {} and {}.", kImageMinSide, kImageMaxSide)));
    out.width = *wi / 32 * 32;
    out.height = *hi / 32 * 32;
    if (out.steps && !(*out.steps >= 1 && *out.steps <= 100)) return std::unexpected(bad("steps must be between 1 and 100."));
    if (out.cfg && !(*out.cfg >= 0 && *out.cfg <= 30)) return std::unexpected(bad("cfg_scale must be between 0 and 30."));
    if (!(out.seed >= -1 && out.seed < (std::int64_t{1} << 31)))
        return std::unexpected(bad("seed must be between 0 and 2147483647 (or -1 for random)."));
    if (!(out.n >= 1 && out.n <= kImageMaxN)) return std::unexpected(bad(std::format("n must be between 1 and {}.", kImageMaxN)));
    if (init_image) {
        if (auto k = sniff_image(*init_image); !k) return std::unexpected(k.error());
        if (auto big = input_image_too_big(*init_image)) return std::unexpected(bad(*big));
    }
    const Json& mv = body["model"];
    out.model = strip(mv.truthy() ? str_of(mv) : std::string());
    out.init_image = std::move(init_image);
    out.size_given = size_set || body["width"].truthy() || body["height"].truthy();
    return out;
}

Result<VideoRequest> parse_video_request(const Json& body, std::optional<std::string> init_image) {
    VideoRequest out;
    const Json& p = body["prompt"];
    out.prompt = strip(p.truthy() ? str_of(p) : std::string());
    if (out.prompt.empty()) return std::unexpected(bad("prompt is required."));
    if (char_len(out.prompt) > kVideoMaxPrompt)
        return std::unexpected(bad(std::format("prompt is longer than {} characters.", kVideoMaxPrompt)));
    const Json& np = body["negative_prompt"].truthy() ? body["negative_prompt"] : body["negative"];
    out.negative = strip(np.truthy() ? str_of(np) : std::string());
    if (char_len(out.negative) > kVideoMaxPrompt)
        return std::unexpected(bad(std::format("negative_prompt is longer than {} characters.", kVideoMaxPrompt)));
    if (has_engine_tags(out.prompt) || has_engine_tags(out.negative))
        return std::unexpected(bad("Prompts cannot contain <lora:...> tags."));
    Json w = body["width"], h = body["height"];
    if (body["size"].truthy()) {
        const std::string size_text = str_of(body["size"]);   // the match points into it: keep it alive
        auto m = rx(R"(^(\d{3,4})x(\d{3,4})$)").match(size_text);
        if (!m || !*m) return std::unexpected(bad("size must look like 832x480."));
        w = Json(static_cast<long long>(group_int(**m, 1).value_or(0)));
        h = Json(static_cast<long long>(group_int(**m, 2).value_or(0)));
    }
    const std::string type_msg =
        "width, height, frames, fps, steps and seed must be integers; cfg_scale and flow_shift numbers.";
    auto num_int = [&](const Json& v, std::optional<std::int64_t>& dst) -> bool {
        if (none_or_empty(v)) return true;
        dst = to_int(v);
        return dst.has_value();
    };
    if (!num_int(w, out.width) || !num_int(h, out.height)) return std::unexpected(bad(type_msg));
    if (!num_int(body["frames"], out.frames) || !num_int(body["fps"], out.fps) || !num_int(body["steps"], out.steps))
        return std::unexpected(bad(type_msg));
    if (!out.frames && !none_or_empty(body["seconds"])) {
        auto s = py_float(body["seconds"]);
        if (!s) return std::unexpected(bad(type_msg));
        const double x = std::nearbyint(*s * static_cast<double>(out.fps && *out.fps != 0 ? *out.fps : 16));
        if (!std::isfinite(x) || std::fabs(x) > 9e18) return std::unexpected(bad(type_msg));
        out.frames = static_cast<std::int64_t>(x) + 1;
    }
    if (!none_or_empty(body["cfg_scale"])) {
        out.cfg = py_float(body["cfg_scale"]);
        if (!out.cfg) return std::unexpected(bad(type_msg));
    }
    if (!none_or_empty(body["flow_shift"])) {
        out.flow_shift = py_float(body["flow_shift"]);
        if (!out.flow_shift) return std::unexpected(bad(type_msg));
    }
    const Json& sv = body["seed"];
    if (!(none_or_empty(sv) || (sv.is_number() && sv.double_or(0) == -1.0))) {
        auto s = to_int(sv);
        if (!s) return std::unexpected(bad(type_msg));
        out.seed = *s;
    }
    if (out.width.has_value() != out.height.has_value()) return std::unexpected(bad("Give both width and height, or neither."));
    if (out.width) {
        if (!(*out.width >= kVideoMinSide && *out.width <= kVideoMaxSide && *out.height >= kVideoMinSide && *out.height <= kVideoMaxSide))
            return std::unexpected(bad(std::format("width and height must be between {} and {}.", kVideoMinSide, kVideoMaxSide)));
        out.width = *out.width / 32 * 32;
        out.height = *out.height / 32 * 32;
        if (*out.width * *out.height > kVideoMaxPixels)
            return std::unexpected(bad("The largest clip is 1280x704 (720p) or the same number of pixels."));
    }
    if (out.frames && !(*out.frames >= 5 && *out.frames <= kVideoMaxFrames))
        return std::unexpected(bad(std::format("frames must be between 5 and {}.", kVideoMaxFrames)));
    if (out.fps && !(*out.fps >= 4 && *out.fps <= 30)) return std::unexpected(bad("fps must be between 4 and 30."));
    if (out.steps && !(*out.steps >= 1 && *out.steps <= kVideoMaxSteps))
        return std::unexpected(bad(std::format("steps must be between 1 and {}.", kVideoMaxSteps)));
    if (out.cfg && !(*out.cfg >= 0 && *out.cfg <= 20)) return std::unexpected(bad("cfg_scale must be between 0 and 20."));
    if (out.flow_shift && !(*out.flow_shift > 0 && *out.flow_shift <= 20))
        return std::unexpected(bad("flow_shift must be between 0 and 20."));
    if (!(out.seed >= -1 && out.seed < (std::int64_t{1} << 31)))
        return std::unexpected(bad("seed must be between 0 and 2147483647 (or -1 for random)."));
    if (init_image) {
        if (init_image->size() > kVideoMaxUpload) return std::unexpected(bad("The first-frame image is too large (20 MB at most).", 413));
        if (!sniff_image(*init_image)) return std::unexpected(bad("The first frame must be a PNG, JPEG or WebP image."));
        if (auto big = input_image_too_big(*init_image)) return std::unexpected(bad(*big));
    }
    out.model = strip(body["model"].truthy() ? str_of(body["model"]) : std::string());
    out.init_image = std::move(init_image);
    if (body["source_image"].truthy()) out.source_id = str_of(body["source_image"]);
    return out;
}

Json resolve_video(const VideoRequest& r, const Json& model) {
    const Json& d = model["defaults"];
    const bool own = r.width.has_value() && *r.width != 0;
    const std::int64_t w = own ? *r.width : d["width"].int_or(832);
    const std::int64_t h = own ? *r.height : d["height"].int_or(480);
    const std::int64_t step = model.contains("frame_step") ? model["frame_step"].int_or(4) : 4;
    const std::int64_t want = r.frames && *r.frames != 0 ? *r.frames : d["frames"].int_or(33);
    const std::int64_t q = want - 1;
    const std::int64_t floor_div = (q >= 0 ? q / step : -((-q + step - 1) / step));
    const std::int64_t frames = std::max(step + 1, floor_div * step + 1);
    return Json::object({{"width", Json(static_cast<long long>(w))}, {"height", Json(static_cast<long long>(h))},
                         {"frames", Json(static_cast<long long>(frames))},
                         {"fps", r.fps && *r.fps != 0 ? Json(static_cast<long long>(*r.fps)) : d["fps"]},
                         {"steps", r.steps && *r.steps != 0 ? Json(static_cast<long long>(*r.steps)) : d["steps"]},
                         {"cfg", r.cfg ? Json(*r.cfg) : d["cfg"]},
                         {"flow_shift", r.flow_shift ? Json(*r.flow_shift) : d["flow_shift"]}});
}

Result<std::vector<std::string>> image_args(const std::string& binary, const Json& model, const ImageRequest& req,
                                            const std::string& out, std::int64_t seed, const std::string& preview,
                                            const std::string& ref) {
    const ImageFamily* fam = image_family_for(model["family"].str());
    if (fam == nullptr) fam = &image_families().front();
    const Json d = model["defaults"].truthy() ? model["defaults"] : defaults_for(*fam, model["turbo"].bool_or(false));
    const Json steps = d["fixed_steps"].truthy() || !req.steps ? d["steps"] : Json(static_cast<long long>(*req.steps));
    const double cfg = req.cfg ? *req.cfg : d["cfg"].double_or(0);
    Json parts = model["parts"];
    if (!parts.truthy()) {
        parts = Json::object();
        for (auto k : {"vae", "llm"})
            if (model[k].truthy()) parts.set(k, model[k]);
    }
    std::string prompt = strip_engine_tags(req.prompt);   // G2: only the app's own LoRA tag below reaches sd-cli
    const std::string lora = model["lora"].truthy() ? model["lora"].str() : std::string();
    if (!lora.empty()) prompt += std::format(" <lora:{}:1>", path_stem(lora));
    if (auto st = safe(model["path"].str(), "This image model"); !st) return std::unexpected(st.error());
    for (const auto& [k, v] : parts.members())
        if (v.truthy())
            if (auto st = safe(v.str(), "This image model"); !st) return std::unexpected(st.error());
    if (auto st = safe(lora, "This image model"); !st) return std::unexpected(st.error());
    std::vector<std::string> a = {binary, fam->model_flag, model["path"].str()};
    for (const auto& pt : fam->parts) {
        if (pt.key == "llm_vision") continue;
        if (parts[pt.key].truthy()) {
            a.push_back(pt.flag);
            a.push_back(parts[pt.key].str());
        }
    }
    const std::string steps_s = steps.is_int() ? std::to_string(steps.int_or(0)) : py_str(steps);
    a.insert(a.end(), {"-p", prompt, "-W", std::to_string(req.width), "-H", std::to_string(req.height), "--steps", steps_s,
                       "--cfg-scale", fmt_g(cfg), "--sampling-method", std::string(d["sampler"].string_or("euler"))});
    if (d["scheduler"].truthy()) a.insert(a.end(), {"--scheduler", d["scheduler"].str()});
    a.insert(a.end(), {"-s", std::to_string(seed), "-b", std::to_string(req.n), "-o", out, "-v"});
    if (model["turbo"].truthy() && fam->turbo["sigmas"].truthy()) a.insert(a.end(), {"--sigmas", fam->turbo["sigmas"].str()});
    if (d["flow_shift"].truthy()) a.insert(a.end(), {"--flow-shift", fmt_g(d["flow_shift"].double_or(0))});
    if (d["model_args"].truthy()) a.insert(a.end(), {"--model-args", d["model_args"].str()});
    if (!lora.empty()) a.insert(a.end(), {"--lora-model-dir", path_parent(lora)});
    if (!req.negative.empty() && cfg > 1.0) {
        const std::string n = strip_engine_tags(req.negative);
        if (!n.empty()) a.insert(a.end(), {"-n", n});
    }
    if (!ref.empty()) {
        const std::string mode = fam->edit_mode.empty() ? "ref" : fam->edit_mode;
        if (mode == "img2img") {
            a.insert(a.end(), {"-i", ref, "--strength", fmt_g(req.strength.value_or(0.6))});
        } else {
            const bool has_vision = std::ranges::any_of(fam->parts, [](const Part& pt) { return pt.key == "llm_vision"; });
            if (has_vision) {
                std::string vision = parts["llm_vision"].truthy() ? parts["llm_vision"].str() : model["llm_vision"].string_or("").data();
                if (vision.empty())
                    return std::unexpected(bad("Editing needs the vision encoder (mmproj) of this model's text encoder.", 503));
                if (auto st = safe(vision, "This image model"); !st) return std::unexpected(st.error());
                a.insert(a.end(), {"--llm_vision", vision});
            }
            a.insert(a.end(), {"-r", ref});
        }
    }
    if (!preview.empty()) a.insert(a.end(), {"--preview", "proj", "--preview-path", preview, "--preview-interval", "1"});
    return a;
}

Result<std::vector<std::string>> video_args(const std::string& binary, const Json& model, const VideoRequest& req,
                                            const Json& s, const std::string& out, std::int64_t seed, const std::string& init) {
    for (auto key : {"path", "vae", "t5", "audio_vae", "lora", "clip_vision", "high_noise"})
        if (model[key].truthy())
            if (auto st = safe(model[key].str(), "This video model"); !st) return std::unexpected(st.error());
    const VideoFamily* fam = video_family_by_id(model["family"].str());
    if (fam == nullptr) fam = &video_families().front();
    std::string neg = strip_engine_tags(req.negative);
    if (neg.empty()) neg = fam->negative.empty() ? std::string(negative_wan()) : fam->negative;
    auto num = [](const Json& v) { return v.is_int() ? std::to_string(v.int_or(0)) : py_str(v); };
    std::vector<std::string> a = {binary, "-M", "vid_gen", "--diffusion-model", model["path"].str(), "--vae", model["vae"].str(),
                                  fam->te_flag, model["t5"].str(), "-p", strip_engine_tags(req.prompt), "-n", neg,
                                  "-W", num(s["width"]), "-H", num(s["height"]), "--video-frames", num(s["frames"]),
                                  "--fps", num(s["fps"]), "--steps", num(s["steps"]), "--cfg-scale", fmt_g(s["cfg"].double_or(0)),
                                  "--sampling-method", "euler", "-s", std::to_string(seed), "--vae-tiling", "-o", out, "-v"};
    if (!s["flow_shift"].is_null()) a.insert(a.end(), {"--flow-shift", fmt_g(s["flow_shift"].double_or(0))});
    if (model["audio_vae"].truthy()) a.insert(a.end(), {"--audio-vae", model["audio_vae"].str()});
    if (fam->high_noise) {
        if (!model["high_noise"].truthy()) return std::unexpected(bad("This video model needs its high-noise model file.", 503));
        a.insert(a.end(), {"--high-noise-diffusion-model", model["high_noise"].str(), "--high-noise-steps",
                           num(fam->defaults["high_noise_steps"].is_null() ? Json(8) : fam->defaults["high_noise_steps"])});
    }
    if (!fam->clip_vision.empty()) {
        if (!model["clip_vision"].truthy()) return std::unexpected(bad("This video model needs the CLIP vision encoder.", 503));
        a.insert(a.end(), {"--clip_vision", model["clip_vision"].str()});
    }
    if (fam->offload) a.emplace_back("--offload-to-cpu");
    if (!init.empty()) a.insert(a.end(), {"-i", init});
    return a;
}

std::string clean_line(std::string_view raw) {
    std::string valid;
    valid.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size();) {
        const auto c = static_cast<unsigned char>(raw[i]);
        std::size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xe ? 3 : (c >> 3) == 0x1e ? 4 : 0;
        bool ok = len > 0 && i + len <= raw.size() && !(len == 2 && c < 0xc2);
        for (std::size_t k = 1; ok && k < len; ++k) ok = (static_cast<unsigned char>(raw[i + k]) & 0xc0) == 0x80;
        if (ok && len == 3) {
            const auto c1 = static_cast<unsigned char>(raw[i + 1]);
            ok = !(c == 0xe0 && c1 < 0xa0) && !(c == 0xed && c1 >= 0xa0);
        }
        if (ok && len == 4) {
            const auto c1 = static_cast<unsigned char>(raw[i + 1]);
            ok = c <= 0xf4 && !(c == 0xf0 && c1 < 0x90) && !(c == 0xf4 && c1 >= 0x90);
        }
        if (!ok) {
            valid += "\xef\xbf\xbd";
            ++i;
            continue;
        }
        valid.append(raw.substr(i, len));
        i += len;
    }
    auto r = rx(R"(\x1b\[[0-9;]*[A-Za-z])").sub(std::string_view(""), valid);
    return strip(r ? *r : valid);
}

void image_progress_line(ImageProgress& p, std::string_view line) {
    const std::string low = lower(line);
    auto has = [&](std::string_view s) { return low.find(s) != std::string::npos; };
    if (has("loading") && (p.phase == "queued" || p.phase == "loading")) p.phase = "loading";
    else if ((has("encode_prompt") || has("get_learned_condition")) && (p.phase == "loading" || p.phase == "queued")) p.phase = "encoding";
    else if (has("sampling started") || (has("sampling") && (p.phase == "loading" || p.phase == "encoding"))) p.phase = "sampling";
    else if (has("vae_decode") || has("decode_first_stage") || has("decoding")) p.phase = "decoding";
    auto m = rx(R"(\|\s*(\d+)/(\d+)\s*-\s*[\d.]+\s*(?:s/it|it/s))").search(line);
    if (m && *m) {
        auto a = group_int(**m, 1), b = group_int(**m, 2);
        if (a && b) {
            p.phase = "sampling";
            p.step = *a;
            p.steps = *b;
            if (p.step == p.steps && p.n > 1) p.index = std::min(p.n, p.index + 1);
        }
    }
}

void video_progress_line(VideoProgress& p, std::string_view line, double t) {
    if (std::ranges::none_of(p.marks, [&](const auto& kv) { return kv.first == p.phase; })) p.marks.emplace_back(p.phase, t);
    const std::string low = lower(line);
    auto has = [&](std::string_view s) { return low.find(s) != std::string::npos; };
    auto m = rx(R"(\|\s*(\d+)/(\d+)\s*-\s*([\d.]+)\s*(s/it|it/s))").search(line);
    const bool hit = m && *m;
    if (hit && (p.phase == "sampling" || p.phase == "encoding" || !has("mb/s"))) {
        auto a = group_int(**m, 1), b = group_int(**m, 2);
        if (!a || !b) return;
        if (p.phase != "sampling") {
            p.phase = "sampling";
            p.sampling_since = t;
        }
        p.step = *a;
        p.steps = *b;
        const auto rate_s = (*m)->group(3).value_or("0");
        double rate = 0;
        if (auto f = py_float(Json(std::string(rate_s)))) rate = *f;
        if (*b == p.settings_steps && p.step > 1)
            p.sec_per_step = pround((*m)->group(4).value_or("") == "s/it" ? rate : (rate != 0 ? 1 / rate : 0), 2);
        if (p.step == 1 || !p.first_step_at) p.first_step_at = t;
        if (p.step >= p.steps) p.phase = "decoding";
    } else if (has("loading") && (p.phase == "queued" || p.phase == "waiting" || p.phase == "loading")) {
        p.phase = "loading";
    } else if (((has("t5") && has("condition")) || has("get_learned_condition") || has("encode_prompt")) && p.phase == "loading") {
        p.phase = "encoding";
    } else if (has("sampling") && has("start") && (p.phase == "loading" || p.phase == "encoding")) {
        p.phase = "sampling";
        p.sampling_since = t;
    } else if ((has("decode") || has("decoding")) && p.phase == "sampling" && p.steps > 0 && p.step >= p.steps) {
        p.phase = "decoding";
    }
}

}   // namespace astrala::feat_imagegen
