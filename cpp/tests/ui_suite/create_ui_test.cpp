// Ports of tests/ui/test_ui_create.py, tests/ui/test_ui_create_video.py and tests/ui/test_ui_create_audio.py
// (Playwright) onto the C++ CDP kit (uikit.hpp): the Create page in local mode.
// * Images: the fake sd-cli (the HTTP kit's astrala-fake-sd-cli) and a fake Hugging Face cache in <data>/models/hub
//   with the image families' bundles (the list of cpp/tests/integration_suite/test_imagegen_server.cpp): generate two
//   images with live progress, open one, reuse its prompt, delete it; the setup card when nothing is ready; the model
//   picker groups families, Z-Image then image to image with SD 1.5, the per-family download list.
// * Video: the fake `sd-cli -M vid_gen` (astrala-fake-sd-video) and the Wan bundles: generate a clip with progress,
//   poster, play it, reuse the prompt, a clip from an uploaded first frame, delete; the setup card.
// * Music: acestep.cpp's ace-lm and ace-synth faked by astrala-fake-audio-engine (cpp/tests/feat_audio3d/fake_engine.cpp)
//   and the pinned ACE-Step 1.5 snapshot with placeholder GGUF files: a song with lyrics, then delete it.
// The engine is found as `astrala-engine <tool> ...` in $ASTRALA_ENGINES_DIR (platform::engine_command): the fake is
// copied there as a regular executable. For music the fake decides by its program name, so astrala-engine there is a
// two-line /bin/sh dispatcher that runs the copy named after its first argument.
// Deliberate differences: the models live in the app's own <data>/models/hub (HF_HUB_CACHE / ASTRALA_SDCPP_BIN are
// gone, NOPY.md); the speech tabs of test_generate_view_reuse_delete and the speech / voice parts of test_audio_tab are
// dropped (text-to-speech and voice cloning were removed); the first frame is a 64x32 PNG drawn by the page's canvas
// (astrala.imagegen.tiny_png in Python); the music item says "music" where the Python song item said "song";
// screenshots go to the scratch folder.
#ifdef UI_HAVE_KIT
#include "ui2_support.hpp"

using namespace ui2;

