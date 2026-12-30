// Port of tests/ui/test_ui_chat_audio.py (Playwright) onto the C++ CDP kit (uikit.hpp): audio input in the chat
// composer with the HTTP kit's recording fake Ollama / LM Studio (kit/fake_openai.hpp, the C++ port of
// tests/fake_openai_server.py with its BODIES): attach a generated WAV, send, see the player, the transcript and
// the reply; the voice recorder driven by a fake MediaStream (an oscillator, no microphone): record + attach, cancel,
// the length cap, then send the voice message.
// Deliberate differences: the WAV is attached with a DataTransfer (set_input_files with a buffer); the fake
// microphone script is installed with Page.addScriptToEvaluateOnNewDocument (context.add_init_script); Chrome runs
// with the kit's flags (no --autoplay-policy switch: nothing here plays audio); screenshots go to the scratch folder.
#ifdef UI_HAVE_KIT
#include <regex>

#include "kit/fake_openai.hpp"
#include "ui2_support.hpp"

using namespace ui2;
namespace fake = astrala::kit::fake;

namespace {

constexpr std::string_view FAKE_MIC = R"((() => {
  window.__micCalls = 0;
  const fake = async () => {
    window.__micCalls++;
    const ctx = new AudioContext();
    const osc = ctx.createOscillator(); osc.frequency.value = 330;
    const dest = ctx.createMediaStreamDestination(); osc.connect(dest); osc.start();
    return dest.stream;
  };
  Object.defineProperty(navigator, 'mediaDevices', { value: { getUserMedia: fake }, configurable: true });
})();)";

struct AudioWorld {
    std::uint16_t po = free_port(), pl = free_port();
    std::unique_ptr<astrala::kit::FakeHttpServer> ollama = fake::start("ollama", po), lmstudio = fake::start("lmstudio", pl);
    Local l{"audioin-ui", Json::object({{"default_model", "ollama::fake-native"}, {"tools_enabled", false}, {"preload_on_open", false},
                                        {"media_stt_model", "ollama::whisper-1"}}),
            fake_provider_config(po, pl)};
    bool ok = l.start();
};

AudioWorld& world() {
    static AudioWorld w;
    return w;
}

void open_chat(Browser& b, int width = 1280, std::string_view scheme = "light") {
    REQUIRE(world().ok);
    REQUIRE(b.new_page({.width = width, .height = 844, .scheme = std::string(scheme), .nosplash_script = false}));
    (void)b.command("Page.addScriptToEvaluateOnNewDocument", Json::object({{"source", FAKE_MIC}}));
    REQUIRE(b.goto_url(world().l.srv.base() + "/?nosplash#/chat"));
    REQUIRE(b.wait_visible("#composer-input"));
}

bool chip_named(Browser& b, std::string_view regex, std::chrono::milliseconds timeout = 15s) {
    return b.wait_js(std::format("[...document.querySelectorAll('.ai-chip:not(.pending) .ai-name')].some((e) => new RegExp({}).test(e.innerText))", js(regex)), timeout);
}

void attach_wav_send_player_and_reply(int width, std::string_view scheme) {
    Browser b;
    REQUIRE(b.ok());
    open_chat(b, width, scheme);
    REQUIRE(set_file(b, "#page-chat input[type=file]", "question.wav", "audio/wav", wav(1.2, 16000, 440, 8000.0 / 32767.0)));
    REQUIRE(chip_named(b, "^question\\.wav$"));
    CHECK(b.inner_text(".ai-chip").contains("0:01"));
    CHECK(b.fill("#composer-input", "What did I say?"));
    b.press("Enter");
    CHECK(b.wait_visible(".msg.user .ai-player audio", 15s) || b.wait_js("!!document.querySelector('.msg.user .ai-player audio')", 1s));
    CHECK(b.wait_js("!!document.querySelector('.msg.user .ai-via.transcript')", 15s));
    CHECK(wait_has_text(b, ".messages", "Hello from fake-native", 20s));
    const std::string src = jstr(b.eval("document.querySelector('.msg.user .ai-player audio')?.getAttribute('src') || ''"));
    CHECK(src.starts_with("/api/audioin/clips/") && src.ends_with("/audio"));
    const Json st = b.eval(std::format("(async () => {{ const r = await fetch({}); return [r.status, r.headers.get('content-type'), (await r.arrayBuffer()).byteLength]; }})()", js(src)));
    if (!(st[0].int_or(0) == 200 && st[1].str() == "audio/wav" && st[2].int_or(0) > 30000)) std::fputs(std::format("  clip: {}\n", st.dump()).c_str(), stderr);
    CHECK(st[0].int_or(0) == 200 && st[1].str() == "audio/wav" && st[2].int_or(0) > 30000);
    CHECK(b.click(".msg.user .ai-transcript summary"));
    CHECK(b.inner_text(".msg.user .ai-transcript").contains("fake transcript"));
    Json body;
    for (const auto& x : fake::BODIES())
        if (x["path"].str() == "/api/chat") body = x;
    CHECK(body["_user_text"].str().contains("<audio_transcript") && body["_audio_parts"].int_or(-1) == 0);
    CHECK(!b.visible(".ai-chips"));
    (void)b.screenshot(shot(std::format("chat-audio-{}-{}.png", width, scheme)));
    CHECK(report(b.errors()));
}

}   // namespace

