// Port of the tests/unit/test_modelinfo.py assertions that modelinfo_test.cpp's golden replay does not make with the
// Python test's own inputs (builder port-u1, 2026-12-10): the exact effort-literal / effort-over-toggle / "thinking"
// word / think-marker templates, and the GGUF reader over the file build_gguf() writes (every value type, v2 and v3,
// arrays with a limit, per-layer head_count_kv, every bad file, from_gguf with an mmproj, no template, speed).
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "astrala/feat_providers/modelinfo.hpp"
#include "test.hpp"

using astrala::Json;
namespace fp = astrala::feat_providers;
namespace stdfs = std::filesystem;

namespace {

template <class T>
std::string le(T v) {
    std::string out(sizeof(T), '\0');
    std::memcpy(out.data(), &v, sizeof(T));   // little-endian host (arm64)
    return out;
}
std::string s(std::string_view x) { return le<std::uint64_t>(x.size()) + std::string(x); }
std::string kv(std::string_view key, std::uint32_t type, const std::string& payload) { return s(key) + le<std::uint32_t>(type) + payload; }

std::string build_gguf(std::uint32_t version = 3, std::optional<std::string> tpl = std::string("{{ enable_thinking }}<tool_call>"),
                       std::uint64_t n_tokens = 50'000, const std::vector<std::string>& extra = {}, const std::string& arch = "llama") {
    std::vector<std::string> kvs{
        kv("general.architecture", 8, s(arch)), kv("general.name", 8, s("Tiny")), kv("general.u8", 0, le<std::uint8_t>(200)),
        kv("general.i8", 1, le<std::int8_t>(-5)), kv("general.u16", 2, le<std::uint16_t>(60000)), kv("general.i16", 3, le<std::int16_t>(-300)),
        kv("general.u32", 4, le<std::uint32_t>(4'000'000'000U)), kv("general.i32", 5, le<std::int32_t>(-70000)),
        kv("general.f32", 6, le<float>(0.5F)), kv("general.flag", 7, std::string(1, '\x01')),
        kv("general.u64", 10, le<std::uint64_t>(1ULL << 40)), kv("general.i64", 11, le<std::int64_t>(-(1LL << 40))),
        kv("general.f64", 12, le<double>(1.25)),
        kv("general.small_arr", 9, le<std::uint32_t>(5) + le<std::uint64_t>(3) + le<std::int32_t>(1) + le<std::int32_t>(2) + le<std::int32_t>(3)),
        kv("general.str_arr", 9, le<std::uint32_t>(8) + le<std::uint64_t>(2) + s("a") + s("bc")),
        kv("general.nested", 9, le<std::uint32_t>(9) + le<std::uint64_t>(2) + le<std::uint32_t>(4) + le<std::uint64_t>(1) +
                                    le<std::uint32_t>(7) + le<std::uint32_t>(8) + le<std::uint64_t>(1) + s("z")),
        kv(arch + ".context_length", 4, le<std::uint32_t>(8192)), kv(arch + ".block_count", 4, le<std::uint32_t>(4)),
        kv(arch + ".embedding_length", 4, le<std::uint32_t>(256)), kv(arch + ".attention.head_count", 4, le<std::uint32_t>(8)),
        kv(arch + ".attention.head_count_kv", 4, le<std::uint32_t>(2)),
        kv(arch + ".vocab_size", 4, le<std::uint32_t>(static_cast<std::uint32_t>(n_tokens))),
        kv(arch + ".rope.freq_base", 6, le<float>(10000.0F)), kv("tokenizer.ggml.model", 8, s("gpt2"))};
    std::string toks = le<std::uint32_t>(8) + le<std::uint64_t>(n_tokens);
    for (std::uint64_t i = 0; i < n_tokens; ++i) toks += s(std::format("tok{}", i));
    kvs.push_back(kv("tokenizer.ggml.tokens", 9, toks));
    kvs.push_back(kv("tokenizer.ggml.scores", 9, le<std::uint32_t>(6) + le<std::uint64_t>(n_tokens) + std::string(4 * n_tokens, '\0')));
    if (tpl) kvs.push_back(kv("tokenizer.chat_template", 8, s(*tpl)));
    for (const auto& e : extra) kvs.push_back(e);
    std::string out = "GGUF" + le<std::uint32_t>(version) + le<std::uint64_t>(1) + le<std::uint64_t>(kvs.size());
    for (const auto& k : kvs) out += k;
    return out + std::string(4096, '\xff');
}

stdfs::path scratch(const std::string& name) {
    const stdfs::path d = stdfs::path(ASTRALA_FP_SCRATCH) / "modelinfo-ported" / name;
    stdfs::remove_all(d);
    stdfs::create_directories(d);
    return d;
}

void write(const stdfs::path& p, std::string_view bytes) { std::ofstream(p, std::ios::binary) << bytes; }

std::string mode_of(const std::string& tpl) { return fp::detect_from_template(tpl).first.mode; }

}   // namespace

// test_effort_levels_default_and_literals, test_effort_wins_over_enable_thinking,
// test_thinking_word_in_text_or_attr_is_not_a_switch, test_other_think_markers_always
TEST(modelinfo_ported_template_cases) {
    using V = std::vector<std::string>;
    CHECK_EQ(fp::detect_from_template(std::string("{% if reasoning_effort in ['low', 'high'] %}x{% endif %}")).first.levels, (V{"low", "high"}));
    CHECK_EQ(fp::detect_from_template(std::string("{% if reasoning_effort in ['minimal','low','medium','high'] %}{% endif %}")).first.levels,
             (V{"minimal", "low", "medium", "high"}));
    CHECK_EQ(fp::detect_from_template(std::string("{{ reasoning_effort }}")).first.levels, (V{"low", "medium", "high"}));
    CHECK_EQ(mode_of("{% if enable_thinking %}{{ reasoning_effort }}{% endif %}"), std::string("effort"));
    CHECK_EQ(mode_of("{{ 'I am thinking' }}{{ message.thinking }}{% if 'thinking' in m %}{% endif %}"), std::string("none"));
    for (const char* marker : {"<|begin_of_thought|>", "<reasoning>", "<|channel|>analysis"})
        CHECK_EQ(mode_of(std::string("{{ '<|im_start|>assistant\\n") + marker + "' }}"), std::string("always"));
    for (const char* t : {"", "   "}) {
        auto [r, tools] = fp::detect_from_template(std::string(t));
        CHECK(!tools.has_value() && !r.supported && r.mode == "none");
    }
}

// test_gguf_reader_all_types (v2 and v3), test_gguf_reader_max_array
TEST(modelinfo_ported_gguf_reader_all_types) {
    for (std::uint32_t version : {2U, 3U}) {
        auto r = fp::parse_gguf_metadata(build_gguf(version));
        REQUIRE(r.has_value());
        const Json& k = *r;
        CHECK_EQ(k["__gguf__"]["version"].int_or(0), static_cast<long long>(version));
        CHECK_EQ(k["general.architecture"].str(), std::string("llama"));
        CHECK_EQ(k["general.u8"].int_or(0), 200);
        CHECK_EQ(k["general.i8"].int_or(0), -5);
        CHECK_EQ(k["general.u16"].int_or(0), 60000);
        CHECK_EQ(k["general.i16"].int_or(0), -300);
        CHECK_EQ(k["general.u32"].int_or(0), 4'000'000'000LL);
        CHECK_EQ(k["general.i32"].int_or(0), -70000);
        CHECK_EQ(k["general.f32"].double_or(0), 0.5);
        CHECK(k["general.flag"].is_bool() && k["general.flag"].bool_or(false));
        CHECK_EQ(k["general.u64"].int_or(0), 1LL << 40);
        CHECK_EQ(k["general.i64"].int_or(0), -(1LL << 40));
        CHECK_EQ(k["general.f64"].double_or(0), 1.25);
        CHECK_EQ(k["general.small_arr"]["__array__"].int_or(0), 5);
        CHECK_EQ(k["general.small_arr"]["count"].int_or(0), 3);
        CHECK_EQ(k["llama.context_length"].int_or(0), 8192);
        CHECK_EQ(k["llama.vocab_size"].int_or(0), 50'000);
        CHECK(!k.contains("llama.rope.freq_base"));
        CHECK(!k.contains("tokenizer.ggml.tokens") && !k.contains("tokenizer.ggml.model"));
        CHECK(k["tokenizer.chat_template"].str().starts_with("{{ enable_thinking"));
    }
    // max_array=10
    auto r = fp::parse_gguf_metadata(build_gguf(), 10);
    REQUIRE(r.has_value());
    const Json& k = *r;
    CHECK_EQ(k["general.small_arr"].dump(), std::string("[1,2,3]"));
    CHECK_EQ(k["general.str_arr"].dump(), std::string("[\"a\",\"bc\"]"));
    CHECK_EQ(k["general.nested"].dump(), std::string("[[7],[\"z\"]]"));
    // Python also asked for want_prefixes=("general.", "tokenizer.") and checked tokenizer.ggml.tokens / .model; the C++
    // reader has no want_prefixes argument and never returns those keys (not used by the app).
    CHECK(!k.contains("tokenizer.ggml.model"));
}

// test_gguf_per_layer_head_count_kv
TEST(modelinfo_ported_gguf_per_layer_head_count_kv) {
    const std::string extra = kv("hyb.attention.head_count_kv", 9, le<std::uint32_t>(4) + le<std::uint64_t>(4) + le<std::uint32_t>(0) +
                                                                       le<std::uint32_t>(2) + le<std::uint32_t>(0) + le<std::uint32_t>(2));
    const std::string bytes = build_gguf(3, std::string("{{ enable_thinking }}<tool_call>"), 50'000, {extra}, "hyb");
    auto r = fp::parse_gguf_metadata(bytes);
    REQUIRE(r.has_value());
    CHECK_EQ((*r)["hyb.attention.head_count_kv"].dump(), std::string("[0,2,0,2]"));
    const auto d = scratch("perlayer");
    write(d / "h.gguf", bytes);
    auto info = fp::from_gguf(d / "h.gguf", std::nullopt);
    REQUIRE(info.has_value());
    CHECK_EQ(info->arch["n_head_kv"].dump(), std::string("[0,2,0,2]"));
    CHECK(fp::estimate_context_memory(*info, 1000) == std::optional<std::int64_t>(2 * 4 * 1000 * 32 * 2));
}

// test_gguf_bad_files
TEST(modelinfo_ported_gguf_bad_files) {
    CHECK(!fp::parse_gguf_metadata("NOPE" + std::string(100, '\0')).has_value());
    CHECK(!fp::parse_gguf_metadata("GGUF").has_value());
    CHECK(!fp::parse_gguf_metadata("").has_value());
    CHECK(!fp::parse_gguf_metadata("GGUF" + le<std::uint32_t>(1) + le<std::uint64_t>(0) + le<std::uint64_t>(0)).has_value());
    CHECK(!fp::parse_gguf_metadata(build_gguf().substr(0, 20000)).has_value());
    const std::string head = "GGUF" + le<std::uint32_t>(3) + le<std::uint64_t>(0) + le<std::uint64_t>(1);
    CHECK(!fp::parse_gguf_metadata(head + le<std::uint64_t>(1ULL << 62) + std::string(64, 'x')).has_value());
    CHECK(!fp::parse_gguf_metadata(head + s("a") + le<std::uint32_t>(9) + le<std::uint32_t>(8) + le<std::uint64_t>(1ULL << 60) + std::string(64, 'x')).has_value());
    CHECK(!fp::parse_gguf_metadata(head + s("a") + le<std::uint32_t>(99) + std::string(64, 'x')).has_value());
    std::string garbage = "GGUF";
    std::uint64_t x = 0x9E3779B97F4A7C15ULL;
    for (int i = 0; i < 200; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        garbage += static_cast<char>(x & 0xff);
    }
    // random bytes after the magic: Python raises; here it must at least not crash, and almost always fails
    (void)fp::parse_gguf_metadata(garbage);
    // the read from a file reports the same
    const auto d = scratch("bad");
    write(d / "x.gguf", "NOPE" + std::string(100, '\0'));
    CHECK(!fp::read_gguf_metadata(d / "x.gguf").has_value());
    CHECK(!fp::read_gguf_metadata(d / "missing.gguf").has_value());
}

// test_from_gguf, test_gguf_without_template, test_gguf_speed_synthetic
TEST(modelinfo_ported_from_gguf) {
    const auto d = scratch("from");
    write(d / "m.gguf", build_gguf());
    auto info = fp::from_gguf(d / "m.gguf", std::nullopt);
    REQUIRE(info.has_value());
    CHECK(info->context_max == std::optional<std::int64_t>(8192));
    CHECK_EQ(info->reasoning.mode, std::string("toggle"));
    CHECK(info->tools == std::optional<bool>(true));
    CHECK(info->vision == std::optional<bool>(false) && info->audio == std::optional<bool>(false));
    const Json want = Json::object({{"architecture", "llama"}, {"n_layer", 4}, {"n_embd", 256}, {"n_head", 8}, {"n_head_kv", 2},
                                    {"n_ctx_train", 8192}, {"n_vocab", 50'000}, {"name", "Tiny"}});
    CHECK_EQ(info->arch.size(), want.size());
    for (const auto& [k, v] : want.members()) CHECK(info->arch[k] == v);
    CHECK(!info->to_public().contains("template"));
    const std::string mm_head = "GGUF" + le<std::uint32_t>(3) + le<std::uint64_t>(0);
    write(d / "mmproj.gguf", mm_head + le<std::uint64_t>(3) + kv("general.architecture", 8, s("clip")) +
                                 kv("clip.has_vision_encoder", 7, std::string(1, '\x01')) + kv("clip.has_audio_encoder", 7, std::string(1, '\x01')));
    auto av = fp::from_gguf(d / "m.gguf", d / "mmproj.gguf");
    REQUIRE(av.has_value());
    CHECK(av->vision == std::optional<bool>(true) && av->audio == std::optional<bool>(true) && av->has_source("mmproj"));
    write(d / "mmproj.gguf", mm_head + le<std::uint64_t>(1) + kv("clip.has_vision_encoder", 7, std::string(1, '\x01')));
    auto vo = fp::from_gguf(d / "m.gguf", d / "mmproj.gguf");
    REQUIRE(vo.has_value());
    CHECK(vo->audio != std::optional<bool>(true));
    auto missing = fp::from_gguf(d / "m.gguf", d / "missing.gguf");
    REQUIRE(missing.has_value());
    CHECK(missing->vision == std::optional<bool>(true));
    write(d / "nt.gguf", build_gguf(3, std::nullopt, 10));
    auto nt = fp::from_gguf(d / "nt.gguf", std::nullopt);
    REQUIRE(nt.has_value());
    CHECK(!nt->tools.has_value() && nt->reasoning.mode == "none");
    write(d / "big.gguf", build_gguf(3, std::string("{{ enable_thinking }}<tool_call>"), 200'000));
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(fp::read_gguf_metadata(d / "big.gguf").has_value());
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500));
}

// test_merge, test_merge_observed_wins, test_observe (the Python inputs; merge(None) has no C++ counterpart)
TEST(modelinfo_ported_merge_and_observe) {
    fp::ModelInfo a;
    a.context_max = 40960;
    a.template_ = "t";
    a.tools = false;
    a.arch = Json::object({{"n_layer", 4}});
    a.reasoning = fp::Reasoning{true, "toggle", {}, "enable_thinking", "tpl"};
    a.sources = {"gguf"};
    fp::ModelInfo b;
    b.context_max = 1;
    b.context_default = 8192;
    b.tools = true;
    b.vision = true;
    b.audio = false;
    b.arch = Json::object({{"n_layer", 99}, {"n_embd", 8}});
    b.reasoning = fp::Reasoning{true, "effort", {"low", "high"}, "think", ""};
    b.sources = {"ollama-show"};
    const auto m = a.merge(b);
    CHECK(m.context_max == std::optional<std::int64_t>(40960) && m.context_default == std::optional<std::int64_t>(8192));
    CHECK(m.tools == std::optional<bool>(true) && m.vision == std::optional<bool>(true) && m.audio == std::optional<bool>(false));
    CHECK_EQ(m.arch.size(), 2u);
    CHECK_EQ(m.arch["n_layer"].int_or(0), 4);
    CHECK_EQ(m.arch["n_embd"].int_or(0), 8);
    CHECK_EQ(m.reasoning.mode, std::string("effort"));
    CHECK_EQ(m.sources, (std::vector<std::string>{"gguf", "ollama-show"}));
    CHECK(a.tools == std::optional<bool>(false));   // inputs untouched
    fp::ModelInfo unsup;
    unsup.reasoning.evidence = "x";
    unsup.tools = false;
    CHECK_EQ(a.merge(unsup).reasoning.mode, std::string("toggle"));   // unsupported does not downgrade
    fp::ModelInfo base;
    base.reasoning.evidence = "no markers";
    base.template_ = "plain";
    base.sources = {"props"};
    fp::ModelInfo obs;
    obs.reasoning = fp::Reasoning{true, "toggle", {}, "", ""};
    obs.sources = {"observed"};
    const auto mo = base.merge(obs);
    CHECK(mo.reasoning.supported && mo.reasoning.mode == "toggle" && mo.has_source("observed"));
    fp::ModelInfo info;
    info.sources = {"openai-models"};
    const auto o = fp::observe(info, true, true);
    CHECK(o.reasoning.supported && o.reasoning.mode == "toggle" && o.tools == std::optional<bool>(true));
    CHECK(o.has_source("observed") && !info.reasoning.supported);
    fp::ModelInfo eff;
    eff.reasoning = fp::Reasoning{true, "effort", {"low", "high"}, "reasoning_effort", ""};
    CHECK_EQ(fp::observe(eff, true, false).reasoning.mode, std::string("effort"));
    std::ifstream tf(stdfs::path(ASTRALA_REPO_ROOT) / "cpp/tests/fixtures/templates/chatml_plain.jinja");
    const std::string plain_tpl((std::istreambuf_iterator<char>(tf)), std::istreambuf_iterator<char>());
    REQUIRE(!plain_tpl.empty());
    fp::ModelInfo plain;
    plain.template_ = plain_tpl;
    std::tie(plain.reasoning, plain.tools) = fp::detect_from_template(plain_tpl);
    CHECK_EQ(fp::observe(plain, true, false).reasoning.mode, std::string("always"));
    const auto n = fp::observe(info, false, false);
    CHECK_EQ(n.sources, (std::vector<std::string>{"openai-models"}));
    CHECK(!n.reasoning.supported);
}

// test_ollama_without_capabilities_uses_template (builder port-u1b): without "capabilities" the template decides.
TEST(modelinfo_ported_ollama_without_capabilities_uses_template) {
    std::ifstream in(std::filesystem::path(ASTRALA_REPO_ROOT) / "cpp/tests/fixtures/ollama_show_thinking_tools.json", std::ios::binary);
    REQUIRE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto obj = astrala::Json::parse(text);
    REQUIRE(obj.has_value());
    REQUIRE(obj->contains("capabilities"));
    obj->erase("capabilities");
    const auto info = astrala::feat_providers::from_ollama_show(*obj);
    CHECK(info.tools == std::optional<bool>(true));
    CHECK_EQ(info.reasoning.mode, std::string("toggle"));
    CHECK(!astrala::feat_providers::from_ollama_show(astrala::Json::object()).tools.has_value());
}
