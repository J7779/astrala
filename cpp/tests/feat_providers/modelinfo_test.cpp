// astrala/modelinfo.py in C++: differential tests against golden data written by golden_modelinfo.py (the Python
// module run over cpp/tests/fixtures and synthetic inputs), ports of test_modelinfo.py's folder / cache cases, and a
// fixed-seed mutation loop over the GGUF reader.
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <random>

#include "astrala/base/fs.hpp"
#include "astrala/feat_providers/modelinfo.hpp"
#include "test.hpp"

using astrala::Json;
namespace fp = astrala::feat_providers;
namespace stdfs = std::filesystem;

namespace {

const stdfs::path kGolden = stdfs::path(ASTRALA_REPO_ROOT) / "cpp/tests/feat_providers/golden";
const stdfs::path kFixtures = stdfs::path(ASTRALA_REPO_ROOT) / "cpp/tests/fixtures";

Json load(const stdfs::path& p) {
    auto text = astrala::fs::read_file(p);
    if (!text) return Json();
    auto j = Json::parse(*text);
    return j ? *j : Json();
}

const Json& golden() {
    static const Json g = load(kGolden / "modelinfo.json");
    return g;
}

std::string template_text(const std::string& name) {
    auto t = astrala::fs::read_file(kFixtures / "templates" / name);
    return t ? *t : std::string();
}

Json detect_json(const std::optional<std::string>& t) {
    auto [r, tools] = fp::detect_from_template(t);
    return Json::object({{"reasoning", r.to_json()}, {"tools", tools ? Json(*tools) : Json()}});
}

// Python json.dumps writes 1.0 for float values the C++ side may hold as 1: compare numerically, keys unordered.
bool same(const Json& a, const Json& b) {
    if (a.is_number() && b.is_number() && !a.is_bool() && !b.is_bool()) return a.double_or(0) == b.double_or(1);
    if (a.is_object() && b.is_object()) {
        if (a.size() != b.size()) return false;
        for (const auto& [k, v] : a.members())
            if (!b.contains(k) || !same(v, b[k])) return false;
        return true;
    }
    if (a.is_array() && b.is_array()) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (!same(a[i], b[i])) return false;
        return true;
    }
    return a == b;
}

void write(const stdfs::path& p, const std::string& text) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

stdfs::path scratch(const std::string& name) {
    const stdfs::path d = stdfs::path(ASTRALA_FP_SCRATCH) / "modelinfo" / name;
    stdfs::remove_all(d);
    stdfs::create_directories(d);
    return d;
}

}   // namespace

TEST(modelinfo_golden_exists) { REQUIRE(golden().is_object()); }

TEST(modelinfo_fixture_templates_match_python) {
    int n = 0;
    for (const auto& [name, want] : golden()["templates"].members()) {
        const Json got = detect_json(template_text(name));
        if (!same(got, want)) std::fprintf(stderr, "template %s: got %s want %s\n", name.c_str(), got.dump().c_str(), want.dump().c_str());
        CHECK(same(got, want));
        ++n;
    }
    CHECK(n >= 12);
}

TEST(modelinfo_synthetic_templates_match_python) {
    for (const auto& c : golden()["synthetic"].items()) {
        const Json got = detect_json(c["template"].str());
        const Json want = Json::object({{"reasoning", c["reasoning"]}, {"tools", c["tools"]}});
        if (!same(got, want)) std::fprintf(stderr, "template %s: got %s want %s\n", c["template"].dump().c_str(), got.dump().c_str(), want.dump().c_str());
        CHECK(same(got, want));
    }
    auto [r, tools] = fp::detect_from_template(std::nullopt);
    CHECK(!tools.has_value());
    CHECK(!r.supported);
}