TEST(ui_chat_audio_test_attach_wav_send_player_and_reply_1280_light) { attach_wav_send_player_and_reply(1280, "light"); }
TEST(ui_chat_audio_test_attach_wav_send_player_and_reply_390_dark) { attach_wav_send_player_and_reply(390, "dark"); }

TEST(ui_chat_audio_test_recorder_with_fake_stream_attach_cancel_and_cap) {
    Browser b;
    REQUIRE(b.ok());
    open_chat(b);
    CHECK(b.click(".ai-rec-btn"));
    if (!b.wait_visible(".ai-recording", 30s)) {
        std::fputs(std::format("  recorder: {}\n", b.eval("({mic: window.__micCalls, focus: document.activeElement?.className, hash: location.hash, "
                                                          "buttons: document.querySelectorAll('.ai-rec-btn').length, "
                                                          "pressed: document.querySelector('.ai-rec-btn')?.getAttribute('aria-pressed'), "
                                                          "box: document.querySelector('.ai-chips')?.outerHTML.slice(0, 300), "
                                                          "toasts: [...document.querySelectorAll('.toast')].map((e) => e.innerText)})").dump()).c_str(), stderr);
        REQUIRE(b.visible(".ai-recording"));
    }
    CHECK_EQ(jstr(b.eval("document.querySelector('.ai-rec-btn').getAttribute('aria-pressed')")), std::string("true"));
    b.wait_ms(1600);
    const std::string t = b.inner_text(".ai-time");
    if (!std::regex_match(t, std::regex(R"(0:0[12] / 3:00)"))) std::fputs(std::format("  time: {}\n", t).c_str(), stderr);
    CHECK(std::regex_match(t, std::regex(R"(0:0[12] / 3:00)")));
    (void)b.screenshot(shot("chat-audio-recording.png"));
    CHECK(b.click_role("button", "Stop and attach the recording"));
    CHECK(chip_named(b, "voice-message-\\d{4}\\.wav"));
    CHECK(uikit::count_is([&] { return b.count(".ai-recording"); }, 0));
    CHECK_EQ(jstr(b.eval("document.querySelector('.ai-rec-btn').getAttribute('aria-pressed')")), std::string("false"));
    // cancel: nothing is attached
    CHECK(b.click(".ai-rec-btn"));
    REQUIRE(b.wait_visible(".ai-recording", 30s));
    b.wait_ms(600);
    CHECK(b.click_role("button", "Cancel the recording"));
    b.wait_ms(800);
    CHECK(uikit::count_is([&] { return b.count(".ai-chip"); }, 1));
    CHECK(uikit::count_is([&] { return b.count(".ai-recording"); }, 0));
    // the cap stops the recorder by itself
    const Json got = b.eval(R"((async () => {
      const m = await import('/static/js/audio-input.js');
      const s = await navigator.mediaDevices.getUserMedia({ audio: true });
      const r = m.recordVoice(s, { maxSeconds: 1 });
      const blob = await r.done;
      const wav = await m.toWav(blob);
      return [blob.size, r.elapsed(), wav.size, s.getTracks().every((t) => t.readyState === 'ended')];
    })())", 30s);
    const bool cap_ok = got[0].int_or(0) > 0 && got[1].double_or(0) > 0.9 && got[1].double_or(9) < 2.5 && got[2].int_or(0) > 20000 && got[3].bool_or(false);
    if (!cap_ok) std::fputs(std::format("  cap: {}\n", got.dump()).c_str(), stderr);
    CHECK(cap_ok);
    // send the voice message
    CHECK(b.click(".send-btn"));
    CHECK(b.wait_js("[...document.querySelectorAll('.msg.user .ai-player .ai-name')].some((e) => /voice-message/.test(e.innerText))", 15s));
    CHECK(wait_has_text(b, ".messages", "Hello from fake-native", 20s));
    CHECK(report(b.errors()));
}
#endif
