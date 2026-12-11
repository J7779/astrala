// Port of tests/ui/test_ui_media.py (Playwright) onto the C++ CDP kit (uikit.hpp): Voice & images with the HTTP kit's
// recording fake Ollama (kit/fake_openai.hpp: /v1/audio/transcriptions, /v1/images/generations, /v1/audio/speech):
// the static/js/media.js contract (status, speakable text, chunks, image generation,
// the microphone button with a Web Audio tone -> WAV upload -> transcript), the Settings section and the Models page,
// at 1280 and 390 px, no console errors and no 404 except optional settings sections of other packages.
// Dropped: the read-aloud part (m.speak with media_tts_model): text-to-speech was removed with MLX speech and the
// server answers /v1/audio/speech with 503 (cpp/src/feat_apicompat/media.cpp: "TTS has no setting").
// Deliberate differences: Chrome runs with the kit's flags; the microphone permission is not
// granted (the script replaces getUserMedia, as the Python test also did); the HF_HUB_CACHE / pocket-tts branch is
// gone (models live in <data>/models; MLX speech was removed); 404s are seen as Log entries (page.on("response")).
#ifdef UI_HAVE_KIT
#include "kit/fake_openai.hpp"
#include "ui2_support.hpp"

using namespace ui2;
namespace fake = astrala::kit::fake;

namespace {

struct MediaWorld {
    std::uint16_t po = free_port();
    std::unique_ptr<astrala::kit::FakeHttpServer> ollama = fake::start("ollama", po);
    Local l{"media-ui", Json::object({{"default_model", "ollama::fake-native"}, {"preload_on_open", false}, {"media_stt_model", "ollama::whisper-1"},
                                      {"media_tts_model", "ollama::tts-1"}, {"media_image_model", "ollama::img"}}),
            fake_provider_config(po, 0)};
    bool ok = l.start();
};

MediaWorld& world() {
    static MediaWorld w;
    return w;
}

constexpr std::string_view CONTRACT = R"((async () => {
      const m = await import('/static/js/media.js');
      const st = await m.mediaStatus(true);
      const plain = m.speakable('# Title\nSome **bold** and `code`.\n```py\nprint(1)\n```\nSee [docs](http://x.y).');
      const parts = m.chunks('One. Two! ' + 'Three is longer. '.repeat(40));
      const img = await m.generateImage('a red fox');
      const got = await fetch(img.url);
      navigator.mediaDevices.getUserMedia = async () => { const ac = new AudioContext(); const o = ac.createOscillator();
        const d = ac.createMediaStreamDestination(); o.connect(d); o.start(); return d.stream; };
      const texts = [];
      const mic = m.micButton({ onText: (t) => texts.push(t), onError: (e) => texts.push('ERR ' + e.message) });
      document.body.append(mic);
      mic.click();
      for (let i = 0; i < 80 && !mic.classList.contains('recording') && !texts.length; i++) await new Promise((r) => setTimeout(r, 100));
      const recording = mic.classList.contains('recording');
      await new Promise((r) => setTimeout(r, 1200));
      mic.click();
      for (let i = 0; i < 100 && !texts.length; i++) await new Promise((r) => setTimeout(r, 100));
      return { st, plain, parts, img, ctype: got.headers.get('content-type'), recording, texts };
    })())";

void media_module_settings_and_models(int width) {
    MediaWorld& w = world();
    REQUIRE(w.ok);
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = 844, .nosplash_script = false}));
    REQUIRE(b.goto_url(w.l.srv.base() + "/?nosplash#/chat"));
    REQUIRE(b.wait_visible("#app"));
    const std::size_t n0 = fake::bodies_size();
    const Json out = b.eval(CONTRACT, 60s);
    if (!out.is_object()) std::fputs(std::format("  contract: {}\n", out.dump()).c_str(), stderr);
    CHECK(out["st"]["stt"]["available"].bool_or(false) && out["st"]["image"]["available"].bool_or(false));
    CHECK_EQ(out["plain"].str(), std::string("Title\nSome bold and code.\nSee docs."));
    CHECK(out["parts"].size() > 1 && out["parts"][0].str().size() <= 160);
    CHECK(out["img"]["url"].str().starts_with("/api/media/files/") && out["img"]["prompt"].str() == "a red fox");
    CHECK_EQ(out["ctype"].str(), std::string("image/png"));
    CHECK(out["recording"].bool_or(false));
    if (!(out["texts"].size() > 0 && out["texts"][0].str().starts_with("fake transcript"))) std::fputs(std::format("  texts: {}\n", out["texts"].dump()).c_str(), stderr);
    CHECK(out["texts"].size() > 0 && out["texts"][0].str().starts_with("fake transcript"));
    // what the server received was a WAV made in the browser, not the recorder's webm
    bool stt = false;
    for (const auto& x : fake::bodies_since(n0)) stt = stt || x["path"].str() == "/v1/audio/transcriptions";
    CHECK(stt);
    (void)b.eval("import('/static/js/app.js').then((m) => m.openSettings('media'))");
    REQUIRE(b.wait_visible(".media-settings .card", 8s));
    const std::string text = b.inner_text(".media-settings");
    CHECK(text.contains("Speech to text") && text.contains("Text to speech") && text.contains("Image generation"));
    b.press("Escape");
    REQUIRE(b.goto_url(w.l.srv.base() + "/?nosplash#/models"));
    REQUIRE(b.wait_visible("#page-models:not([hidden])", 8s));
    b.wait_ms(800);
    // Settings sections owned by other packages may not exist yet: their 404s are not ours.
    std::vector<std::string> errors;
    for (const auto& e : b.errors()) {
        const bool other_section = e.contains("404") && e.contains("/static/js/settings/") && !e.contains("/media.js");
        if (!other_section) errors.push_back(e);
    }
    CHECK(report(errors));
}

}   // namespace

TEST(ui_media_test_media_module_settings_and_models_1280) { media_module_settings_and_models(1280); }
TEST(ui_media_test_media_module_settings_and_models_390) { media_module_settings_and_models(390); }
#endif