TEST(modelinfo_server_metadata_matches_python) {
    const Json& s = golden()["servers"];
    for (const std::string name : {"ollama_show_gptoss.json", "ollama_show_plain.json", "ollama_show_thinking_tools.json"}) {
        const Json got = fp::from_ollama_show(load(kFixtures / name)).to_dict();
        if (!same(got, s[name])) std::fprintf(stderr, "%s: got %s want %s\n", name.c_str(), got.dump().c_str(), s[name].dump().c_str());
        CHECK(same(got, s[name]));
    }
    CHECK(same(fp::from_llamacpp_props(load(kFixtures / "llamacpp_props.json")).to_dict(), s["llamacpp_props.json"]));
    for (const std::string name : {"lmstudio_models.json", "vllm_models.json", "llamacpp_v1_models.json"}) {
        const Json data = load(kFixtures / name);
        const Json list = data.is_array() ? data : data["data"];
        REQUIRE(list.size() == s[name].size());
        for (std::size_t i = 0; i < list.size(); ++i) {
            const Json got = (name.starts_with("lmstudio") ? fp::from_lmstudio_model(list[i]) : fp::from_openai_model(list[i])).to_dict();
            if (!same(got, s[name][i])) std::fprintf(stderr, "%s[%zu]: got %s want %s\n", name.c_str(), i, got.dump().c_str(), s[name][i].dump().c_str());
            CHECK(same(got, s[name][i]));
        }
    }
}

TEST(modelinfo_gguf_reader_matches_python) {
    for (const auto& [name, want] : golden()["gguf"].members()) {
        if (want.contains("error")) {
            auto r = fp::read_gguf_metadata(kGolden / name);
            CHECK_EQ(!r.has_value(), !want["error"].is_null());
            continue;
        }
        for (const std::string limit : {"64", "1000000"}) {
            auto r = fp::read_gguf_metadata(kGolden / name, static_cast<std::uint64_t>(std::stoull(limit)));
            REQUIRE(r.has_value());
            if (!same(*r, want[limit])) std::fprintf(stderr, "%s/%s: got %s\nwant %s\n", name.c_str(), limit.c_str(), r->dump().substr(0, 600).c_str(), want[limit].dump().substr(0, 600).c_str());
            CHECK(same(*r, want[limit]));
        }
        auto info = fp::from_gguf(kGolden / name, std::nullopt);
        REQUIRE(info.has_value());
        if (!same(info->to_dict(), want["info"])) std::fprintf(stderr, "%s info: got %s\nwant %s\n", name.c_str(), info->to_dict().dump().c_str(), want["info"].dump().c_str());
        CHECK(same(info->to_dict(), want["info"]));
    }
}

TEST(modelinfo_reasoning_params_match_python) {
    std::map<std::string, fp::ModelInfo> infos;
    auto with = [](bool sup, std::string mode, std::vector<std::string> levels, std::string control) {
        fp::ModelInfo i;
        i.reasoning = fp::Reasoning{sup, std::move(mode), std::move(levels), std::move(control), ""};
        return i;
    };
    infos["none"] = fp::ModelInfo{};
    infos["toggle"] = with(true, "toggle", {}, "enable_thinking");
    infos["always"] = with(true, "always", {}, "");
    infos["effort"] = with(true, "effort", {"low", "medium", "high"}, "reasoning_effort");
    infos["effort_none"] = with(true, "effort", {"none", "low", "high"}, "reasoning_effort");
    infos["effort_min"] = with(true, "effort", {"minimal", "medium", "xhigh"}, "reasoning_effort");
    infos["effort_odd"] = with(true, "effort", {"weird"}, "reasoning_effort");
    for (const auto& c : golden()["reasoning_params"].items()) {
        const Json got = fp::reasoning_params(infos[c["info"].str()], c["req"].str());
        if (!same(got, c["out"])) std::fprintf(stderr, "%s/%s: got %s want %s\n", c["info"].str().c_str(), c["req"].str().c_str(), got.dump().c_str(), c["out"].dump().c_str());
        CHECK(same(got, c["out"]));
    }
}

TEST(modelinfo_clamp_and_estimate_match_python) {
    for (const auto& c : golden()["clamp"].items()) {
        fp::ModelInfo i;
        if (!c["max"].is_null()) i.context_max = c["max"].int_or(0);
        auto [v, problem] = fp::clamp_context(c["n"].int_or(0), i);
        CHECK_EQ(v, c["value"].int_or(-1));
        CHECK(same(problem ? Json(*problem) : Json(), c["problem"]));
    }
    for (const auto& c : golden()["estimate"].items()) {
        fp::ModelInfo i;
        i.arch = c["arch"];
        const auto got = fp::estimate_context_memory(i, c["n"].int_or(0), static_cast<int>(c["bits"].int_or(16)));
        if (!same(got ? Json(static_cast<long long>(*got)) : Json(), c["out"])) std::fprintf(stderr, "estimate %s: got %lld want %s\n", c.dump().c_str(), static_cast<long long>(got.value_or(-1)), c["out"].dump().c_str());
        CHECK(same(got ? Json(static_cast<long long>(*got)) : Json(), c["out"]));
    }
}

