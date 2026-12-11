// Python matched: astrala/imagegen.py (FAMILIES, KNOWN_UNCONFIGURED, NOT_DENOISER, IMAGE_TAGS, OTHER_KINDS, family_for,
// _unconfigured, is_turbo, named_steps, denoisers, classify_image, _snapshot_files, _find_companion, _parts_for,
// local_models, _size, defaults_for, bundle_status, bundle_families, local_rerankers), astrala/videogen.py
// (NEGATIVE_WAN, UMT5, FAMILIES, RECOGNISED, VIDEO_PIPES, COMPONENT, family_for, recognised_label, denoisers,
// classify_video, _find, local_models, bundle_status).
#include "families.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <set>

#include "common.hpp"

namespace astrala::feat_imagegen {

namespace {
using Strs = std::vector<std::string>;

Json obj(std::initializer_list<Json::Member> m) { return Json::object(m); }

Part part(std::string key, std::string flag, std::string label, Strs patterns, bool required = true) {
    return Part{std::move(key), std::move(flag), std::move(label), std::move(patterns), required};
}

const Strs kFluxAe = {R"((^|/)ae\.(safetensors|sft)$)", R"(flux[-_.]?1[^/]*(vae|ae)[^/]*\.safetensors$)"};
const Strs kFlux2Vae = {R"(flux[-_.]?2[-_]?(vae|ae)[^/]*\.safetensors$)", R"((^|/)flux2[-_]ae\.safetensors$)"};
const Strs kQwen3_4b = {R"((^|/)qwen[-_]?3[-_]4b(?![^/]*(vl|embed|rerank|fp4))[^/]*\.gguf$)",
                        R"((^|/)qwen_3_4b(?![^/]*fp4)[^/]*\.safetensors$)"};
const Strs kQwen3_8b = {R"((^|/)qwen[-_]?3[-_]8b(?![^/]*(vl|embed|rerank|fp4))[^/]*\.gguf$)",
                        R"((^|/)qwen_3_8b(?![^/]*fp4)[^/]*\.safetensors$)"};
const Strs kClipL = {R"((^|/)clip_l[^/]*\.safetensors$)"};
const Strs kClipG = {R"((^|/)clip_g[^/]*\.safetensors$)"};
const Strs kT5xxl = {R"((^|/)t5xxl(?![^/]*scaled)[^/]*\.safetensors$)", R"(t5-v1_1-xxl-encoder[^/]*\.gguf$)"};
const Strs kQwen25Vl = {R"((^|/)qwen2\.5-vl-7b(?![^/]*mmproj)[^/]*\.gguf$)", R"((^|/)qwen_2\.5_vl_7b[^/]*\.safetensors$)"};
const Strs kQwen25VlVision = {R"((^|/)(qwen2\.5-vl-7b[^/]*mmproj|mmproj[^/]*qwen2\.5-vl-7b)[^/]*\.gguf$)"};
const Strs kSizes1024 = {"1024x1024", "1152x896", "896x1152", "1216x832", "832x1216", "1344x768", "768x1344", "512x512"};
const Strs kSizes512 = {"512x512", "512x768", "768x512", "640x640", "768x768"};

std::vector<ImageFamily> build_image() {
    std::vector<ImageFamily> f;
    {
        ImageFamily q;
        q.id = "qwen-image-2.1"; q.label = "Qwen-Image 2.1"; q.match = R"(qwen[-_ ]?image[-_ ]?2[._-]?1)";
        q.edit = true; q.edit_mode = "ref"; q.tested = true;
        // stable-diffusion.cpp docs/models/qwen_image_2.1.md: --cfg-scale 6.0 --sampling-method euler; Turbo: the fixed
        // 8-step schedule --sigmas qwen-image-2.1-turbo with --steps 8 --cfg-scale 1.0 --sampling-method euler.
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(6.0)}, {"sampler", Json("euler")}, {"width", Json(1024)}, {"height", Json(1024)}});
        q.turbo = obj({{"steps", Json(8)}, {"cfg", Json(1.0)}, {"sampler", Json("euler")}, {"sigmas", Json("qwen-image-2.1-turbo")},
                       {"fixed_steps", Json(true)}});
        q.parts = {part("vae", "--vae", "VAE", {R"(qwen[-_]image[-_]2\.1[-_]vae[^/]*\.safetensors$)"}),
                   part("llm", "--llm", "text encoder", {R"(qwen3-?vl-8b-instruct[^/]*\.gguf$)", R"(qwen3vl_8b[^/]*\.safetensors$)"}),
                   part("llm_vision", "--llm_vision", "vision encoder (editing)", {R"(mmproj-qwen3-?vl-8b[^/]*\.gguf$)"}, false)};
        q.sizes = {"1024x1024", "1152x896", "896x1152", "1216x832", "832x1216", "1344x768", "768x1344", "2048x2048"};
        q.bundle = {{"unsloth/Qwen-Image-2.1-Turbo-GGUF", "bd53e520a64472adaff780da0b2f2d7eb1605e30", "qwen-image-2.1-turbo-Q8_0.gguf", 7'640'000'000, "diffusion model"},
                    {"Comfy-Org/Qwen-Image-2.1", "aacf31a6d48e707f352ecba714cee0680da3479b", "vae/qwen_image_2.1_vae_bf16.safetensors", 680'000'000, "VAE"},
                    {"Qwen/Qwen3-VL-8B-Instruct-GGUF", "f982a07559d4a2f6c8744d840bf6fccab30eea96", "Qwen3VL-8B-Instruct-Q8_0.gguf", 8'710'000'000, "text encoder"},
                    {"Qwen/Qwen3-VL-8B-Instruct-GGUF", "f982a07559d4a2f6c8744d840bf6fccab30eea96", "mmproj-Qwen3VL-8B-Instruct-F16.gguf", 1'160'000'000, "vision encoder (editing)"}};
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "qwen-image-edit"; q.label = "Qwen-Image-Edit (v1)"; q.match = R"(qwen[-_ ]?image[-_ ]?edit)";
        q.edit = true; q.edit_mode = "ref"; q.edit_only = true;
        q.parts = {part("vae", "--vae", "VAE", {R"((^|/)qwen[-_]image[-_]vae[^/]*\.safetensors$)"}),
                   part("llm", "--llm", "text encoder (Qwen2.5-VL 7B)", kQwen25Vl),
                   part("llm_vision", "--llm_vision", "vision encoder (Qwen2.5-VL mmproj)", kQwen25VlVision)};
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(2.5)}, {"sampler", Json("euler")}, {"scheduler", Json("discrete")}, {"flow_shift", Json(3.0)}});
        q.sizes = kSizes1024;
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "qwen-image"; q.label = "Qwen-Image (v1)"; q.match = R"(qwen[-_ ]?image)"; q.edit = true; q.edit_mode = "img2img";
        q.parts = {part("vae", "--vae", "VAE", {R"((^|/)qwen[-_]image[-_]vae[^/]*\.safetensors$)"}),
                   part("llm", "--llm", "text encoder (Qwen2.5-VL 7B)", kQwen25Vl)};
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(2.5)}, {"sampler", Json("euler")}, {"scheduler", Json("discrete")}, {"flow_shift", Json(3.0)}});
        q.sizes = kSizes1024;
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "flux2-klein-base"; q.label = "FLUX.2 klein Base"; q.match = R"(flux[-_.]?2[-_.]?klein[-_.]?base)";
        q.edit = true; q.edit_mode = "ref";
        q.parts = {part("vae", "--vae", "FLUX.2 VAE", kFlux2Vae), part("llm", "--llm", "text encoder (Qwen3 4B or 8B)", kQwen3_4b)};
        q.llm_9b = kQwen3_8b;
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(4.0)}, {"sampler", Json("euler")}, {"scheduler", Json("flux2")}});
        q.sizes = kSizes1024;
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "flux2-klein"; q.label = "FLUX.2 klein"; q.match = R"(flux[-_.]?2[-_.]?klein)";
        q.edit = true; q.edit_mode = "ref"; q.tested = true;
        q.parts = {part("vae", "--vae", "FLUX.2 VAE", kFlux2Vae), part("llm", "--llm", "text encoder (Qwen3 4B; 8B for 9B)", kQwen3_4b)};
        q.llm_9b = kQwen3_8b;
        q.defaults = obj({{"steps", Json(4)}, {"cfg", Json(1.0)}, {"sampler", Json("euler")}, {"scheduler", Json("flux2")}});
        q.sizes = kSizes1024;
        q.bundle = {{"leejet/FLUX.2-klein-4B-GGUF", "3b1f5a9dc3abb32238b053aeb3d823c30afdacbd", "flux-2-klein-4b-Q4_0.gguf", 2'460'000'000, "diffusion model (4B, 4 steps)"},
                    {"unsloth/Qwen3-4B-GGUF", "22c9fc8a8c7700b76a1789366280a6a5a1ad1120", "Qwen3-4B-Q4_K_M.gguf", 2'497'000'000, "text encoder (Qwen3 4B, shared with Z-Image)"},
                    {"Comfy-Org/flux2-klein-4B", "5b3abca5c0dc1ecd4eaf3340868d09063fc1c965", "split_files/vae/flux2-vae.safetensors", 336'000'000, "VAE"}};
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "flux2-dev"; q.label = "FLUX.2 dev"; q.match = R"(flux[-_.]?2)"; q.edit = true; q.edit_mode = "ref";
        q.parts = {part("vae", "--vae", "FLUX.2 VAE", kFlux2Vae),
                   part("llm", "--llm", "text encoder (Mistral Small 3.2 24B)", {R"(mistral[-_]small[-_]3\.2[-_]24b(?![^/]*mmproj)[^/]*\.gguf$)"})};
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(1.0)}, {"sampler", Json("euler")}, {"scheduler", Json("flux2")}});
        q.sizes = kSizes1024;
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "flux-kontext"; q.label = "FLUX.1 Kontext"; q.match = R"(kontext)"; q.edit = true; q.edit_mode = "ref"; q.edit_only = true;
        q.parts = {part("vae", "--vae", "FLUX VAE (ae)", kFluxAe), part("clip_l", "--clip_l", "CLIP-L", kClipL), part("t5xxl", "--t5xxl", "T5-XXL", kT5xxl)};
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(1.0)}, {"sampler", Json("euler")}, {"scheduler", Json("flux")}});
        q.sizes = kSizes1024;
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "flux1-schnell"; q.label = "FLUX.1 schnell"; q.match = R"(flux[-_.]?1?[-_.]?schnell)"; q.edit = true;
        q.edit_mode = "img2img"; q.tested = true;
        q.parts = {part("vae", "--vae", "FLUX VAE (ae)", kFluxAe), part("clip_l", "--clip_l", "CLIP-L", kClipL), part("t5xxl", "--t5xxl", "T5-XXL", kT5xxl)};
        q.defaults = obj({{"steps", Json(4)}, {"cfg", Json(1.0)}, {"sampler", Json("euler")}, {"scheduler", Json("flux")}});
        q.sizes = kSizes1024;
        q.bundle = {{"leejet/FLUX.1-schnell-gguf", "6aed6e76e52ba97c0050cbb5b595bfb779a19545", "flux1-schnell-q4_k.gguf", 6'885'000'000, "diffusion model (4 steps)"},
                    {"comfyanonymous/flux_text_encoders", "6af2a98e3f615bdfa612fbd85da93d1ed5f69ef5", "t5xxl_fp8_e4m3fn.safetensors", 4'894'000'000, "text encoder (T5-XXL, shared with Chroma)"},
                    {"comfyanonymous/flux_text_encoders", "6af2a98e3f615bdfa612fbd85da93d1ed5f69ef5", "clip_l.safetensors", 246'000'000, "text encoder (CLIP-L)"},
                    {"Comfy-Org/z_image_turbo", "6fc90a3b1b653e935a0d175e260736de25b84df5", "split_files/vae/ae.safetensors", 335'000'000, "VAE (FLUX ae, shared with Z-Image)"}};
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "flux1-dev"; q.label = "FLUX.1 dev"; q.match = R"(flux[-_.]?1|(^|[-_/])flux(?![-_.]?2))"; q.edit = true; q.edit_mode = "img2img";
        q.parts = {part("vae", "--vae", "FLUX VAE (ae)", kFluxAe), part("clip_l", "--clip_l", "CLIP-L", kClipL), part("t5xxl", "--t5xxl", "T5-XXL", kT5xxl)};
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(1.0)}, {"sampler", Json("euler")}, {"scheduler", Json("flux")}});
        q.sizes = kSizes1024;
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "chroma"; q.label = "Chroma"; q.match = R"(chroma(?![-_]?radiance))"; q.edit = true; q.edit_mode = "img2img";
        q.parts = {part("vae", "--vae", "FLUX VAE (ae)", kFluxAe), part("t5xxl", "--t5xxl", "T5-XXL", kT5xxl)};
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(4.0)}, {"sampler", Json("euler")}, {"scheduler", Json("flux")},
                          {"model_args", Json("chroma_use_dit_mask=false")}});
        q.sizes = kSizes1024;
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "z-image"; q.label = "Z-Image"; q.match = R"(z[-_]?image(?![-_]?l2p))"; q.edit = true; q.edit_mode = "img2img"; q.tested = true;
        q.parts = {part("vae", "--vae", "FLUX VAE (ae)", kFluxAe), part("llm", "--llm", "text encoder (Qwen3 4B)", kQwen3_4b)};
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(5.0)}, {"sampler", Json("euler")}, {"scheduler", Json("discrete")}});
        q.turbo = obj({{"steps", Json(8)}, {"cfg", Json(1.0)}});
        q.sizes = kSizes1024;
        q.bundle = {{"leejet/Z-Image-Turbo-GGUF", "c61c0e422dc8b541b7548cf33a4ef8302b0f8085", "z_image_turbo-Q3_K.gguf", 3'144'000'000, "diffusion model (Turbo, 8 steps)"},
                    {"unsloth/Qwen3-4B-GGUF", "22c9fc8a8c7700b76a1789366280a6a5a1ad1120", "Qwen3-4B-Q4_K_M.gguf", 2'497'000'000, "text encoder (Qwen3 4B, shared with FLUX.2 klein)"},
                    {"Comfy-Org/z_image_turbo", "6fc90a3b1b653e935a0d175e260736de25b84df5", "split_files/vae/ae.safetensors", 335'000'000, "VAE (FLUX ae)"}};
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "sd3"; q.label = "Stable Diffusion 3.5"; q.match = R"(stable[-_]?diffusion[-_]?3|(^|[-_/])sd[-_]?3)";
        q.model_flag = "-m"; q.edit = true; q.edit_mode = "img2img";
        q.parts = {part("clip_l", "--clip_l", "CLIP-L", kClipL), part("clip_g", "--clip_g", "CLIP-G", kClipG), part("t5xxl", "--t5xxl", "T5-XXL", kT5xxl)};
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(4.5)}, {"sampler", Json("euler")}, {"scheduler", Json("discrete")}});
        q.sizes = kSizes1024;
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "sdxl"; q.label = "SDXL"; q.match = R"(sdxl|sd[-_]xl|stable[-_]?diffusion[-_]?xl)"; q.model_flag = "-m";
        q.edit = true; q.edit_mode = "img2img"; q.tested = true;
        q.parts = {part("vae", "--vae", "SDXL VAE (fp16 fix)", {R"((^|/)sdxl[-_.]?vae[^/]*\.safetensors$)"})};
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(7.0)}, {"sampler", Json("euler_a")}, {"scheduler", Json("discrete")}});
        q.turbo = obj({{"cfg", Json(1.0)}, {"sampler", Json("euler")}, {"scheduler", Json("sgm_uniform")}});
        q.lora_variants = {{"lightning-4step", "Lightning 4-step", {R"((^|/)sdxl_lightning_4step_lora\.safetensors$)"},
                            obj({{"steps", Json(4)}, {"cfg", Json(1.0)}, {"sampler", Json("euler")}, {"scheduler", Json("sgm_uniform")},
                                 {"fixed_steps", Json(true)}})}};
        q.sizes = kSizes1024;
        q.bundle = {{"stabilityai/stable-diffusion-xl-base-1.0", "462165984030d82259a11f4367a4eed129e94a7b", "sd_xl_base_1.0.safetensors", 6'938'000'000, "checkpoint (SDXL base 1.0)"},
                    {"madebyollin/sdxl-vae-fp16-fix", "207b116dae70ace3637169f1ddd2434b91b3a8cd", "sdxl_vae.safetensors", 335'000'000, "VAE (fp16 fix)"},
                    {"ByteDance/SDXL-Lightning", "c9a24f48e1c025556787b0c58dd67a091ece2e44", "sdxl_lightning_4step_lora.safetensors", 394'000'000, "LoRA (Lightning, 4 steps)"}};
        f.push_back(std::move(q));
    }
    {
        ImageFamily q;
        q.id = "sd1"; q.label = "Stable Diffusion 1.5";
        q.match = R"(stable[-_]?diffusion[-_]?v?1|v1[-_]5[-_]pruned|(^|[-_/])sd[-_]?v?1[-_.]?5)";
        q.model_flag = "-m"; q.edit = true; q.edit_mode = "img2img";
        q.defaults = obj({{"steps", Json(20)}, {"cfg", Json(7.0)}, {"sampler", Json("euler_a")}, {"scheduler", Json("discrete")},
                          {"width", Json(512)}, {"height", Json(512)}});
        q.sizes = kSizes512;
        q.bundle = {{"stable-diffusion-v1-5/stable-diffusion-v1-5", "451f4fe16113bff5a5d2269ed5ad43b0592e9a14", "v1-5-pruned-emaonly.safetensors", 4'265'000'000, "checkpoint (SD 1.5)"}};
        f.push_back(std::move(q));
    }
    return f;
}

const Strs kUmt5 = {R"(umt5[-_]xxl[-_]encoder[-_]q8_0\.gguf$)", R"(umt5[-_]xxl[^/]*\.gguf$)", R"(umt5[-_]xxl[^/]*\.safetensors$)"};

std::vector<VideoFamily> build_video() {
    std::vector<VideoFamily> f;
    {
        VideoFamily v;
        v.id = "wan-2.2-ti2v-5b"; v.label = "Wan 2.2 TI2V 5B"; v.match = R"(wan[-_ ]?2[._]?2[-_ ]?ti2v[-_ ]?5b)";
        v.i2v = true; v.tested = true; v.vae = {R"(wan2\.2_vae[^/]*\.safetensors$)"}; v.t5 = kUmt5; v.te_flag = "--t5xxl"; v.frame_step = 4;
        v.defaults = obj({{"width", Json(832)}, {"height", Json(480)}, {"frames", Json(49)}, {"fps", Json(24)}, {"steps", Json(20)},
                          {"cfg", Json(5.0)}, {"flow_shift", Json(3.0)}});
        v.sizes = {"832x480", "480x832", "640x640", "1280x704", "704x1280"};
        v.bundle = {{"QuantStack/Wan2.2-TI2V-5B-GGUF", "57437632ddd08bdcbd1508c866aa22e126ed51d2", "Wan2.2-TI2V-5B-Q8_0.gguf", 5'400'179'040, "video model"},
                    {"Comfy-Org/Wan-2.2", "5df3a4a3ed0628002308022198249dbbbd045d09", "split_files/vae/wan2.2_vae.safetensors", 1'409'400'000, "Wan 2.2 VAE"},
                    {"city96/umt5-xxl-encoder-gguf", "b535255bee98c2b0a59ea7c0ae2dcd0c6657b3b7", "umt5-xxl-encoder-Q8_0.gguf", 6'043'068'256, "text encoder"}};
        f.push_back(std::move(v));
    }
    {
        VideoFamily v;
        v.id = "wan-2.1-t2v-1.3b"; v.label = "Wan 2.1 T2V 1.3B"; v.match = R"(wan[-_ ]?2[._]?1[-_ ]?t2v[-_ ]?1[._]?3b)";
        v.i2v = false; v.tested = true; v.vae = {R"(wan_2\.1_vae\.safetensors$)"}; v.t5 = kUmt5; v.te_flag = "--t5xxl"; v.frame_step = 4;
        v.defaults = obj({{"width", Json(832)}, {"height", Json(480)}, {"frames", Json(33)}, {"fps", Json(16)}, {"steps", Json(20)},
                          {"cfg", Json(6.0)}, {"flow_shift", Json(3.0)}});
        v.sizes = {"832x480", "480x832", "640x640"};
        v.bundle = {{"Comfy-Org/Wan-2.1", "d6258323e18f14c60d37899da97ca555f3118259", "split_files/diffusion_models/wan2.1_t2v_1.3B_fp16.safetensors", 2'838'000'000, "video model"},
                    {"Comfy-Org/Wan-2.1", "d6258323e18f14c60d37899da97ca555f3118259", "split_files/vae/wan_2.1_vae.safetensors", 253'800'000, "Wan 2.1 VAE"},
                    {"city96/umt5-xxl-encoder-gguf", "b535255bee98c2b0a59ea7c0ae2dcd0c6657b3b7", "umt5-xxl-encoder-Q8_0.gguf", 6'043'068'256, "text encoder"}};
        f.push_back(std::move(v));
    }
    // stable-diffusion.cpp docs/models/wan.md: Wan2.2 A14B runs a LowNoise model (--diffusion-model) with its HighNoise
    // model (--high-noise-diffusion-model), --cfg-scale 3.5 --steps 10 --high-noise-steps 8 --flow-shift 3.0, the Wan 2.1
    // VAE and UMT5-XXL; Wan2.1 I2V 14B adds --clip_vision clip_vision_h; the 14B models run with --offload-to-cpu.
    {
        VideoFamily v;
        v.id = "wan-2.2-i2v-a14b"; v.label = "Wan 2.2 I2V A14B"; v.match = R"(wan[-_ ]?2[._]?2[-_ ]?i2v[-_ ]?a14b)";
        v.i2v = true; v.high_noise = true; v.offload = true; v.vae = {R"(wan_2\.1_vae\.safetensors$)"}; v.t5 = kUmt5;
        v.te_flag = "--t5xxl"; v.frame_step = 4;
        v.defaults = obj({{"width", Json(832)}, {"height", Json(480)}, {"frames", Json(33)}, {"fps", Json(16)}, {"steps", Json(10)},
                          {"high_noise_steps", Json(8)}, {"cfg", Json(3.5)}, {"flow_shift", Json(3.0)}});
        v.sizes = {"832x480", "480x832", "640x640", "1280x720", "720x1280"};
        v.bundle = {{"QuantStack/Wan2.2-I2V-A14B-GGUF", "6c6717459277b9cd1f72579d78a0fd62a79e57dc", "LowNoise/Wan2.2-I2V-A14B-LowNoise-Q4_K_M.gguf", 9'651'728'896, "video model (low noise)"},
                    {"QuantStack/Wan2.2-I2V-A14B-GGUF", "6c6717459277b9cd1f72579d78a0fd62a79e57dc", "HighNoise/Wan2.2-I2V-A14B-HighNoise-Q4_K_M.gguf", 9'651'728'896, "video model (high noise)"},
                    {"Comfy-Org/Wan-2.1", "d6258323e18f14c60d37899da97ca555f3118259", "split_files/vae/wan_2.1_vae.safetensors", 253'815'318, "Wan 2.1 VAE"},
                    {"city96/umt5-xxl-encoder-gguf", "b535255bee98c2b0a59ea7c0ae2dcd0c6657b3b7", "umt5-xxl-encoder-Q8_0.gguf", 6'043'068'256, "text encoder"}};
        f.push_back(std::move(v));
    }
    {
        VideoFamily v;
        v.id = "wan-2.2-t2v-a14b"; v.label = "Wan 2.2 T2V A14B"; v.match = R"(wan[-_ ]?2[._]?2[-_ ]?t2v[-_ ]?a14b)";
        v.i2v = false; v.high_noise = true; v.offload = true; v.vae = {R"(wan_2\.1_vae\.safetensors$)"}; v.t5 = kUmt5;
        v.te_flag = "--t5xxl"; v.frame_step = 4;
        v.defaults = obj({{"width", Json(832)}, {"height", Json(480)}, {"frames", Json(33)}, {"fps", Json(16)}, {"steps", Json(10)},
                          {"high_noise_steps", Json(8)}, {"cfg", Json(3.5)}, {"flow_shift", Json(3.0)}});
        v.sizes = {"832x480", "480x832", "640x640", "1280x720", "720x1280"};
        v.bundle = {{"QuantStack/Wan2.2-T2V-A14B-GGUF", "73eafba53a1a8f29254e4c77f92e74ea27d7cd6f", "LowNoise/Wan2.2-T2V-A14B-LowNoise-Q4_K_M.gguf", 9'650'090'496, "video model (low noise)"},
                    {"QuantStack/Wan2.2-T2V-A14B-GGUF", "73eafba53a1a8f29254e4c77f92e74ea27d7cd6f", "HighNoise/Wan2.2-T2V-A14B-HighNoise-Q4_K_M.gguf", 9'650'090'496, "video model (high noise)"},
                    {"Comfy-Org/Wan-2.1", "d6258323e18f14c60d37899da97ca555f3118259", "split_files/vae/wan_2.1_vae.safetensors", 253'815'318, "Wan 2.1 VAE"},
                    {"city96/umt5-xxl-encoder-gguf", "b535255bee98c2b0a59ea7c0ae2dcd0c6657b3b7", "umt5-xxl-encoder-Q8_0.gguf", 6'043'068'256, "text encoder"}};
        f.push_back(std::move(v));
    }
    {
        VideoFamily v;
        v.id = "wan-2.1-i2v-14b"; v.label = "Wan 2.1 I2V 14B"; v.match = R"(wan[-_ ]?2[._]?1[-_ ]?i2v[-_ ]?14b)";
        v.i2v = true; v.offload = true; v.vae = {R"(wan_2\.1_vae\.safetensors$)"}; v.t5 = kUmt5;
        v.clip_vision = {R"((^|/)clip_vision_h[^/]*\.safetensors$)"}; v.te_flag = "--t5xxl"; v.frame_step = 4;
        v.defaults = obj({{"width", Json(832)}, {"height", Json(480)}, {"frames", Json(33)}, {"fps", Json(16)}, {"steps", Json(20)},
                          {"cfg", Json(6.0)}, {"flow_shift", Json(3.0)}});
        v.sizes = {"832x480", "480x832", "640x640"};
        v.bundle = {{"city96/Wan2.1-I2V-14B-480P-gguf", "b4b6b3b3f0f64975fb33b1d5d1a46ca24e065f03", "wan2.1-i2v-14b-480p-Q4_K_M.gguf", 11'341'184'384, "video model"},
                    {"Comfy-Org/Wan-2.1", "d6258323e18f14c60d37899da97ca555f3118259", "split_files/vae/wan_2.1_vae.safetensors", 253'815'318, "Wan 2.1 VAE"},
                    {"Comfy-Org/Wan-2.1", "d6258323e18f14c60d37899da97ca555f3118259", "split_files/clip_vision/clip_vision_h.safetensors", 1'264'219'396, "CLIP vision (H)"},
                    {"city96/umt5-xxl-encoder-gguf", "b535255bee98c2b0a59ea7c0ae2dcd0c6657b3b7", "umt5-xxl-encoder-Q8_0.gguf", 6'043'068'256, "text encoder"}};
        f.push_back(std::move(v));
    }
    {
        VideoFamily v;
        v.id = "wan-2.1-t2v-14b"; v.label = "Wan 2.1 T2V 14B"; v.match = R"(wan[-_ ]?2[._]?1[-_ ]?t2v[-_ ]?14b)";
        v.i2v = false; v.offload = true; v.vae = {R"(wan_2\.1_vae\.safetensors$)"}; v.t5 = kUmt5; v.te_flag = "--t5xxl"; v.frame_step = 4;
        v.defaults = obj({{"width", Json(832)}, {"height", Json(480)}, {"frames", Json(33)}, {"fps", Json(16)}, {"steps", Json(20)},
                          {"cfg", Json(6.0)}, {"flow_shift", Json(3.0)}});
        v.sizes = {"832x480", "480x832", "640x640", "1280x720", "720x1280"};
        f.push_back(std::move(v));
    }
    {
        VideoFamily v;
        v.id = "ltx-2.5"; v.offload = true;v.label = "LTX-2.5 (with sound)"; v.match = R"(ltx[-_ ]?2[._]5(?!.*distill))";
        v.i2v = true; v.tested = true; v.audio = true;
        v.vae = {R"(ltx[-_]2\.5[-_]video[-_]vae[-_]conv[^/]*\.safetensors$)"};
        v.audio_vae = {R"(ltx[-_]2\.5[-_]audio[-_]vae[^/]*\.safetensors$)"};
        v.t5 = {R"(gemma4[-_]12b[-_]with[-_]proj[-_]ltx[-_]2\.5[^/]*\.gguf$)", R"(gemma4[-_]12b[-_]with[-_]proj[-_]ltx[-_]2\.5[-_]bf16\.safetensors$)"};
        v.te_flag = "--llm"; v.frame_step = 8; v.negative = "worst quality, low quality, blurry, distorted, artifacts";
        v.defaults = obj({{"width", Json(768)}, {"height", Json(512)}, {"frames", Json(49)}, {"fps", Json(24)}, {"steps", Json(20)},
                          {"cfg", Json(3.0)}, {"flow_shift", Json()}});
        v.sizes = {"768x512", "512x768", "832x480", "1280x704"};
        v.bundle = {{"unsloth/LTX-2.5-GGUF", "ac3c540c6025903784336e99b2dc179385c4c3b7", "ltx-2.5-22b-dev-Q4_K_M.gguf", 13'584'703'872, "video model (Q4_K_M)"},
                    {"unsloth/LTX-2.5-GGUF", "ac3c540c6025903784336e99b2dc179385c4c3b7", "vae/ltx-2.5-video-vae-conv-bf16.safetensors", 1'452'269'922, "video VAE (conv)"},
                    {"unsloth/LTX-2.5-GGUF", "ac3c540c6025903784336e99b2dc179385c4c3b7", "vae/ltx-2.5-audio-vae-bf16.safetensors", 364'866'540, "audio VAE"},
                    {"unsloth/LTX-2.5-GGUF", "ac3c540c6025903784336e99b2dc179385c4c3b7", "text_encoders/gemma4-12b-with-proj-ltx-2.5-bf16.safetensors", 26'263'858'182, "text encoder (LTX Gemma 4 12B)"}};
        f.push_back(std::move(v));
    }
    return f;
}

struct Unconfigured {
    std::string_view pattern, label;
    bool edit;
};
constexpr Unconfigured kUnconfigured[] = {
    {R"(stable[-_]?diffusion[-_]?v?2|(^|[-_/])sd[-_]?v?2[-_.]?[01])", "Stable Diffusion 2.x", false},
    {R"(hidream)", "HiDream", false},
    {R"(ovis[-_]?image)", "Ovis-Image", false},
    {R"(chroma[-_]?radiance)", "Chroma Radiance", false},
};
constexpr std::string_view kNotDenoiser =
    R"((^|[-_/])(pe|prompt[-_]?enhancer|text[-_]?encoders?|lora|loras|controlnet|model[-_]patches|vae|mmproj|clip|t5xxl|umt5)([-_./]|$))";
constexpr std::string_view kImageTags[] = {"text-to-image", "image-to-image", "image-generation", "image-editing",
                                           "stable-diffusion.cpp", "diffusers"};

struct OtherKind {
    std::string_view task, label;
    std::vector<std::string_view> pipes;
    std::string_view pattern, reason;
};
const std::vector<OtherKind>& other_kinds() {
    static const std::vector<OtherKind> k = {
        {"video", "Video generation", {"text-to-video", "image-to-video", "video-to-video"},
         R"((^|[-_/])(wan2?[._-]?\d|hunyuan[-_]?video|ltx[-_]?video|ltx[-_]?2|cogvideo|mochi|skyreels|open[-_]?sora))",
         "Video generation needs minutes of GPU time and tens of GB per clip; no video engine is installed here."},
        {"music", "Music / audio generation", {"text-to-audio"},
         R"((musicgen|stable[-_]?audio|ace[-_]?step|audioldm|riffusion|yue[-_]|songbloom|magnet))",
         "Music/sound generation engines (PyTorch) are not installed; only speech (TTS) runs locally."},
        {"3d", "3D generation", {"image-to-3d", "text-to-3d"},
         R"((trellis|hunyuan3d|triposr|triposg|shap[-_]?e|stable[-_]?fast[-_]?3d|instantmesh))",
         "3D-asset generation needs a PyTorch/CUDA stack that is not installed here."},
        {"ocr", "OCR", {"image-to-text"}, R"((ocr|trocr|donut|nougat|florence))",
         "Dedicated OCR models need PyTorch. Vision chat models (GGUF/MLX with an mmproj) can read text in images instead."},
        {"detection", "Object detection / segmentation",
         {"object-detection", "zero-shot-object-detection", "image-segmentation", "mask-generation", "depth-estimation",
          "image-classification", "zero-shot-image-classification", "keypoint-detection"},
         R"((yolo|detr|rt[-_]?detr|grounding[-_]?dino|owl[-_]?v|sam[-_]?2?([-_]|$)|segment[-_]?anything|depth[-_]?anything|dinov))",
         "Vision models of this kind (detection, segmentation, depth, classification) have no engine here."},
        {"timeseries", "Time-series forecasting", {"time-series-forecasting"},
         R"((chronos|timesfm|moirai|lag[-_]?llama|tirex|toto[-_]|time[-_]?moe))",
         "Time-series forecasting models need PyTorch/JAX; no engine is installed here."},
    };
    return k;
}

struct Recognised {
    std::string_view pattern, label;
};
constexpr Recognised kRecognised[] = {
    {R"(wan[-_ ]?2[._]?[12].*(14b|a14b|i2v|flf2v|vace|s2v|fun|camera|animate))", "Wan 2.x (14B / I2V / FLF2V / VACE / S2V)"},
    {R"(ltx[-_ ]?2|ltx[-_ ]?video|ltxv)", "LTX-Video / LTX-2.x"},
    {R"(hunyuan[-_ ]?video)", "HunyuanVideo"},
    {R"(lingbot[-_ ]?video)", "LingBot-Video"},
    {R"(cogvideo)", "CogVideoX"},
    {R"(mochi)", "Mochi"},
    {R"(skyreels)", "SkyReels"},
    {R"(open[-_]?sora)", "Open-Sora"},
    {R"((^|[-_/])wan[-_ ]?2)", "Wan 2.x"},
};
constexpr std::string_view kHighNoise = R"(high[-_]?noise)";
constexpr std::string_view kVideoPipes[] = {"text-to-video", "image-to-video", "video-to-video"};
constexpr std::string_view kComponent =
    R"((^|[-_/])(vae|umt5|t5xxl|gemma\d*|clip[-_]?vision|text[-_]?encoders?|lora|loras|upscaler|latent[-_]upscale[-_]models)([-_./]|$))";

bool ends_with_any(std::string_view s, std::initializer_list<std::string_view> ends) {
    return std::ranges::any_of(ends, [&](std::string_view e) { return s.ends_with(e); });
}
bool contains(const Strs& v, std::string_view x) { return std::ranges::find(v, x) != v.end(); }
std::string base_of(std::string_view p) { return path_name(p); }

std::optional<std::pair<std::string, bool>> unconfigured(std::string_view text) {
    const std::string t = lower(text);
    for (const auto& u : kUnconfigured)
        if (re_search(u.pattern, t)) return std::pair{std::string(u.label), u.edit};
    return std::nullopt;
}

std::optional<std::string> recognised_label(std::string_view text) {
    const std::string t = lower(text);
    for (const auto& r : kRecognised)
        if (re_search(r.pattern, t)) return std::string(r.label);
    return std::nullopt;
}

Json merge(const Json& base, const Json& over) {
    Json out = base;
    for (const auto& [k, v] : over.members()) out.set(k, v);
    return out;
}

bool exists(const std::string& p) {
    std::error_code ec;
    return std::filesystem::exists(p, ec);
}

std::int64_t file_size(const std::string& p) {
    std::error_code ec;
    auto r = std::filesystem::canonical(p, ec);
    if (ec) return 0;
    auto s = std::filesystem::file_size(r, ec);
    return ec ? 0 : static_cast<std::int64_t>(s);
}

struct Item {
    std::string repo, snapshot;
    Strs files;
    Json raw;
    bool companion = false;
};

std::vector<Item> items_of(const Json& library_items, bool video) {
    std::vector<Item> out;
    for (const Json& m : library_items.items()) {
        if (!m["snapshot"].truthy()) continue;
        if (m["type"].string_or("") == "embedding") continue;
        Item it;
        it.repo = m["repo"].str();
        it.snapshot = m["snapshot"].str();
        it.files = snapshot_files(it.snapshot);
        it.raw = m;
        out.push_back(std::move(it));
    }
    (void)video;
    return out;
}

// imagegen._find_companion
std::optional<std::string> find_companion(const std::vector<Item>& items, const Strs& patterns) {
    for (const auto& pat : patterns) {
        std::optional<std::pair<int, std::string>> best;
        for (const auto& it : items)
            for (const auto& rel : it.files) {
                const std::string q = lower(rel);
                if (!re_search(pat, q, true)) continue;
                const std::string p = it.snapshot + "/" + rel;
                if (!exists(p)) continue;
                const int rank = q.find("q8_0") != std::string::npos ? 0
                                 : (q.find("bf16") != std::string::npos || q.find("f16") != std::string::npos) ? 1 : 2;
                if (!best || rank < best->first) best = std::pair{rank, p};
            }
        if (best) return best->second;
    }
    return std::nullopt;
}

// videogen._find
std::optional<std::string> find_first(const std::vector<Item>& items, const Strs& patterns) {
    for (const auto& pat : patterns)
        for (const auto& it : items)
            for (const auto& rel : it.files)
                if (re_search(pat, lower(rel), true) && exists(it.snapshot + "/" + rel)) return it.snapshot + "/" + rel;
    return std::nullopt;
}

Json opt_json(const std::optional<std::string>& v) { return v ? Json(*v) : Json(); }

// The HighNoise file that goes with a Wan 2.2 A14B LowNoise denoiser: the same path with "LowNoise" -> "HighNoise"
// (QuantStack's layout) when it exists, else any HighNoise weights file of the same family in the library.
std::optional<std::string> high_noise_partner(const std::vector<Item>& items, const Item& own, const std::string& rel,
                                              const VideoFamily& fam) {
    std::string twin = rel;
    for (auto [from, to] : {std::pair{"LowNoise", "HighNoise"}, std::pair{"lownoise", "highnoise"}, std::pair{"low_noise", "high_noise"},
                            std::pair{"Low_Noise", "High_Noise"}, std::pair{"low-noise", "high-noise"}})
        for (std::size_t at = twin.find(from); at != std::string::npos; at = twin.find(from, at + std::string_view(to).size()))
            twin.replace(at, std::string_view(from).size(), to);
    if (twin != rel && exists(own.snapshot + "/" + twin)) return own.snapshot + "/" + twin;
    for (const auto& i : items)
        for (const auto& f : i.files) {
            const std::string b = lower(base_of(f));
            if (ends_with_any(b, {".gguf", ".safetensors"}) && re_search(R"(high[-_]?noise)", b) && re_search(fam.match, b) &&
                exists(i.snapshot + "/" + f))
                return i.snapshot + "/" + f;
        }
    return std::nullopt;
}
Json strs_json(const Strs& v) {
    Json a = Json::array();
    for (const auto& s : v) a.push_back(Json(s));
    return a;
}
}   // namespace

std::string_view negative_wan() noexcept {
    return "色调艳丽，过曝，静态，细节模糊不清，字幕，风格，作品，画作，画面，静止，整体发灰，最差质量，低质量，JPEG压缩残留，丑陋的，"
           "残缺的，多余的手指，画得不好的手部，画得不好的脸部，畸形的，毁容的，形态畸形的肢体，手指融合，静止不动的画面，杂乱的背景，三条腿，"
           "背景人很多，倒着走";
}

const std::vector<ImageFamily>& image_families() {
    static const std::vector<ImageFamily> f = build_image();
    return f;
}
const std::vector<VideoFamily>& video_families() {
    static const std::vector<VideoFamily> f = build_video();
    return f;
}

const ImageFamily* image_family_for(std::string_view text) {
    const std::string t = lower(text);
    for (const auto& f : image_families())
        if (f.id == t) return &f;
    for (const auto& f : image_families())
        if (re_search(f.match, t)) return &f;
    return nullptr;
}

const VideoFamily* video_family_for(std::string_view text) {
    const std::string t = lower(text);
    for (const auto& f : video_families())
        if (re_search(f.match, t)) return &f;
    return nullptr;
}

const VideoFamily* video_family_by_id(std::string_view id) {
    for (const auto& f : video_families())
        if (f.id == id) return &f;
    return nullptr;
}

bool is_turbo(std::string_view text) { return re_search(R"(turbo|lightning|distill|[-_]\d-?steps?)", lower(text)); }

std::optional<std::int64_t> named_steps(std::string_view text) {
    static const auto rx = textlib::Regex::compile(R"([-_](\d)[-_]?steps?([-_.]|$))");
    if (!rx) return std::nullopt;
    const std::string t = lower(text);
    auto m = rx->search(t);
    if (!m || !*m) return std::nullopt;
    auto g = (*m)->group(1);
    if (!g || g->size() != 1) return std::nullopt;
    return static_cast<std::int64_t>((*g)[0] - '0');
}

Json defaults_for(const ImageFamily& fam, bool turbo) {
    Json d = fam.defaults;
    if (turbo && fam.turbo.is_object())
        for (const auto& [k, v] : fam.turbo.members())
            if (k != "sigmas") d.set(k, v);
    return d;
}

std::vector<std::string> image_denoisers(const std::vector<std::string>& files, std::string_view repo) {
    std::vector<std::string> out;
    for (const auto& f : files) {
        std::string low = lower(f);
        if (!ends_with_any(low, {".gguf", ".safetensors"})) continue;
        if (re_search(kNotDenoiser, low, true) || re_search(R"([-_](unet|unet_x0|1step_x0)\.safetensors$)", low)) continue;
        if (low.starts_with("split_files/")) low = low.substr(12);
        if (low.ends_with(".safetensors") && low.find('/') != std::string::npos &&
            !(low.starts_with("diffusion_models/") || low.starts_with("unet/") || low.starts_with("checkpoints/")))
            continue;
        if (image_family_for(low) != nullptr ||
            (image_family_for(repo) != nullptr && (low.ends_with(".gguf") || low.starts_with("diffusion_models/"))))
            out.push_back(f);
    }
    return out;
}

std::vector<std::string> video_denoisers(const std::vector<std::string>& files) {
    std::vector<std::string> out;
    for (const auto& f : files) {
        const std::string low = lower(f);
        const std::string base = base_of(low);
        if (ends_with_any(low, {".gguf", ".safetensors"}) && !re_search(kComponent, base, true) &&
            low.find("/vae/") == std::string::npos && low.find("text_encoders/") == std::string::npos &&
            !re_search(kHighNoise, base, true) &&   // a Wan 2.2 A14B HighNoise file is the companion of its LowNoise file
            video_family_for(base) != nullptr)
            out.push_back(f);
    }
    return out;
}

Json classify_video(const std::vector<std::string>& files, const std::vector<std::string>& tags_in,
                    const std::optional<std::string>& pipeline, std::string_view repo) {
    Strs tags;
    for (const auto& t : tags_in) tags.push_back(lower(t));
    const std::string low_repo = lower(repo);
    Strs names;
    for (const auto& f : files) names.push_back(lower(f));
    const bool umt5_repo = re_search("umt5", low_repo);
    const bool pipe_video = pipeline && std::ranges::find(kVideoPipes, *pipeline) != std::end(kVideoPipes);
    bool videoish = pipe_video || recognised_label(low_repo) || video_family_for(low_repo) != nullptr || umt5_repo;
    for (auto p : kVideoPipes) videoish = videoish || contains(tags, p);
    for (const auto& n : names) videoish = videoish || video_family_for(base_of(n)) != nullptr;
    if (!videoish) return Json();
    const auto dn = video_denoisers(files);
    if (!dn.empty()) {
        const VideoFamily* fam = video_family_for(base_of(dn[0]));
        const bool v22 = fam->label.find("2.2") != std::string::npos;
        return Json::object({{"type", Json("video")}, {"task", Json("video")}, {"runnable", Json(true)}, {"engine", Json("sdcpp")},
                             {"family", Json(fam->id)}, {"i2v", Json(fam->i2v)},
                             {"reason", Json(std::format("{} video weights: run locally with stable-diffusion.cpp (needs the {} VAE and the "
                                                         "UMT5-XXL text encoder; the Create page's Video tab downloads them).",
                                                         fam->label, v22 ? "Wan 2.2" : "Wan 2.1"))}});
    }
    if (umt5_repo)
        return Json::object({{"type", Json("unsupported")}, {"task", Json("video")}, {"runnable", Json(false)}, {"component", Json(true)},
                             {"reason", Json("UMT5-XXL text encoder: a companion file for the Wan video models (Create → Video).")}});
    Strs weights;
    for (const auto& n : names)
        if (ends_with_any(n, {".gguf", ".safetensors"})) weights.push_back(n);
    if (!weights.empty() && std::ranges::all_of(weights, [](const std::string& n) {
            return re_search(kComponent, base_of(n), true) || n.find("/vae/") != std::string::npos;
        }))
        return Json::object({{"type", Json("unsupported")}, {"task", Json("video")}, {"runnable", Json(false)}, {"component", Json(true)},
                             {"reason", Json("Companion files for video models (VAE / text encoder), used by the local video engine.")}});
    std::string label = recognised_label(low_repo).value_or("");
    if (label.empty())
        for (const auto& n : names)
            if (auto l = recognised_label(n)) { label = *l; break; }
    if (label.empty()) label = "Video";
    const bool pickle_only = !files.empty() && weights.empty() && std::ranges::any_of(names, [](const std::string& n) {
        return ends_with_any(n, {".ckpt", ".pt", ".pth", ".bin"});
    });
    const bool diffusers = std::ranges::any_of(names, [](const std::string& n) { return base_of(n) == "model_index.json"; });
    const std::string why = pickle_only ? "only pickle weights, which Astrala never loads"
                            : diffusers ? "a Diffusers / PyTorch layout"
                                        : "stable-diffusion.cpp documents this family, but Astrala has no tested recipe (companion files, "
                                          "defaults) for it yet";
    std::string tested;
    for (const auto& f : video_families()) tested += (tested.empty() ? "" : ", ") + f.label;
    return Json::object({{"type", Json("unsupported")}, {"task", Json("video")}, {"runnable", Json(false)}, {"engine", Json("sdcpp")},
                         {"reason", Json(std::format("Recognised: {} video model, not tested here: {}. Tested video models: {}.",
                                                     label, why, tested))}});
}

Json classify_image(const std::vector<std::string>& files, const Json& config, const std::vector<std::string>& tags_in,
                    const std::optional<std::string>& library, const std::optional<std::string>& pipeline, std::string_view repo) {
    (void)config;
    Strs tags;
    for (const auto& t : tags_in) tags.push_back(lower(t));
    Strs names, base_names, ggufs;
    for (const auto& f : files) {
        names.push_back(lower(f));
        base_names.push_back(base_of(names.back()));
        if (names.back().ends_with(".gguf")) ggufs.push_back(names.back());
    }
    const std::string low_repo = lower(repo);
    auto with_base = [](Json extra) {
        Json b = Json::object({{"vision", Json(false)}, {"audio", Json(false)}, {"embedding", Json(false)}});
        return merge(b, extra);
    };
    bool imagey = (pipeline && (*pipeline == "text-to-image" || *pipeline == "image-to-image")) ||
                  (library && (*library == "diffusers" || *library == "mflux"));
    for (auto t : kImageTags) imagey = imagey || contains(tags, t);
    const ImageFamily* fam = image_family_for(low_repo);
    if (fam == nullptr)
        for (const auto& n : names)
            if ((fam = image_family_for(n)) != nullptr) break;
    std::string joined = low_repo + " ";
    for (std::size_t i = 0; i < base_names.size(); ++i) joined += (i ? " " : "") + base_names[i];
    if (!ggufs.empty() && ((pipeline && *pipeline == "text-ranking") || contains(tags, "reranker") || re_search("rerank", joined)))
        return with_base(Json::object({{"type", Json("reranker")}, {"task", Json("reranker")}, {"runnable", Json(true)},
                                       {"engine", Json("llama.cpp")},
                                       {"reason", Json("GGUF reranker: serves /v1/rerank through llama.cpp (started on demand, stopped when idle).")}}));
    if (re_search(R"((^|[-_/])(pe|prompt[-_]?enhancer)([-_./]|$))", low_repo)) return Json();
    if (Json got = classify_video(files, tags, pipeline, repo); got.truthy()) return with_base(got);
    for (const auto& k : other_kinds()) {
        const bool pipe_hit = pipeline && std::ranges::find(k.pipes, std::string_view(*pipeline)) != k.pipes.end();
        bool tag_hit = false;
        for (auto p : k.pipes) tag_hit = tag_hit || contains(tags, p);
        if (pipe_hit || tag_hit || (re_search(k.pattern, low_repo) && ggufs.empty() && fam == nullptr)) {
            if (k.task == "ocr" && (!ggufs.empty() || contains(tags, "mlx") || (pipeline && *pipeline == "image-text-to-text")))
                continue;
            if (k.task == "music" && pipeline && *pipeline == "text-to-audio" && !re_search(k.pattern, low_repo)) continue;
            return with_base(Json::object({{"type", Json("unsupported")}, {"task", Json(k.task)}, {"runnable", Json(false)},
                                           {"reason", Json(std::format("Recognised: {} model. Not runnable here: {}", k.label, k.reason))}}));
        }
    }
    const auto dn = image_denoisers(files, repo);
    if (contains(base_names, "model_index.json") &&
        !(fam != nullptr && std::ranges::any_of(dn, [](const std::string& d) { return d.find('/') == std::string::npos; }))) {
        const bool mflux = (library && *library == "mflux") || low_repo.find("mflux") != std::string::npos || contains(tags, "mlx");
        const std::string why = mflux ? "MLX (mflux) weights; mflux is not installed because it would change the app's pinned packages."
                                      : "Diffusers (PyTorch) layout.";
        const std::string hint = fam != nullptr
                                     ? std::format(" A GGUF conversion of {} runs locally with stable-diffusion.cpp.", fam->label)
                                     : std::string(" Look for a GGUF or single-file conversion that stable-diffusion.cpp runs.");
        const bool edit = (fam != nullptr && fam->edit) || contains(tags, "image-editing") || low_repo.find("edit") != std::string::npos;
        return with_base(Json::object({{"type", Json("unsupported")}, {"task", Json("image")}, {"runnable", Json(false)},
                                       {"family", fam != nullptr ? Json(fam->id) : Json()}, {"edit", Json(edit)},
                                       {"reason", Json(std::format("Image-generation model: {}{}", why, hint))}}));
    }
    const bool looks_diffusion = imagey || fam != nullptr || !dn.empty();
    if (!looks_diffusion) {
        auto u = unconfigured(low_repo);
        if (!ggufs.empty() && u && (contains(tags, "gguf") || tags.empty()) && re_search(R"(image|flux|sdxl|sd3|diffusion)", low_repo))
            return with_base(Json::object({{"type", Json("unsupported")}, {"task", Json("image")}, {"runnable", Json(false)},
                                           {"edit", Json(u->second)}, {"engine", Json("sdcpp")},
                                           {"reason", Json(std::format("{} diffusion weights: stable-diffusion.cpp can run this family, but Astrala has no "
                                                                       "tested setup (text encoder, VAE, defaults) for it yet.", u->first))}}));
        return Json();
    }
    if (!ggufs.empty() && dn.empty() && fam == nullptr && !imagey) return Json();
    if (fam != nullptr && !dn.empty()) {
        const bool turbo = is_turbo(low_repo) || std::ranges::any_of(dn, [](const std::string& d) { return is_turbo(d); });
        std::string needs;
        for (const auto& pt : fam->parts)
            if (pt.required) needs += (needs.empty() ? "" : ", ") + pt.label;
        if (needs.empty()) needs = "nothing else";
        const std::string tested = fam->tested ? "" : " Recognised, not tested here: Astrala has a recipe from the engine's docs but no verified run.";
        const std::string how = fam->edit_mode == "ref"       ? " Edits images from a reference picture."
                                : fam->edit_mode == "img2img" ? " Image to image from a source picture."
                                                              : "";
        return with_base(Json::object({{"type", Json("image")}, {"task", Json("image")}, {"runnable", Json(true)}, {"engine", Json("sdcpp")},
                                       {"family", Json(fam->id)}, {"edit", Json(fam->edit)}, {"turbo", Json(turbo)},
                                       {"tested", Json(fam->tested)},
                                       {"reason", Json(std::format("{}{} diffusion weights: run locally with stable-diffusion.cpp (needs {}; {}).{}{}",
                                                                   fam->label, turbo ? " Turbo" : "", needs,
                                                                   fam->bundle.empty() ? "add them from the family's own repos"
                                                                                       : "Download fetches them too",
                                                                   how, tested))}}));
    }
    if (fam != nullptr)
        return with_base(Json::object({{"type", Json("unsupported")}, {"task", Json("image")}, {"runnable", Json(false)}, {"family", Json(fam->id)},
                                       {"component", Json(true)},
                                       {"reason", Json(std::format("Companion files for {} (VAE / text encoder / LoRA), used by the local image engine.", fam->label))}}));
    auto hit = unconfigured(low_repo);
    if (!hit)
        for (const auto& n : names)
            if ((hit = unconfigured(n))) break;
    const std::string label = hit ? hit->first : std::string("Image");
    const bool edit = hit ? hit->second : (low_repo.find("edit") != std::string::npos || contains(tags, "image-editing"));
    if (!ggufs.empty() || std::ranges::any_of(names, [](const std::string& n) { return n.ends_with(".safetensors"); }))
        return with_base(Json::object({{"type", Json("unsupported")}, {"task", Json("image")}, {"runnable", Json(false)}, {"edit", Json(edit)},
                                       {"engine", Json("sdcpp")},
                                       {"reason", Json(std::format("{} diffusion weights: stable-diffusion.cpp can run many such models, but Astrala has no "
                                                                   "tested setup (text encoder, VAE, defaults) for this one yet.", label))}}));
    return with_base(Json::object({{"type", Json("unsupported")}, {"task", Json("image")}, {"runnable", Json(false)}, {"edit", Json(edit)},
                                   {"reason", Json("Image-generation model without weights Astrala can run.")}}));
}

std::vector<std::string> snapshot_files(const std::string& snapshot) {
    std::vector<std::string> out;
    std::error_code ec;
    const std::filesystem::path root(snapshot);
    if (!std::filesystem::is_directory(root, ec)) return out;
    for (std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        const bool link = it->is_symlink(e2);
        if (link || it->is_regular_file(e2)) out.push_back(it->path().lexically_relative(root).generic_string());
        if (out.size() > 100'000) break;
    }
    std::ranges::sort(out);
    return out;
}

Json image_local_models(const Json& library_items) {
    const auto items = items_of(library_items, false);
    std::set<std::string> seen;
    std::vector<Json> out;
    const auto& fams = image_families();
    for (const auto& it : items) {
        if (it.raw["task"].string_or("") != "image") continue;
        for (const auto& rel : image_denoisers(it.files, it.repo)) {
            const ImageFamily* fam = image_family_for(rel);
            if (fam == nullptr) fam = image_family_for(it.repo);
            if (fam == nullptr) continue;
            const std::string mid = std::format("local::{}:{}", it.repo, rel);
            if (seen.contains(mid)) continue;
            seen.insert(mid);
            const std::string path = it.snapshot + "/" + rel;
            if (!exists(path)) continue;
            std::vector<Part> parts = fam->parts;
            if (!fam->llm_9b.empty() && re_search("9b", lower(rel)))
                for (auto& pt : parts)
                    if (pt.key == "llm") pt.patterns = fam->llm_9b;
            Json found_parts = Json::object();
            std::vector<std::pair<std::string, std::optional<std::string>>> found;
            Strs missing;
            for (const auto& pt : parts) {
                auto f = find_companion(items, pt.patterns);
                found.emplace_back(pt.key, f);
                if (f) found_parts.set(pt.key, Json(*f));
                if (pt.required && !f) missing.push_back(pt.label);
            }
            auto get = [&](std::string_view k) -> std::optional<std::string> {
                for (const auto& [key, v] : found)
                    if (key == k) return v;
                return std::nullopt;
            };
            const bool turbo = fam->turbo.is_object() && (is_turbo(it.repo) || is_turbo(rel));
            const std::string stem = path_stem(rel);
            const std::string quant = rel.ends_with(".gguf") ? stem.substr(stem.rfind('-') == std::string::npos ? 0 : stem.rfind('-') + 1) : stem;
            const bool edit = fam->edit && (fam->edit_mode != "ref" || fam->id != "qwen-image-2.1" || get("llm_vision").has_value());
            Json d = defaults_for(*fam, turbo);
            if (turbo)
                if (auto ns = named_steps(rel)) d.set("steps", Json(static_cast<long long>(*ns)));
            const std::string both = lower(it.repo + rel);
            const std::string label = std::format("{}{}{} · {}", fam->label,
                                                  turbo && both.find("turbo") != std::string::npos ? " Turbo" : "",
                                                  turbo && both.find("lightning") != std::string::npos ? " Lightning" : "", quant);
            Json entry = Json::object({{"id", Json(mid)}, {"repo", Json(it.repo)}, {"file", Json(rel)}, {"path", Json(path)},
                                       {"family", Json(fam->id)}, {"family_label", Json(fam->label)}, {"tested", Json(fam->tested)},
                                       {"label", Json(label)}, {"turbo", Json(turbo)}, {"vae", opt_json(get("vae"))},
                                       {"llm", opt_json(get("llm"))}, {"llm_vision", opt_json(get("llm_vision"))},
                                       {"parts", found_parts}, {"edit", Json(edit)},
                                       {"edit_mode", edit ? Json(fam->edit_mode) : Json()}, {"edit_only", Json(fam->edit_only)},
                                       {"ready", Json(missing.empty())}, {"missing", strs_json(missing)},
                                       {"size", Json(static_cast<long long>(file_size(path)))}, {"defaults", d},
                                       {"sizes", strs_json(fam->sizes)}});
            out.push_back(entry);
            for (const auto& var : fam->lora_variants) {
                if (turbo) continue;
                auto lora = find_companion(items, var.patterns);
                if (!lora) continue;
                Json v = entry;
                v.set("id", Json(std::format("{}#{}", mid, var.id)));
                v.set("label", Json(std::format("{} {} · {}", fam->label, var.label, quant)));
                v.set("turbo", Json(true));
                v.set("lora", Json(*lora));
                v.set("variant", Json(var.id));
                v.set("defaults", merge(entry["defaults"], var.defaults));
                out.push_back(std::move(v));
            }
        }
    }
    auto fam_index = [&](const Json& m) {
        for (std::size_t i = 0; i < fams.size(); ++i)
            if (fams[i].id == m["family"].str()) return i;
        return fams.size();
    };
    std::ranges::stable_sort(out, [&](const Json& a, const Json& b) {
        const auto ka = std::tuple(!a["ready"].bool_or(false), fam_index(a), !a["turbo"].bool_or(false), a["id"].str());
        const auto kb = std::tuple(!b["ready"].bool_or(false), fam_index(b), !b["turbo"].bool_or(false), b["id"].str());
        return ka < kb;
    });
    Json arr = Json::array();
    for (auto& e : out) arr.push_back(std::move(e));
    return arr;
}

Json video_local_models(const Json& library_items, const std::string& converted) {
    auto items = items_of(library_items, true);
    std::error_code ec;
    if (!converted.empty() && std::filesystem::is_directory(converted, ec)) {
        Item c;
        c.repo = "(converted)";
        c.snapshot = converted;
        c.files = snapshot_files(converted);
        c.companion = true;
        items.insert(items.begin(), std::move(c));
    }
    std::vector<Json> out;
    std::set<std::string> seen;
    for (const auto& it : items) {
        if (it.companion) continue;
        for (const auto& rel : video_denoisers(it.files)) {
            const VideoFamily* fam = video_family_for(base_of(rel));
            const std::string mid = std::format("local::{}:{}", it.repo, rel);
            const std::string path = it.snapshot + "/" + rel;
            if (seen.contains(mid) || !exists(path)) continue;
            seen.insert(mid);
            auto vae = find_first(items, fam->vae);
            auto t5 = find_first(items, fam->t5);
            std::optional<std::string> avae;
            if (!fam->audio_vae.empty()) avae = find_first(items, fam->audio_vae);
            std::optional<std::string> clipv, high;
            if (!fam->clip_vision.empty()) clipv = find_first(items, fam->clip_vision);
            if (fam->high_noise) high = high_noise_partner(items, it, rel, *fam);
            Strs missing;
            if (!vae) missing.emplace_back("VAE");
            if (!t5) missing.emplace_back("text encoder");
            if (!fam->audio_vae.empty() && !avae) missing.emplace_back("audio VAE");
            if (!fam->clip_vision.empty() && !clipv) missing.emplace_back("CLIP vision encoder");
            if (fam->high_noise && !high) missing.emplace_back("high-noise model");
            const std::string stem = path_stem(rel);
            const char sep = rel.ends_with(".gguf") ? '-' : '_';
            const auto cut = stem.rfind(sep);
            const std::string quant = cut == std::string::npos ? stem : stem.substr(cut + 1);
            out.push_back(Json::object({{"id", Json(mid)}, {"repo", Json(it.repo)}, {"file", Json(rel)}, {"path", Json(path)},
                                        {"family", Json(fam->id)}, {"label", Json(std::format("{} · {}", fam->label, quant))},
                                        {"vae", opt_json(vae)}, {"t5", opt_json(t5)}, {"audio_vae", opt_json(avae)},
                                        {"clip_vision", opt_json(clipv)}, {"high_noise", opt_json(high)},
                                        {"i2v", Json(fam->i2v)}, {"audio", Json(fam->audio)},
                                        {"frame_step", Json(static_cast<long long>(fam->frame_step))},
                                        {"ready", Json(missing.empty())}, {"missing", strs_json(missing)}, {"defaults", fam->defaults},
                                        {"sizes", strs_json(fam->sizes)}, {"size", Json(static_cast<long long>(file_size(path)))}}));
        }
    }
    const std::string first = video_families().front().id;
    std::ranges::stable_sort(out, [&](const Json& a, const Json& b) {
        return std::tuple(!a["ready"].bool_or(false), a["family"].str() != first, a["id"].str()) <
               std::tuple(!b["ready"].bool_or(false), b["family"].str() != first, b["id"].str());
    });
    Json arr = Json::array();
    for (auto& e : out) arr.push_back(std::move(e));
    return arr;
}

Json strip_keys(const Json& models, std::initializer_list<std::string_view> hide) {
    Json out = Json::array();
    for (const Json& m : models.items()) {
        Json c = m;
        for (auto k : hide) c.erase(k);
        out.push_back(std::move(c));
    }
    return out;
}

namespace {
Json bundle_json(const BundleFile& b) {
    return Json::object({{"repo", Json(b.repo)}, {"revision", Json(b.revision)}, {"path", Json(b.path)},
                         {"size", Json(static_cast<long long>(b.size))}, {"role", Json(b.role)}});
}
}   // namespace

Json image_bundle_status(const Json& library_items, std::string_view family) {
    std::map<std::string, std::set<std::string>> have;
    for (const Json& m : library_items.items())
        if (m["snapshot"].truthy())
            for (auto& f : snapshot_files(m["snapshot"].str())) have[m["repo"].str()].insert(std::move(f));
    Json out = Json::array();
    for (const auto& fam : image_families()) {
        if (!family.empty() && fam.id != family) continue;
        for (const auto& b : fam.bundle) {
            Json e = bundle_json(b);
            e.set("family", Json(fam.id));
            e.set("family_label", Json(fam.label));
            e.set("tested", Json(fam.tested));
            auto it = have.find(b.repo);
            e.set("installed", Json(it != have.end() && it->second.contains(b.path)));
            out.push_back(std::move(e));
        }
    }
    return out;
}

Json image_bundle_families() {
    Json out = Json::array();
    for (const auto& f : image_families()) {
        if (f.bundle.empty()) continue;
        std::int64_t size = 0;
        for (const auto& b : f.bundle) size += b.size;
        out.push_back(Json::object({{"id", Json(f.id)}, {"label", Json(f.label)}, {"tested", Json(f.tested)},
                                    {"edit_mode", f.edit_mode.empty() ? Json() : Json(f.edit_mode)},
                                    {"size", Json(static_cast<long long>(size))}}));
    }
    return out;
}

Json video_bundle_status(const Json& library_items) {
    std::map<std::string, std::set<std::string>> have;
    for (const Json& m : library_items.items())
        if (m["snapshot"].truthy())
            for (auto& f : snapshot_files(m["snapshot"].str())) have[lower(m["repo"].str())].insert(std::move(f));
    Json out = Json::array();
    for (const auto& fam : video_families())
        for (const auto& b : fam.bundle) {
            Json e = bundle_json(b);
            e.set("family", Json(fam.id));
            auto it = have.find(lower(b.repo));
            e.set("installed", Json(it != have.end() && it->second.contains(b.path)));
            out.push_back(std::move(e));
        }
    return out;
}

Json local_rerankers(const Json& library_items) {
    Json out = Json::array();
    for (const Json& m : library_items.items()) {
        if (m["task"].string_or("") != "reranker" || !m["snapshot"].truthy()) continue;
        for (const auto& rel : snapshot_files(m["snapshot"].str())) {
            const std::string l = lower(rel);
            if (l.ends_with(".gguf") && l.find("mmproj") == std::string::npos)
                out.push_back(Json::object({{"id", Json(std::format("local::{}:{}", m["repo"].str(), rel))}, {"repo", m["repo"]},
                                            {"path", Json(m["snapshot"].str() + "/" + rel)}}));
        }
    }
    return out;
}

}   // namespace astrala::feat_imagegen
