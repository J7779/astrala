// Request parsing (audiogen.AudioRequest.parse for music; speech is refused with 410 since TTS was removed), the
// classifier, the audioin text helpers and a fixed-seed mutation loop over the parsers.
#include <random>

#include "a3support.hpp"

namespace {
using namespace a3t;
namespace AG = A3::audiogen;
namespace AI = A3::audioin;

Json ready_models() {
    Json out = Json::array();
    for (const Json& m : AG::all_models().items()) {
        Json x = m;
        x.set("ready", Json(true));
        x.set("_path", Json("fake"));
        out.push_back(std::move(x));
    }
    return out;
}
std::string parse_error(const Json& body) {
    auto r = AG::AudioRequest::parse(body, ready_models());
    return r ? std::string("ok") : std::format("{} {}", r.error().status, r.error().message);
}
Json J(std::string_view text) { return Json::parse(text).value_or(Json()); }
}   // namespace

TEST(audio_parse_messages) {
    CHECK_EQ(parse_error(J("[]")), "400 Send a JSON object.");
    CHECK_EQ(parse_error(J(R"({"kind":"poem"})")), "400 kind must be 'music'.");
    CHECK_EQ(parse_error(J(R"({"kind":"speech","text":"hi"})")), std::format("410 {}", AG::kSpeechRemoved));
    CHECK_EQ(parse_error(J(R"({"kind":"music","model":"nope","caption":"x"})")), "404 No such model.");
    CHECK_EQ(parse_error(J(R"({"kind":"music","caption":""})")), "400 Describe the music (style, instruments, mood, tempo).");
    CHECK_EQ(parse_error(J(R"({"kind":"music","caption":"x","duration":241})")), "400 duration must be between 5 and 240.");
    CHECK_EQ(parse_error(J(R"({"kind":"music","caption":"x","duration":"long"})")), "400 duration must be a number.");
    CHECK_EQ(parse_error(J(R"({"kind":"music","caption":"x","steps":21})")), "400 steps must be between 1 and 20.");
    CHECK_EQ(parse_error(J(R"({"kind":"music","caption":"x","seed":-2})")), "400 seed must be between -1 and 2147483647.");
    CHECK_EQ(parse_error(Json::object({{"kind", Json("music")}, {"caption", Json(std::string(1001, 'a'))}})),
             "413 The description is too long (1000 characters at most).");
    CHECK_EQ(parse_error(Json::object({{"kind", Json("music")}, {"caption", Json("x")}, {"lyrics", Json(std::string(4001, 'a'))}})),
             "413 The lyrics are too long (4000 characters at most).");
    CHECK_EQ(parse_error(J(R"({"kind":"music","caption":"x"})")), "ok");
    Json none = ready_models();
    for (Json& m : *none.mutable_items()) m.set("ready", Json(false));
    auto r = AG::AudioRequest::parse(J(R"({"kind":"music","caption":"x"})"), none);
    REQUIRE(!r);
    CHECK_EQ(r.error().status, 503);
}

TEST(audio_request_fields) {
    auto r = AG::AudioRequest::parse(J(R"({"kind":"music","caption":" jazz ","duration":"12"})"), ready_models());
    REQUIRE(r.has_value());
    CHECK_EQ(r->caption, "jazz");
    CHECK_EQ(r->lyrics, "[Instrumental]");
    CHECK(!r->song());
    CHECK_EQ(r->duration, 12.0);
    CHECK_EQ(r->title(), "jazz");
    CHECK_EQ(r->estimate_seconds(), 12.0);
    CHECK_EQ(r->steps.value_or(0), 8);
    auto s = AG::AudioRequest::parse(J(R"({"kind":"music","caption":"pop","lyrics":"[Verse]\nla la"})"), ready_models());
    REQUIRE(s.has_value());
    CHECK(s->song());
    CHECK_EQ(s->duration, 60.0);
}

TEST(audio_registry_is_gguf_acestep_only) {
    REQUIRE(AG::all_models().size() >= 1);
    for (const Json& m : AG::all_models().items()) {
        CHECK_EQ(m["kind"].str(), "music");
        CHECK_EQ(m["family"].str(), "acestep");
        CHECK_EQ(m["revision"].str().size(), 40u);
        for (const Json& f : m["files"].items()) CHECK(f.str().ends_with(".gguf"));
        bool lm = false, synth = false;
        for (const Json& f : m["files"].items()) {
            lm = lm || f.str() == m["lm_model"].str();
            synth = synth || f.str() == m["synth_model"].str();
        }
        CHECK(lm && synth);
    }
}