TEST(modelinfo_mlx_dirs) {
    auto d = scratch("basic");
    write(d / "config.json", R"({"model_type": "qwen3", "max_position_embeddings": 40960, "sliding_window": 4096, "num_hidden_layers": 36, "hidden_size": 4096, "num_attention_heads": 32, "num_key_value_heads": 8, "head_dim": 128, "quantization": {"group_size": 64, "bits": 4}})");
    Json tok = Json::object({{"model_max_length", 131072}, {"chat_template", template_text("qwen3.jinja")}});
    write(d / "tokenizer_config.json", tok.dump());
    write(d / "generation_config.json", R"({"temperature": 0.6})");
    auto info = fp::from_mlx_dir(d);
    CHECK(info.context_max == std::optional<std::int64_t>(40960));
    CHECK_EQ(info.reasoning.mode, std::string("toggle"));
    CHECK(info.tools == std::optional<bool>(true));
    CHECK(info.vision == std::optional<bool>(false));
    CHECK(info.audio == std::optional<bool>(false));
    CHECK(info.arch["n_layer"] == Json(36));
    CHECK(info.arch["quant_bits"] == Json(4));
    CHECK(fp::estimate_context_memory(info, 1024) == std::optional<std::int64_t>(2LL * 36 * 1024 * 8 * 128 * 2));

    d = scratch("sentinel");
    write(d / "config.json", R"({"model_type": "x", "sliding_window": 4096})");
    write(d / "tokenizer_config.json", R"({"model_max_length": 1000000000000000019884624838656})");
    write(d / "chat_template.jinja", template_text("deepseek_r1.jinja"));
    info = fp::from_mlx_dir(d);
    CHECK(!info.context_max.has_value());
    CHECK_EQ(info.reasoning.mode, std::string("always"));

    d = scratch("list");
    write(d / "config.json", R"({"model_type": "x"})");
    Json list = Json::array();
    list.push_back(Json::object({{"name", "tool_use"}, {"template", template_text("hermes.jinja")}}));
    list.push_back(Json::object({{"name", "default"}, {"template", template_text("chatml_plain.jinja")}}));
    write(d / "tokenizer_config.json", Json::object({{"model_max_length", 8192}, {"chat_template", list}}).dump());
    info = fp::from_mlx_dir(d);
    CHECK(info.context_max == std::optional<std::int64_t>(8192));
    CHECK(info.tools == std::optional<bool>(false));

    d = scratch("vlm");
    write(d / "config.json", R"({"model_type": "gemma3", "vision_config": {"hidden_size": 1152}, "text_config": {"max_position_embeddings": 131072, "num_hidden_layers": 34, "hidden_size": 2560, "num_attention_heads": 8, "num_key_value_heads": 4, "head_dim": 256}})");
    write(d / "chat_template.json", Json::object({{"chat_template", template_text("gemma.jinja")}}).dump());
    write(d / "preprocessor_config.json", "{}");
    info = fp::from_mlx_dir(d);
    CHECK(info.context_max == std::optional<std::int64_t>(131072));
    CHECK(info.vision == std::optional<bool>(true));
    CHECK(info.tools == std::optional<bool>(false));
    CHECK(info.arch["n_layer"] == Json(34));

    d = scratch("audio");
    write(d / "config.json", R"({"model_type": "omni", "audio_config": {"d_model": 768}, "n_positions": 2048})");
    write(d / "processor_config.json", "{}");
    info = fp::from_mlx_dir(d);
    CHECK(info.audio == std::optional<bool>(true));
    CHECK(info.vision == std::optional<bool>(true));
    CHECK(info.context_max == std::optional<std::int64_t>(2048));
    CHECK(!info.tools.has_value());

    d = scratch("corrupt");
    write(d / "config.json", "{not json");
    info = fp::from_mlx_dir(d);
    CHECK(!info.context_max.has_value());
    CHECK(!info.tools.has_value());
}