namespace {

const std::vector<std::pair<std::string, std::string>> IMAGE_BUNDLE{
    {"unsloth/Qwen-Image-2.1-Turbo-GGUF", "qwen-image-2.1-turbo-Q8_0.gguf"},
    {"Comfy-Org/Qwen-Image-2.1", "vae/qwen_image_2.1_vae_bf16.safetensors"},
    {"Qwen/Qwen3-VL-8B-Instruct-GGUF", "Qwen3VL-8B-Instruct-Q8_0.gguf"},
    {"Qwen/Qwen3-VL-8B-Instruct-GGUF", "mmproj-Qwen3VL-8B-Instruct-F16.gguf"},
    {"leejet/Z-Image-Turbo-GGUF", "z_image_turbo-Q3_K.gguf"},
    {"unsloth/Qwen3-4B-GGUF", "Qwen3-4B-Q4_K_M.gguf"},
    {"Comfy-Org/z_image_turbo", "split_files/vae/ae.safetensors"},
    {"leejet/FLUX.2-klein-4B-GGUF", "flux-2-klein-4b-Q4_0.gguf"},
    {"Comfy-Org/flux2-klein-4B", "split_files/vae/flux2-vae.safetensors"},
    {"stabilityai/stable-diffusion-xl-base-1.0", "sd_xl_base_1.0.safetensors"},
    {"madebyollin/sdxl-vae-fp16-fix", "sdxl_vae.safetensors"},
    {"ByteDance/SDXL-Lightning", "sdxl_lightning_4step_lora.safetensors"},
    {"stable-diffusion-v1-5/stable-diffusion-v1-5", "v1-5-pruned-emaonly.safetensors"},
    {"leejet/FLUX.1-schnell-gguf", "flux1-schnell-q4_k.gguf"},   // T5-XXL / CLIP-L missing: not ready
    {"QuantStack/FLUX.1-Kontext-dev-GGUF", "flux1-kontext-dev-Q4_K_M.gguf"},
    {"QuantStack/Qwen-Image-GGUF", "Qwen_Image-Q4_K_M.gguf"},
    {"Comfy-Org/Qwen-Image_ComfyUI", "split_files/vae/qwen_image_vae.safetensors"},
    {"unsloth/Qwen2.5-VL-7B-Instruct-GGUF", "Qwen2.5-VL-7B-Instruct-Q4_K_M.gguf"}};

const std::vector<std::pair<std::string, std::string>> VIDEO_BUNDLE{
    {"QuantStack/Wan2.2-TI2V-5B-GGUF", "Wan2.2-TI2V-5B-Q8_0.gguf"},
    {"Comfy-Org/Wan-2.2", "split_files/vae/wan2.2_vae.safetensors"},
    {"Comfy-Org/Wan-2.1", "split_files/diffusion_models/wan2.1_t2v_1.3B_fp16.safetensors"},
    {"Comfy-Org/Wan-2.1", "split_files/vae/wan_2.1_vae.safetensors"},
    {"city96/umt5-xxl-encoder-gguf", "umt5-xxl-encoder-Q8_0.gguf"}};

void put_bundle(const fs::path& data, const std::vector<std::pair<std::string, std::string>>& bundle) {
    std::map<std::string, std::vector<std::string>> by_repo;
    for (const auto& [repo, file] : bundle) by_repo[repo].push_back(file);
    for (const auto& [repo, files] : by_repo) hub_files(data / "models" / "hub", repo, files, "fake weights ");
}

const Json& create_settings() {
    static const Json s = Json::object({{"tools_enabled", false}, {"preload_on_open", false}});
    return s;
}

// A local server with `engine` installed as astrala-engine and the bundle in its hub (none when bundle is empty).
struct CreateServer {
    Local l;
    bool ok;
    CreateServer(std::string_view name, const fs::path& engine, const std::vector<std::pair<std::string, std::string>>& bundle)
        : l(name, create_settings()), ok(install_exe(engine, l.engines, "astrala-engine")) {
        put_bundle(l.srv.data(), bundle);
        ok = ok && l.start();
    }
};

void open_create(Browser& b, const std::string& base, int width = 1280, int height = 860, std::string_view scheme = "light") {
    REQUIRE(b.new_page({.width = width, .height = height, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(base + "/?nosplash#/create"));
}

// Playwright locator.input_value() / select_option(css >> nth=i).
std::string value_of(Browser& b, std::string_view css) { return jstr(b.eval(std::format("document.querySelector({})?.value ?? ''", js(css)))); }
bool select_nth(Browser& b, std::string_view css, int nth, std::string_view value) {
    return b.eval(std::format("(() => {{ const s = document.querySelectorAll({})[{}]; if (!s || ![...s.options].some((o) => o.value === {})) return false;"
                              " s.value = {}; s.dispatchEvent(new Event('input', {{bubbles: true}})); s.dispatchEvent(new Event('change', {{bubbles: true}})); return true; }})()",
                              js(css), nth, js(value), js(value)))
        .truthy();
}
std::string option_value(Browser& b, std::string_view css) {
    return jstr(b.eval(std::format("document.querySelector({})?.value ?? ''", js(css))));
}

void confirm_delete(Browser& b) {
    // the question opens over the picture's own dialog, whose Delete button must not be pressed a second time
    CHECK(b.wait_js("(() => { const d = [...document.querySelectorAll('.dialog')].pop(); return d && !d.classList.contains('create-dialog'); })()", 10s));
    CHECK(b.click_js("(() => { const d = [...document.querySelectorAll('.dialog')].pop(); return d && [...d.querySelectorAll('button')].find((x) => x.innerText.includes('Delete')); })()"));
}

void generate_view_reuse_delete(int width, std::string_view scheme) {
    CreateServer s(std::format("imagegen-ui-{}-{}", width, scheme), kit_tool("fake-sd-cli"), IMAGE_BUNDLE);
    REQUIRE(s.ok);
    Browser b;
    REQUIRE(b.ok());
    open_create(b, s.l.srv.base(), width, 860, scheme);
    REQUIRE(b.wait_visible("#page-create:not([hidden]) .create-prompt", 10s));
    CHECK(b.fill("#page-create .create-prompt", "a lighthouse on a cliff at dusk"));
    CHECK(select_nth(b, "#page-create .create-controls select", 2, "2"));   // two images
    CHECK(b.click_role("button", "Generate", false, "#page-create"));
    CHECK(b.wait_visible("#page-create .create-job", 8s));
    (void)b.screenshot(shot(std::format("create-progress-{}-{}.png", width, scheme)));
    CHECK(b.wait_js("document.querySelectorAll('#page-create .create-tile').length >= 2", 30s));
    CHECK(uikit::count_is([&] { return b.count("#page-create .create-tile"); }, 2));
    CHECK(trim(b.inner_text("#page-create .create-gal-head")).ends_with("2"));
    (void)b.screenshot(shot(std::format("create-gallery-{}-{}.png", width, scheme)));
    CHECK(b.click("#page-create .create-thumb"));
    REQUIRE(b.wait_visible(".dialog.create-dialog", 5s));
    CHECK(b.inner_text(".dialog.create-dialog").contains("lighthouse"));
    (void)b.screenshot(shot(std::format("create-dialog-{}-{}.png", width, scheme)));
    CHECK(b.click_role("button", "Reuse prompt", false, ".dialog.create-dialog"));
    CHECK_EQ(value_of(b, "#page-create .create-prompt"), std::string("a lighthouse on a cliff at dusk"));
    CHECK(b.click("#page-create .create-thumb"));
    REQUIRE(b.wait_visible(".dialog.create-dialog", 5s));
    CHECK(b.click_role("button", "Delete", false, ".dialog.create-dialog"));
    b.wait_ms(300);
    confirm_delete(b);
    CHECK(b.wait_js("document.querySelectorAll('#page-create .create-tile').length === 1", 20s));
    CHECK(report(b.errors()));
}

}   // namespace

// ---------------------------------------------------------------- tests/ui/test_ui_create.py

TEST(ui_create_test_generate_view_reuse_delete_1280_light) { generate_view_reuse_delete(1280, "light"); }
TEST(ui_create_test_generate_view_reuse_delete_390_dark) { generate_view_reuse_delete(390, "dark"); }

TEST(ui_create_test_setup_card_when_nothing_is_ready) {
    CreateServer s("imagegen-ui-empty", kit_tool("fake-sd-cli"), {});
    REQUIRE(s.ok);
    Browser b;
    REQUIRE(b.ok());
    open_create(b, s.l.srv.base());
    REQUIRE(b.wait_visible("#page-create .create-setup", 10s));
    const std::string text = b.inner_text("#page-create");
    CHECK(text.contains("No image model is ready") && text.contains("Download Qwen-Image 2.1 Turbo"));   // local mode: the owner is admin
    const Json ids = b.eval("[...document.querySelectorAll('#page-create .create-family')].map((e) => e.getAttribute('data-family'))");
    std::set<std::string> fams;
    for (const auto& i : ids.items()) fams.insert(i.str());
    for (const char* f : {"qwen-image-2.1", "z-image", "flux1-schnell", "flux2-klein", "sdxl", "sd1"}) {
        if (!fams.contains(f)) std::fputs(std::format("  no family {}\n", f).c_str(), stderr);
        CHECK(fams.contains(f));
    }
    const std::string z = "#page-create .create-family[data-family=\"z-image\"]";
    CHECK(b.inner_text(z).contains("Qwen3-4B-Q4_K_M.gguf"));
    CHECK(uikit::count_is([&] { return b.count_role("button", "Download", false, z); }, 1));
    (void)b.screenshot(shot("create-setup.png"));
    CHECK(report(b.errors()));
}

TEST(ui_create_test_model_picker_groups_families) {
    CreateServer s("imagegen-ui-picker", kit_tool("fake-sd-cli"), IMAGE_BUNDLE);
    REQUIRE(s.ok);
    Browser b;
    REQUIRE(b.ok());
    open_create(b, s.l.srv.base(), 390, 860, "dark");
    REQUIRE(b.wait_visible("#page-create:not([hidden]) .create-model", 10s));
    const Json labels = b.eval("[...document.querySelectorAll('#page-create .create-model optgroup')].map((g) => g.getAttribute('label'))");
    std::set<std::string> ls;
    for (const auto& l : labels.items()) ls.insert(l.str());
    CHECK(labels.size() > 0 && labels[0].str() == "Qwen-Image 2.1");
    for (const char* l : {"Z-Image", "FLUX.2 klein", "SDXL", "Stable Diffusion 1.5 (not tested)", "FLUX.1 schnell", "FLUX.1 Kontext (not tested)"}) {
        if (!ls.contains(l)) std::fputs(std::format("  no group {} in {}\n", l, labels.dump()).c_str(), stderr);
        CHECK(ls.contains(l));
    }
    auto first_option = [&](std::string_view group) {
        return std::format("#page-create .create-model optgroup[label=\"{}\"] option", group);
    };
    CHECK(b.eval(std::format("(() => {{ const o = document.querySelector({}); return !!o && o.disabled && o.innerText.includes('missing'); }})()",
                             js(first_option("FLUX.1 schnell")))).truthy());
    const std::string z = option_value(b, first_option("Z-Image"));
    CHECK(b.select_option("#page-create .create-model", z));
    CHECK_EQ(value_of(b, "#page-create .create-controls input[aria-label=Steps]"), std::string("8"));
    const std::string light = jstr(b.eval("[...document.querySelectorAll('#page-create .create-model option')].find((o) => o.innerText.includes('Lightning'))?.value ?? ''"));
    CHECK(b.select_option("#page-create .create-model", light));
    CHECK(b.eval("document.querySelector('#page-create .create-controls input[aria-label=Steps]')?.disabled === true").truthy());
    CHECK(b.eval(std::format("document.querySelector({})?.disabled === true", js(first_option("FLUX.1 Kontext (not tested)")))).truthy());
    const std::string q1 = option_value(b, first_option("Qwen-Image (v1) (not tested)"));
    CHECK(b.select_option("#page-create .create-model", q1));
    CHECK(b.inner_text("#page-create .create-note").contains("Not tested here"));
    (void)b.screenshot(shot("create-picker-390-dark.png"));
    // generate with Z-Image, then image to image from the result with SD 1.5
    CHECK(b.select_option("#page-create .create-model", z));
    CHECK(b.fill("#page-create .create-prompt", "a red bicycle"));
    CHECK(select_nth(b, "#page-create .create-controls select", 1, "512x512"));
    CHECK(b.click_role("button", "Generate", false, "#page-create"));
    CHECK(b.wait_visible("#page-create .create-tile", 30s));
    const std::string sd1 = option_value(b, first_option("Stable Diffusion 1.5 (not tested)"));
    CHECK(b.select_option("#page-create .create-model", sd1));
    CHECK(b.click("#page-create .create-thumb"));
    REQUIRE(b.wait_visible(".dialog.create-dialog", 5s));
    CHECK(b.click_role("button", "Edit", false, ".dialog.create-dialog"));
    CHECK(b.wait_js("(document.querySelector('#page-create .create-source')?.innerText || '').includes('Image to image')", 5s));
    CHECK(b.fill("#page-create .create-strength input", "0.4"));
    CHECK(b.click_role("button", "Generate", false, "#page-create"));
    CHECK(b.wait_js("document.querySelectorAll('#page-create .create-tile').length >= 2", 30s));
    // admin: the per-family download list
    CHECK(b.click_role("button", "More models", false, "#page-create"));
    REQUIRE(b.wait_visible(".dialog.create-setup-dialog", 5s));
    CHECK(uikit::count_is([&] { return b.count_text(".dialog.create-setup-dialog .create-family[data-family=\"sdxl\"]", "Downloaded"); }, 1));
    CHECK_EQ(b.eval("document.querySelectorAll('.dialog.create-setup-dialog .create-family[data-family=\"flux1-schnell\"] button').length").int_or(-1), 1);
    (void)b.screenshot(shot("create-families-390-dark.png"));
    CHECK(report(b.errors()));
}

// ---------------------------------------------------------------- tests/ui/test_ui_create_video.py

namespace {

constexpr std::string_view FIRST_FRAME =
    "(async () => { const c = document.createElement('canvas'); c.width = 64; c.height = 32; const g = c.getContext('2d');"
    " g.fillStyle = 'rgb(30, 120, 200)'; g.fillRect(0, 0, 64, 32); const blob = await new Promise((r) => c.toBlob(r, 'image/png'));"
    " const el = document.querySelector('#page-create .create-video input[type=file]'); const dt = new DataTransfer();"
    " dt.items.add(new File([blob], 'first.png', {type: 'image/png'})); el.files = dt.files;"
    " el.dispatchEvent(new Event('input', {bubbles: true})); el.dispatchEvent(new Event('change', {bubbles: true})); return true; })()";

void generate_play_first_frame_delete(int width, std::string_view scheme) {
    CreateServer s(std::format("videogen-ui-{}-{}", width, scheme), kit_tool("fake-sd-video"), VIDEO_BUNDLE);
    REQUIRE(s.ok);
    Browser b;
    REQUIRE(b.ok());
    open_create(b, s.l.srv.base(), width, 860, scheme);
    CHECK(b.click_role("tab", "Video", false, {}, 10s));
    const std::string prompt = "#page-create .create-video .create-prompt";
    REQUIRE(b.wait_visible(prompt, 10s));
    CHECK(b.fill(prompt, "a paper boat drifting under hanging lanterns"));
    CHECK(b.fill("#page-create .create-video input[aria-label='Frames']", "9"));
    CHECK(b.fill("#page-create .create-video input[aria-label='Steps']", "12"));
    CHECK(b.click_role("button", "Generate", false, "#page-create .create-video"));
    CHECK(b.wait_visible("#page-create .create-video .create-job", 8s));
    CHECK(b.wait_js("/step \\d+ of 12/.test(document.querySelector('#page-create .create-job')?.innerText || '')", 15s));
    CHECK(b.inner_text("#page-create .create-video .create-job").contains("%"));
    (void)b.screenshot(shot(std::format("create-video-progress-{}-{}.png", width, scheme)));
    CHECK(b.wait_visible("#page-create .vid-tile", 30s));
    CHECK(trim(b.inner_text("#page-create .create-video .create-gal-head")).ends_with("1"));
    CHECK(b.wait_js("(() => { const i = document.querySelector('#page-create .vid-thumb img'); return !!i && i.complete && i.naturalWidth > 0; })()", 5s));   // poster
    CHECK(b.click("#page-create .vid-thumb"));
    REQUIRE(b.wait_visible(".dialog.create-dialog", 5s));
    const std::string dlg = b.inner_text(".dialog.create-dialog");
    CHECK(dlg.contains("paper boat") && dlg.contains("9 frames"));
    CHECK(b.wait_js("(() => { const v = document.querySelector('.dialog.create-dialog video'); return v && v.readyState >= 2 && v.videoWidth > 0; })()", 10s));
    (void)b.screenshot(shot(std::format("create-video-dialog-{}-{}.png", width, scheme)));
    CHECK(b.click_role("button", "Reuse prompt", false, ".dialog.create-dialog"));
    CHECK_EQ(value_of(b, prompt), std::string("a paper boat drifting under hanging lanterns"));
    // image to video: an uploaded first frame
    CHECK(b.wait_js("!!document.querySelector('#page-create .create-video input[type=file]')", 5s));
    CHECK(b.eval(FIRST_FRAME).truthy());
    CHECK(b.wait_visible("#page-create .vid-first img", 5s));
    CHECK(b.fill("#page-create .create-video input[aria-label='Frames']", "5"));
    CHECK(b.click_role("button", "Generate", false, "#page-create .create-video"));
    CHECK(b.wait_js("document.querySelectorAll('#page-create .vid-tile').length >= 2", 30s));
    // delete the newest
    CHECK(b.click("#page-create .vid-thumb"));
    REQUIRE(b.wait_visible(".dialog.create-dialog", 5s));
    CHECK(b.click_role("button", "Delete", false, ".dialog.create-dialog"));
    b.wait_ms(300);
    confirm_delete(b);
    CHECK(b.wait_js("document.querySelectorAll('#page-create .vid-tile').length === 1", 20s));
    if (width < 600) CHECK(no_horizontal_overflow(b));
    CHECK(report(b.errors()));
}

}   // namespace

TEST(ui_create_video_test_generate_play_first_frame_delete_1280_light) { generate_play_first_frame_delete(1280, "light"); }
TEST(ui_create_video_test_generate_play_first_frame_delete_390_dark) { generate_play_first_frame_delete(390, "dark"); }

TEST(ui_create_video_test_setup_card_when_nothing_is_ready) {
    CreateServer s("videogen-ui-empty", kit_tool("fake-sd-video"), {});
    REQUIRE(s.ok);
    Browser b;
    REQUIRE(b.ok());
    open_create(b, s.l.srv.base());
    CHECK(b.click_role("tab", "Video", false, {}, 10s));
    REQUIRE(b.wait_visible("#page-create .create-setup", 10s));
    const std::string text = b.inner_text("#page-create");
    CHECK(text.contains("No video model is ready") && text.contains("Download Wan 2.2 TI2V 5B"));   // local mode: the owner is admin
    (void)b.screenshot(shot("create-video-setup.png"));
    CHECK(report(b.errors()));
}

// ---------------------------------------------------------------- tests/ui/test_ui_create_audio.py (music only)

#ifdef UI_FAKE_AUDIO_ENGINE
namespace {
void audio_tab(int width, std::string_view scheme) {
    Local l(std::format("audiogen-ui-{}-{}", width, scheme), create_settings());
    REQUIRE(install_exe(UI_FAKE_AUDIO_ENGINE, l.engines, "ace-lm") && install_exe(UI_FAKE_AUDIO_ENGINE, l.engines, "ace-synth"));
    write_text(l.engines / "astrala-engine", "#!/bin/sh\nd=$(dirname \"$0\"); t=\"$1\"; shift; exec \"$d/$t\" \"$@\"\n");
    std::error_code ec;
    fs::permissions(l.engines / "astrala-engine", fs::perms::owner_all, ec);
    const fs::path snap = l.srv.data() / "models" / "hub" / "models--Serveurperso--ACE-Step-1.5-GGUF" / "snapshots" / "666ac70204440867d8c01ba4b119cc79c95b370a";
    for (const char* f : {"acestep-5Hz-lm-4B-Q8_0.gguf", "Qwen3-Embedding-0.6B-Q8_0.gguf", "acestep-v15-turbo-Q8_0.gguf", "vae-BF16.gguf"})
        write_text(snap / f, std::string("GGUF\x03\0\0\0", 8));
    REQUIRE(l.start());
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = 900, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(l.srv.base() + "/?nosplash#/create"));
    CHECK(b.click_role("tab", "Music", false, {}, 10s));
    REQUIRE(b.wait_visible("#page-create .cra textarea[aria-label=\"Music description\"]", 10s));
    // a song with lyrics
    CHECK(b.fill("#page-create .cra textarea[aria-label=\"Music description\"]", "warm acoustic folk, soft vocals"));
    CHECK(b.click_role("button", "[chorus]", false, "#page-create .cra"));
    CHECK(b.eval("(() => { const t = document.querySelector('#page-create .cra textarea[aria-label=\"Lyrics\"]'); t.focus();"
                 " t.selectionStart = t.selectionEnd = t.value.length; return document.activeElement === t; })()").truthy());   // press("End")
    (void)b.command("Input.insertText", Json::object({{"text", "sing it home"}}));
    // The tag chips are acestep.cpp's section tags ([Chorus], kLyricTags in feat_audio3d/audiogen.cpp); the Python app's
    // were lower-case ([chorus]). The button name matches either way (case-insensitive), the inserted text is the chip's.
    CHECK(value_of(b, "#page-create .cra textarea[aria-label=\"Lyrics\"]").contains("[Chorus]\nsing it home"));
    CHECK(b.fill("#page-create .cra input[aria-label=\"Duration in seconds\"]", "6"));
    CHECK(b.click_role("button", "Generate", false, "#page-create .cra"));
    CHECK(b.wait_visible("#page-create .cra .cra-item", 20s));
    CHECK(b.inner_text("#page-create .cra .cra-item").contains("song"));   // a piece with lyrics is a song (Python: "song" in ...)
    CHECK(jstr(b.eval("document.querySelector('#page-create .cra .cra-item audio')?.getAttribute('src') || ''")).starts_with("/api/audiogen/items/"));
    (void)b.screenshot(shot(std::format("create-audio-music-{}-{}.png", width, scheme)));
    // delete it
    CHECK(b.click_role("button", "Delete", false, "#page-create .cra .cra-item"));
    b.wait_ms(300);
    confirm_delete(b);
    CHECK(b.wait_detached("#page-create .cra .cra-item", 5s));
    CHECK(report(b.errors()));
}
}   // namespace

TEST(ui_create_audio_test_audio_tab_1280_light) { audio_tab(1280, "light"); }
TEST(ui_create_audio_test_audio_tab_390_dark) { audio_tab(390, "dark"); }
#endif
#endif