TEST(audio_classify_hook) {
    Json h = AG::classify_hook(J(R"(["acestep-v15-turbo-Q8_0.gguf"])"), Json::object(), Json::array(), "Serveurperso/ACE-Step-1.5-GGUF");
    CHECK(h["runnable"].truthy());
    CHECK_EQ(h["engine"].str(), "acestep");
    h = AG::classify_hook(J(R"(["model.safetensors"])"), Json::object(), Json::array(), "ACE-Step/Ace-Step1.5");
    CHECK(!h["runnable"].truthy());
    h = AG::classify_hook(J(R"(["model.safetensors"])"), J(R"({"model_type":"stable_audio_3"})"), Json::array(), "mlx-community/stable-audio-3-small-music");
    CHECK(!h["runnable"].truthy());   // MLX is gone
    h = AG::classify_hook(Json::array(), Json::object(), Json::array(), "facebook/musicgen-small");
    CHECK_EQ(h["type"].str(), "unsupported");
    CHECK(AG::classify_hook(Json::array(), Json::object(), Json::array(), "meta/llama").is_null());
}

TEST(audioin_text_helpers) {
    CHECK_EQ(AI::clean_name("../<evil>\"name'&\n"), "..evilname");
    CHECK_EQ(AI::clean_name("   "), "audio");
    CHECK_EQ(AI::estimate_tokens(2.01), 51);
    CHECK_EQ(AI::estimate_tokens(-1), 0);
    const std::string b = AI::transcript_block("a\"b", 3.04, "");
    CHECK(b.starts_with("<audio_transcript name=\"ab\" seconds=\"3.0\">"));
    CHECK(b.contains("(no speech was recognised)"));
    std::string wav = wav_tone(0.5, 16000);
    const std::span<const std::uint8_t> w(reinterpret_cast<const std::uint8_t*>(wav.data()), wav.size());
    CHECK(AI::sniff(w) == std::optional<std::string>("wav"));
    const std::string junk = "not audio at all";
    CHECK(!AI::sniff(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(junk.data()), junk.size())));
}

TEST(parsers_survive_fixed_seed_mutation) {
    // Mutated JSON bodies never crash the parsers; every refusal is a 4xx with a message.
    std::mt19937 rng(22);
    const std::vector<std::string> seeds = {
        R"({"kind":"speech","text":"hello","voice":"alba","temperature":0.7,"lang":"english"})",
        R"({"kind":"music","model":"ace-step-1.5-turbo","caption":"x","lyrics":"[Verse]\\nla","duration":20,"steps":8,"seed":4})",
    };
    const std::string alphabet = "{}[]\":,-.0123456789eE+ntrufals\\x\x00\xff";
    const Json models = ready_models();
    int parsed = 0;
    for (int i = 0; i < 4000; ++i) {
        std::string s = seeds[static_cast<std::size_t>(i) % seeds.size()];
        const int edits = 1 + static_cast<int>(rng() % 4);
        for (int k = 0; k < edits && !s.empty(); ++k) {
            const std::size_t pos = rng() % s.size();
            switch (rng() % 3) {
                case 0: s[pos] = alphabet[rng() % alphabet.size()]; break;
                case 1: s.erase(pos, 1); break;
                default: s.insert(pos, 1, alphabet[rng() % alphabet.size()]); break;
            }
        }
        auto j = Json::parse(s);
        if (!j) continue;
        ++parsed;
        if (auto r = AG::AudioRequest::parse(*j, models); !r) CHECK(r.error().status >= 400 && r.error().status < 600 && !r.error().message.empty());
    }
    CHECK(parsed > 100);
}

TEST(sniff_and_wav_reader_survive_mutation) {
    std::mt19937 rng(2222);
    const std::string base = wav_tone(0.05, 16000);
    for (int i = 0; i < 3000; ++i) {
        std::string s = base.substr(0, 1 + rng() % base.size());
        for (int k = 0; k < 3; ++k) s[rng() % s.size()] = static_cast<char>(rng() & 0xff);
        const std::span<const std::uint8_t> b(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
        (void)AI::sniff(b);
        (void)astrala::media::read_wav(b, {.max_input_bytes = 1u << 20, .max_seconds = 300});
    }
    CHECK(true);
}