TEST(modelinfo_info_cache_and_fingerprint) {
    const auto d = scratch("cache");
    const auto path = d / "sub" / "cache.json";
    fp::InfoCache c(path);
    CHECK(!c.get("m", "fp1").has_value());
    fp::ModelInfo info;
    info.context_max = 4096;
    info.template_ = "{{ enable_thinking }}";
    info.tools = true;
    info.reasoning = fp::Reasoning{true, "toggle", {}, "enable_thinking", "e"};
    info.arch = Json::object({{"n_layer", 2}});
    info.sources = {"gguf"};
    REQUIRE(c.put("m", info, "fp1"));
    auto got = fp::InfoCache(path).get("m", "fp1");
    REQUIRE(got.has_value());
    CHECK(same(got->to_dict(), info.to_dict()));
    CHECK(!fp::InfoCache(path).get("m", "fp2").has_value());
    REQUIRE(c.invalidate("m"));
    CHECK(!fp::InfoCache(path).get("m", "fp1").has_value());
    REQUIRE(c.put("a", info, std::nullopt));
    REQUIRE(c.invalidate(std::nullopt));
    CHECK(!fp::InfoCache(path).get("a", std::nullopt).has_value());
    for (const auto& e : stdfs::directory_iterator(path.parent_path())) CHECK(!e.path().string().ends_with(".tmp"));

    const auto bad = d / "bad.json";
    write(bad, "{garbage");
    fp::InfoCache c2(bad);
    CHECK(!c2.get("m", "x").has_value());
    fp::ModelInfo one;
    one.context_max = 1;
    REQUIRE(c2.put("m", one, "x"));
    CHECK(fp::InfoCache(bad).get("m", "x")->context_max == std::optional<std::int64_t>(1));
    write(bad, R"({"version": 1, "entries": {"m": {"fingerprint": "x", "info": "nope"}}})");
    CHECK(!fp::InfoCache(bad).get("m", "x").has_value());
    write(bad, "[1, 2]");
    CHECK(!fp::InfoCache(bad).get("m", "x").has_value());

    const auto f = d / "a.gguf";
    write(f, "1");
    const auto fp1 = fp::fingerprint_path(f);
    write(f, "12");
    CHECK(fp::fingerprint_path(f) != fp1);
    CHECK(fp::fingerprint_path(d)->starts_with("d"));
    CHECK(!fp::fingerprint_path(d / "missing").has_value());
}

TEST(modelinfo_merge_and_observe) {
    fp::ModelInfo a;
    a.context_max = 100;
    a.tools = false;
    fp::ModelInfo b;
    b.context_max = 200;
    b.context_default = 50;
    b.tools = true;
    b.reasoning = fp::Reasoning{true, "effort", {"low", "high"}, "reasoning_effort", "x"};
    b.arch = Json::object({{"n_layer", 4}});
    b.sources = {"props"};
    const auto m = a.merge(b);
    CHECK(m.context_max == std::optional<std::int64_t>(100));
    CHECK(m.context_default == std::optional<std::int64_t>(50));
    CHECK(m.tools == std::optional<bool>(true));
    CHECK_EQ(m.reasoning.mode, std::string("effort"));
    CHECK(m.has_source("props"));
    fp::ModelInfo t;
    t.template_ = "plain";
    const auto o = fp::observe(t, true, true);
    CHECK_EQ(o.reasoning.mode, std::string("always"));
    CHECK(o.tools == std::optional<bool>(true));
    CHECK(o.has_source("observed"));
}

// ---- newer open models: levels, off switches, sliding windows (general rules, checked on real template text)

namespace {
using V = std::vector<std::string>;

fp::ModelInfo with_template(const std::string& tpl) {
    fp::ModelInfo i;
    i.template_ = tpl;
    std::tie(i.reasoning, i.tools) = fp::detect_from_template(i.template_);
    return i;
}
std::string sent(const fp::ModelInfo& i, std::string_view setting) {   // the reasoning_effort sent, or "-"
    const Json p = fp::reasoning_params(i, setting);
    return p["reasoning_effort"].is_string() ? p["reasoning_effort"].str() : "-";
}
template <class T>
std::string raw(T v) {
    return {reinterpret_cast<const char*>(&v), sizeof(T)};   // little-endian host, as the reader
}
std::string key(std::string_view k, std::uint32_t type) { return raw<std::uint64_t>(k.size()) + std::string(k) + raw(type); }
std::string kv_u32(std::string_view k, std::uint32_t v) { return key(k, 4) + raw(v); }
std::string kv_str(std::string_view k, std::string_view v) { return key(k, 8) + raw<std::uint64_t>(v.size()) + std::string(v); }
std::string gguf(const std::vector<std::string>& kvs) {
    std::string b = "GGUF" + raw<std::uint32_t>(3) + raw<std::uint64_t>(0) + raw<std::uint64_t>(kvs.size());
    for (const auto& kv : kvs) b += kv;
    return b;
}
// The header keys of the official Muse Glimmer 1.5 GGUF: 52 layers, [local, local, local, global], a 2048 window.
std::vector<std::string> muse_header() {
    std::string pattern = key("muse-glimmer.attention.sliding_window_pattern", 9) + raw<std::uint32_t>(7) + raw<std::uint64_t>(52);
    for (int i = 0; i < 52; ++i) pattern.push_back(i % 4 == 3 ? '\0' : '\1');
    return {kv_str("general.architecture", "muse-glimmer"), kv_u32("muse-glimmer.block_count", 52),
            kv_u32("muse-glimmer.context_length", 1048576), kv_u32("muse-glimmer.embedding_length", 6656),
            kv_u32("muse-glimmer.attention.head_count", 32), kv_u32("muse-glimmer.attention.head_count_kv", 2),
            kv_u32("muse-glimmer.attention.key_length", 128), kv_u32("muse-glimmer.attention.sliding_window", 2048), pattern};
}
}   // namespace

// The unchanged template of meta-models/Muse-Glimmer-1.5-30B (Apache 2.0). It raises an exception for any effort
// outside its four, and has no off switch.
TEST(modelinfo_muse_glimmer_template) {
    auto text = astrala::fs::read_file(kGolden.parent_path() / "fixtures" / "muse_glimmer_1_5.jinja");
    REQUIRE(text.has_value());
    const auto info = with_template(*text);
    CHECK_EQ(info.reasoning.mode, std::string("effort"));
    CHECK_EQ(info.reasoning.levels, (V{"low", "medium", "high", "xhigh"}));
    CHECK_EQ(info.reasoning.control, std::string("reasoning_effort"));
    CHECK(info.tools == std::optional<bool>(true));
    for (const std::string_view s : fp::kReasoningSettings) {
        const Json p = fp::reasoning_params(info, s);
        CHECK(std::ranges::find(info.reasoning.levels, sent(info, s)) != info.reasoning.levels.end());
        CHECK(p["enable_thinking"].is_null());
    }
    CHECK_EQ(sent(info, "off"), std::string("low"));
    CHECK_EQ(sent(info, "medium"), std::string("medium"));
    CHECK_EQ(sent(info, "xhigh"), std::string("xhigh"));
    CHECK_EQ(sent(info, "max"), std::string("xhigh"));
}

// Lines of the templates of zai-org/GLM-5.2, Qwen/Qwen3.8-27B and the Qwen4 GGUFs.
TEST(modelinfo_effort_with_an_off_switch) {
    const auto glm = with_template(
        "{%- set effective_reasoning_effort = 'high' if reasoning_effort is defined and reasoning_effort == 'high' else 'max' -%}"
        "{%- if (enable_thinking is not defined or enable_thinking) and effective_reasoning_effort is not none -%}x{%- endif -%}");
    CHECK_EQ(glm.reasoning.levels, (V{"none", "high", "max"}));
    CHECK_EQ(sent(glm, "max"), std::string("max"));
    CHECK_EQ(sent(glm, "xhigh"), std::string("max"));   // the app's highest setting before "max"
    CHECK_EQ(sent(glm, "low"), std::string("high"));
    CHECK_EQ(sent(glm, "off"), std::string("-"));       // never reasoning_effort "none": the flag does it
    CHECK(fp::reasoning_params(glm, "off")["enable_thinking"] == Json(false));

    const auto q38 = with_template(
        "{%- if enable_thinking is undefined or enable_thinking is true %}{%- set resolved_reasoning_effort = reasoning_effort|default('xhigh') %}"
        "{%- if resolved_reasoning_effort not in ('xhigh', 'medium', 'low') %}{{- raise_exception('Unexpected') }}{%- endif %}{%- endif %}");
    CHECK_EQ(q38.reasoning.levels, (V{"none", "low", "medium", "xhigh"}));
    CHECK_EQ(sent(q38, "high"), std::string("medium"));
    CHECK_EQ(sent(q38, "max"), std::string("xhigh"));

    const auto q4 = with_template(
        "{%- if reasoning_effort is not none and reasoning_effort not in ('xhigh', 'high', 'low', 'off') -%}{{- raise_exception('x') -}}{%- endif -%}"
        "{%- if enable_thinking is none -%}{%- set effort = reasoning_effort if reasoning_effort is not none else 'high' -%}{%- endif -%}");
    CHECK_EQ(q4.reasoning.levels, (V{"none", "low", "high", "xhigh"}));
    CHECK(fp::reasoning_params(q4, "off")["enable_thinking"] == Json(false));
    CHECK_EQ(sent(q4, "off"), std::string("-"));
}

TEST(modelinfo_quoted_words_are_not_levels) {
    // An image detail, a tool choice, a comment and an error text name the same words.
    const auto a = with_template(
        "{# reasoning_effort: \"none\" and \"max\" are not supported #}{%- if part.detail in ['low', 'high', 'max'] -%}d{%- endif -%}"
        "{%- if tool_choice == 'none' -%}t{%- endif -%}{{ {'a': {'b': 'minimal'}} }}"
        "{%- if reasoning_effort in ['medium', 'xhigh'] -%}{{ 'use \\'max\\' effort' }}{%- endif -%}");
    CHECK_EQ(a.reasoning.levels, (V{"medium", "xhigh"}));
    // The effort is looked up in a map, or copied to another name first.
    CHECK_EQ(with_template("{%- set budgets = {'low': 1, 'max': 9} -%}{{ budgets[reasoning_effort] }}").reasoning.levels, (V{"low", "max"}));
    CHECK_EQ(with_template("{%- set lv = reasoning_effort | default('high') -%}{%- if lv == 'low' -%}{%- elif lv == 'max' -%}{%- endif -%}").reasoning.levels,
             (V{"low", "high", "max"}));
    // Broken templates: no level is invented and nothing is read past the end.
    for (const std::string t : {"{% if reasoning_effort == 'low", "{{ reasoning_effort", "{# reasoning_effort", "{%", "{{ 'reasoning_effort\\"})
        CHECK(with_template(t).reasoning.levels.size() != 1u);
}

TEST(modelinfo_reasoning_settings) {
    for (const std::string_view s : {"off", "low", "medium", "high", "xhigh", "max"}) CHECK(fp::is_reasoning_setting(s));
    for (const std::string_view s : {"", "none", "minimal", "MAX", "extreme"}) CHECK(!fp::is_reasoning_setting(s));
}

TEST(modelinfo_sliding_window_memory) {
    const auto d = scratch("swa");
    write(d / "m.gguf", gguf(muse_header()));
    auto info = fp::from_gguf(d / "m.gguf", std::nullopt);
    REQUIRE(info.has_value());
    CHECK_EQ(info->arch["n_layer_swa"].int_or(0), 39);
    const std::int64_t token = 2 * 2 * 128 * 2;   // keys and values, 2 heads of 128, 16 bits: one layer, one token
    const std::int64_t windowed = 2048 * fp::kSwaSlots + fp::kSwaBatch;
    CHECK(fp::estimate_context_memory(*info, 1048576) == std::optional<std::int64_t>(token * (13 * 1048576LL + 39 * windowed)));
    CHECK(fp::estimate_context_memory(*info, 4096) == std::optional<std::int64_t>(token * 52 * 4096));   // under the window: all in full
    CHECK(fp::default_context_max(*info) == std::optional<std::int64_t>(fp::kDefaultContextCap));
    CHECK(fp::clamp_context(1048576, *info).first == 1048576);   // still there when asked for

    // A window without a pattern (Qwen3 and others carry an unused one) changes nothing; a number is "every n-th global".
    auto plain = muse_header();
    plain.pop_back();
    write(d / "p.gguf", gguf(plain));
    CHECK(fp::estimate_context_memory(*fp::from_gguf(d / "p.gguf", std::nullopt), 1048576) == std::optional<std::int64_t>(token * 52 * 1048576));
    plain.push_back(kv_u32("muse-glimmer.attention.sliding_window_pattern", 4));
    write(d / "n.gguf", gguf(plain));
    CHECK_EQ(fp::from_gguf(d / "n.gguf", std::nullopt)->arch["n_layer_swa"].int_or(0), 39);

    // Heads per layer, and a hostile window.
    fp::ModelInfo h;
    h.arch = Json::parse(R"({"n_layer": 3, "n_head_kv": [1, 2, 4], "head_dim": 8, "sliding_window": 256, "n_layer_swa": 2, "n_head_kv_swa": 3})").value();
    CHECK(fp::estimate_context_memory(h, 100000) == std::optional<std::int64_t>(2 * 2 * 8 * (4 * 100000 + 3 * 1536)));
    h.arch.set("sliding_window", 9'000'000'000'000'000'000LL);
    CHECK(fp::estimate_context_memory(h, 100000) == std::optional<std::int64_t>(2 * 2 * 8 * 7 * 100000));
    CHECK(!fp::default_context_max(fp::ModelInfo{}).has_value());

    // The Hugging Face config of the same model, with the vision tower.
    std::string types;
    for (int i = 0; i < 52; ++i) types += std::string(i ? "," : "") + (i % 4 == 3 ? "\"full_attention\"" : "\"sliding_attention\"");
    write(d / "hf/config.json", R"({"model_type": "muse_glimmer", "vision_config": {"hidden_size": 1536, "layer_types": ["window_attention"]},
        "text_config": {"max_position_embeddings": 1048576, "num_hidden_layers": 52, "hidden_size": 6656, "num_attention_heads": 32,
        "num_key_value_heads": 2, "head_dim": 128, "sliding_window": 2048, "layer_types": [)" + types + "]}}");
    const auto hf = fp::from_mlx_dir(d / "hf");
    CHECK(hf.vision == std::optional<bool>(true));
    CHECK(fp::estimate_context_memory(hf, 1048576) == fp::estimate_context_memory(*info, 1048576));
}

// Fixed-seed mutation loop: every mutated GGUF header parses or fails cleanly (run under ASan).
TEST(modelinfo_gguf_mutation_loop) {
    auto base = astrala::fs::read_file(kGolden / "perlayer.gguf");
    REQUIRE(base.has_value());
    std::mt19937_64 rng(0x5EED0404);
    int ok = 0;
    constexpr int kIterations = 20000;
    for (int i = 0; i < kIterations; ++i) {
        std::string b = *base;
        const int edits = 1 + static_cast<int>(rng() % 8);
        for (int e = 0; e < edits; ++e) {
            const std::size_t at = rng() % b.size();
            switch (rng() % 4) {
            case 0: b[at] = static_cast<char>(rng()); break;
            case 1: b.resize(at); break;
            case 2: b.insert(at, 1, static_cast<char>(rng())); break;
            default: b[at] = static_cast<char>(0xFF); break;
            }
            if (b.size() < 2) b = *base;
        }
        if (fp::parse_gguf_metadata(b, 64)) ++ok;
    }
    CHECK(ok > 0);
}

// Regression (2026-12-10, the owner's Mac fell to 0.1 GB free): a running llama-server wires its model's file pages for
// Metal, and a MAP_PRIVATE (copy-on-write) mapping of the same file in the Astrala server made macOS copy the whole
// 36 GB file into anonymous memory a few seconds after the first model-info read. Model files are mapped read-only
// and MAP_SHARED; nothing in the server may map a file MAP_PRIVATE (the build tools, which read app binaries, may).
TEST(no_copy_on_write_file_mappings_in_the_server) {
    const stdfs::path src = stdfs::path(__FILE__).parent_path().parent_path().parent_path() / "src";
    REQUIRE(stdfs::is_directory(src));
    std::vector<std::string> offenders;
    std::size_t scanned = 0;
    for (const auto& e : stdfs::recursive_directory_iterator(src)) {
        if (!e.is_regular_file()) continue;
        const auto ext = e.path().extension().string();
        if (ext != ".cpp" && ext != ".hpp" && ext != ".mm" && ext != ".h") continue;
        const auto rel = stdfs::relative(e.path(), src).generic_string();
        if (rel.starts_with("buildtools/")) continue;
        std::ifstream in(e.path());
        std::string line;
        ++scanned;
        for (int n = 1; std::getline(in, line); ++n) {
            const auto at = line.find("MAP_PRIVATE");
            if (at == std::string::npos) continue;
            const auto comment = line.find("//");
            if (comment != std::string::npos && comment < at) continue;   // mentioned in a comment only
            offenders.push_back(std::format("{}:{}", rel, n));
        }
    }
    CHECK(scanned > 100u);
    std::string list;
    for (const auto& o : offenders) list += o + " ";
    CHECK_EQ(list, std::string());   // MAP_PRIVATE file mappings found at these places
}
