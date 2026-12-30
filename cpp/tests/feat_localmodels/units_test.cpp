// Unit tests: model safety (tests/security/test_model_safety.py, test_round6_supply.py S5), presets
// (tests/unit/test_presets.py + byte-for-byte interop with the Python Presets), GGUF header (hostile input and a
// fixed-seed mutation loop), classify (hub.py), library scan over a fixture HF cache.
#include <algorithm>
#include <set>

#include "astrala/feat_providers/modelinfo.hpp"
#include "astrala/feat_localmodels/gguf.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_localmodels/modelsafety.hpp"
#include "astrala/feat_localmodels/presets.hpp"
#include "fakes.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_localmodels;
using wp05::scratch;
using wp05::write;
namespace fs = std::filesystem;
static std::string val(const std::optional<std::string>& o) { return o.value_or("<none>"); }

// ------------------------------------------------------------------ model safety

TEST(safety_file_kinds) {
    const std::pair<const char*, const char*> cases[] = {
        {"model.safetensors", "weights"}, {"x/Model-Q4_K_M.GGUF", "weights"}, {"pytorch_model.bin", "pickle"},
        {"v1-5-pruned.ckpt", "pickle"}, {"voices/af.pt", "pickle"}, {"vae.pth", "pickle"}, {"conds.pkl", "pickle"},
        {"weights.npy", "pickle"}, {"model.h5", "pickle"}, {"modeling_custom.py", "code"}, {"setup.sh", "code"},
        {"lib.so", "code"}, {"config.json", "other"}, {"tokenizer.model", "other"}, {"weights.npz", "other"},
        {"chat_template.jinja", "other"}, {"a.pt2", "pickle"}, {"x.keras", "pickle"}, {"x.joblib", "pickle"},
        {"m.ipynb", "code"}, {"w.wasm", "code"}, {"run.EXE", "code"}};
    for (const auto& [name, kind] : cases) {
        CHECK_EQ(std::string(kind_name(kind_of(name))), std::string(kind));
        CHECK_EQ(downloadable(name), std::string(kind) == "weights" || std::string(kind) == "other");
    }
}

namespace {
fs::path make(const fs::path& d, std::initializer_list<std::pair<const char*, std::string>> files) {
    for (const auto& [rel, content] : files) write(d / rel, content);
    return d;
}
}   // namespace

TEST(safety_clean_folder_passes) {
    auto d = make(scratch("s_clean") / "m", {{"model.safetensors", "x"}, {"config.json", R"({"model_type":"qwen"})"}, {"tokenizer.json", "{}"}});
    auto r = require_safe_dir(d);
    REQUIRE(r.has_value());
    CHECK(r->ok);
}

TEST(safety_strict_refuses_pickle_code_and_remote_code) {
    const std::pair<std::pair<const char*, std::string>, const char*> cases[] = {
        {{"pytorch_model.bin", "x"}, "pickle"}, {{"voices/a.pt", "x"}, "pickle"}, {{"sd.ckpt", "x"}, "pickle"},
        {{"modeling_x.py", "print(1)"}, "code"},
        {{"config.json", R"({"auto_map": {"AutoModel": "modeling_x.X"}})"}, "custom code"},
        {{"config.json", R"({"model_file": "arch.py"})"}, "custom code"},
        {{"model_index.json", R"({"custom_pipeline": "evil"})"}, "custom code"},
        {{"sub/config.json", R"({"trust_remote_code": true})"}, "custom code"}};
    int i = 0;
    for (const auto& [extra, word] : cases) {
        auto d = scratch("s_strict" + std::to_string(i++)) / "m";
        write(d / "model.safetensors", "x");
        write(d / "config.json", R"({"model_type":"t"})");
        write(d / extra.first, extra.second);
        auto r = require_safe_dir(d);
        REQUIRE(!r.has_value());
        CHECK_EQ(r.error().code, std::string("unsafe"));
        CHECK_EQ(r.error().status, 422);
        CHECK(r.error().message.find(word) != std::string::npos);
        CHECK(r.error().message.find("safetensors") != std::string::npos);
    }
}

TEST(safety_explain_text_matches_python) {
    ScanReport rep;
    rep.pickle = {"e.bin", "a.pt", "c.ckpt", "b.pkl", "d.pth"};
    rep.remote_code = {"config.json: auto_map"};
    CHECK_EQ(explain(rep, "Qwen"),
             std::string("Qwen is not loaded: its folder contains pickle files (a.pt, b.pkl, c.ckpt, d.pth ...) and a configuration "
                         "that asks for custom code (config.json: auto_map). Astrala only loads safetensors and GGUF weights and "
                         "never runs code that comes with a model. Use a safetensors or GGUF version of it."));
}

TEST(safety_has_no_lenient_mode) {
    // The old MLX mode (strict=false) tolerated code files and auto_map; it is gone: every call is strict.
    auto ok = make(scratch("s_mlx_ok") / "a", {{"model.safetensors", "x"}, {"config.json", R"({"auto_map": {"AutoConfig": "c.C"}})"},
                                               {"configuration_x.py", "x=1"}});
    CHECK(!require_safe_dir(ok, "This model", false).has_value());
    CHECK(!require_safe_dir(ok, "This model", true).has_value());
    auto b1 = make(scratch("s_mlx_b1") / "b", {{"model.safetensors", "x"}, {"weights.bin", "x"}});
    CHECK(!require_safe_dir(b1, "This model", false).has_value());
    auto b2 = make(scratch("s_mlx_b2") / "b", {{"model.safetensors", "x"}, {"config.json", R"({"model_file": "arch.py"})"}});
    auto r = require_safe_dir(b2, "This model", false);
    REQUIRE(!r.has_value());
    CHECK(r.error().message.find("config.json: model_file") != std::string::npos);
}

TEST(safety_whisper_ggml_needs_the_ggml_magic) {
    CHECK(whisper_ggml_name("models/ggml-base.en-q8_0.bin"));
    CHECK(!whisper_ggml_name("pytorch_model.bin"));
    CHECK(!whisper_ggml_name("ggml-.bin"));
    CHECK(kind_of("ggml-small.bin") == FileKind::weights);
    CHECK(kind_of("weights.bin") == FileKind::pickle);
    const std::string magic = "lmgg\x01\x00\x00\x00";
    auto good = make(scratch("s_ggml_ok") / "w", {{"ggml-base.bin", magic}});
    CHECK(require_safe_dir(good, "This speech model").has_value());
    CHECK(require_safe_file(good / "ggml-base.bin").has_value());
    // a pickle (protocol 2) or a zip under a ggml name, or anything without the magic, is refused
    for (const std::string& body : {std::string("\x80\x02}q\x00.", 6), std::string("PK\x03\x04rest"), std::string("ggml"), std::string()}) {
        auto bad = make(scratch("s_ggml_bad") / "w", {{"ggml-base.bin", body}});
        CHECK(!require_safe_dir(bad, "This speech model").has_value());
        CHECK(!require_safe_file(bad / "ggml-base.bin").has_value());
    }
}

TEST(safety_single_files) {
    CHECK(require_safe_file("/x/flux.gguf").has_value());
    CHECK(require_safe_file("/x/vae.safetensors").has_value());
    for (const char* bad : {"/x/model.ckpt", "/x/model.pt", "/x/model.bin", "/x/model"}) {
        auto r = require_safe_file(bad);
        REQUIRE(!r.has_value());
        CHECK_EQ(r.error().status, 422);
    }
    // S5: content check under a safe name.
    auto d = scratch("s_single");
    write(d / "v1.safetensors", std::string("\x80\x02}q\x00.", 6));
    auto r = require_safe_file(d / "v1.safetensors");
    REQUIRE(!r.has_value());
    CHECK(r.error().message.find("holds pickle content") != std::string::npos);
    write(d / "v1.safetensors", std::string("\x10\x00\x00\x00\x00\x00\x00\x00{}", 10));
    CHECK(require_safe_file(d / "v1.safetensors").has_value());
}

namespace {
fs::path gaps(const fs::path& tmp) {
    write(tmp / "elsewhere" / "pytorch_model.bin", std::string("\x80\x04N.", 4));
    write(tmp / ".hidden" / "weights.pt", std::string("\x80\x04N.", 4));
    write(tmp / "model" / "model.safetensors", std::string(8, '\0') + "{}");
    write(tmp / "model" / "config.json", R"({"model_type": "x"})");
    return tmp / "model";
}
}   // namespace

TEST(safety_s5_clean_folder_still_passes) {
    auto tmp = scratch("s5_clean");
    auto m = gaps(tmp);
    CHECK(require_safe_dir(m).has_value());
    write(m / "config.json", "\xEF\xBB\xBF{\"model_type\": \"x\"}");   // a BOM is fine
    CHECK(require_safe_dir(m).has_value());
    fs::create_directories(m / "inner");
    fs::create_directory_symlink(m / "inner", m / "alias");          // link inside the folder
    CHECK(require_safe_dir(m).has_value());
}

TEST(safety_s5_scan_fails_closed) {
    const char* cases[] = {"big-config", "bad-config", "bom-model-file", "dirlink", "hidden", "pickle-content", "zip-content",
                           "too-many", "nested-pickle-content"};
    for (const char* c : cases) {
        auto tmp = scratch(std::string("s5_") + c);
        auto m = gaps(tmp);
        const std::string k = c;
        if (k == "big-config") write(m / "config.json", R"({"model_type": "x", "model_file": "arch.txt", "pad": ")" +
                                                         std::string(kMaxConfigBytes + 10, 'x') + "\"}");
        else if (k == "bad-config") write(m / "config.json", R"({"model_file": "arch.txt",)");
        else if (k == "bom-model-file") write(m / "config.json", "\xEF\xBB\xBF{\"model_type\": \"x\", \"model_file\": \"arch.txt\"}");
        else if (k == "dirlink") fs::create_directory_symlink(tmp / "elsewhere", m / "sub");
        else if (k == "hidden") write(m / ".cache" / "weights.pt", std::string("\x80\x04N.", 4));
        else if (k == "pickle-content") write(m / "model.safetensors", std::string("\x80\x04N.", 4));
        else if (k == "zip-content") write(m / "model.gguf", "PK\x03\x04" + std::string(30, '\0'));
        else if (k == "nested-pickle-content") write(m / "deep" / "x" / "w.gguf", "PK\x05\x06" + std::string(30, '\0'));
        else if (k == "too-many") {
            fs::create_directories(m / "many");
            for (std::size_t i = 0; i <= kMaxScanFiles; ++i) {
                std::ofstream f(m / "many" / std::to_string(i));
            }
        }
        for (bool strict : {true, false}) {
            auto r = require_safe_dir(m, "This model", strict);
            CHECK(!r.has_value());
            if (!r) CHECK_EQ(r.error().status, 422);
        }
    }
}

TEST(safety_s5_messages) {
    auto tmp = scratch("s5_msg");
    auto m = gaps(tmp);
    fs::create_directory_symlink(tmp / "elsewhere", m / "sub");
    auto r = require_safe_dir(m);
    REQUIRE(!r);
    CHECK_EQ(r.error().message, std::string("model: the folder links to a directory outside it (sub); it is not loaded."));
    fs::remove(m / "sub");
    write(m / "config.json", "{");
    r = require_safe_dir(m);
    REQUIRE(!r);
    CHECK_EQ(r.error().message, std::string("model: config.json cannot be read as JSON, so it cannot be checked; the model is not loaded."));
}

TEST(safety_missing_folder_is_empty_and_ok_as_python) {
    auto r = require_safe_dir(scratch("s_missing") / "nope");
    REQUIRE(r.has_value());
    CHECK(r->ok);
}

// ------------------------------------------------------------------ presets

TEST(presets_roundtrip_keeps_comments) {
    auto d = scratch("p_rt");
    Presets p(d / "p.ini");
    REQUIRE(p.set_text("; top\n\n; about star\n[*]\nfit-target = 1024\n\n; keep me\n[org/m:Q4]\nmodel = /x.gguf\n; inner comment\nctx-size = 4096\n"));
    REQUIRE(p.update("org/m:Q4", Json::object({{"ctx-size", Json(8192)}, {"temp", Json(0.5)}, {"astrala-system-prompt", Json("a\nb")}})));
    const std::string text = p.text();
    CHECK(text.find("; keep me") != std::string::npos);
    CHECK(text.find("; inner comment") != std::string::npos);
    CHECK(text.find("ctx-size = 8192") != std::string::npos);
    const auto got = p.get("org/m:Q4");
    CHECK_EQ(*kv_find(got, "astrala-system-prompt"), std::string("a\nb"));
    CHECK_EQ(p.sampling("llamacpp::org/m:Q4").dump(), Json::object({{"temperature", Json(0.5)}}).dump());
    Presets again(d / "p.ini");
    const auto got2 = again.get("org/m:Q4");
    CHECK_EQ(*kv_find(got2, "temp"), std::string("0.5"));
}

TEST(presets_legacy_orrery_keys_are_read_as_astrala) {
    auto d = scratch("p_legacy");
    write(d / "legacy.ini", "[org/m:Q4]\nmodel = /x.gguf\norrery-system-prompt = old prompt\n  orrery-context = 4096\n");
    Presets p(d / "legacy.ini");
    auto got = p.get("org/m:Q4");
    CHECK_EQ(*kv_find(got, "astrala-system-prompt"), std::string("old prompt"));
    CHECK_EQ(*kv_find(got, "astrala-context"), std::string("4096"));
    for (const auto& [k, v] : got) CHECK(!k.starts_with("orrery-"));
}

TEST(presets_parse_llama_help) {
    auto opts = parse_llama_help("-c,    --ctx-size N       size\n--jinja, --no-jinja       use jinja\n-fa,   --flash-attn [on|off|auto]   fa\n--offline        off\n");
    REQUIRE(find_option(opts, "ctx-size") && find_option(opts, "jinja") && find_option(opts, "flash-attn") && find_option(opts, "offline"));
    CHECK(find_option(opts, "ctx-size")->value);
    CHECK(!find_option(opts, "jinja")->value);
    CHECK_EQ(*find_option(opts, "jinja")->negative, std::string("no-jinja"));
    CHECK(find_option(opts, "flash-attn")->value);
    CHECK(!find_option(opts, "offline")->value);
    CHECK(find_option(opts, "no-jinja") && !find_option(opts, "no-jinja")->value);
}

TEST(presets_llama_args_blocked_unknown_and_flags) {
    auto d = scratch("p_args");
    Presets p(d / "a.ini");
    REQUIRE(p.set_text("[*]\nhost = 0.0.0.0\nctx-size = 2048\n[m]\nmodel = /m.gguf\njinja = 0\nmlock = maybe\nbogus = 1\nastrala-label = X\nctx-size = 4096\n"));
    auto opts = parse_llama_help("-c, --ctx-size N  x\n--jinja, --no-jinja  y\n--mlock  z\n-m, --model F  m\n");
    auto [args, warnings] = p.llama_args("m", opts);
    CHECK_EQ(args, (std::vector<std::string>{"--ctx-size", "4096", "--model", "/m.gguf", "--no-jinja"}));
    CHECK_EQ(warnings, (std::vector<std::string>{"'host' is managed by Astrala and was ignored.",
                                                  "'mlock = maybe' should be 1 or 0; ignored.",
                                                  "'bogus' is not an option of this llama.cpp build and was ignored."}));
    // Unknown build (no option table): every key is passed with its value.
    auto [args2, w2] = p.llama_args("m", {});
    CHECK_EQ(args2.size(), 10u);
    CHECK_EQ(w2.size(), 1u);
}

TEST(presets_block_paths_and_sockets) {   // llama.cpp options that write to a folder or open a socket
    auto d = scratch("p_blocked");
    Presets p(d / "m.ini");
    REQUIRE(p.set_text("[m]\nmodel = /m.gguf\ncache-disk = /tmp/x\nkv-offload-dir = /tmp/x\nservice-sock = /tmp/x.sock\nslot-save-path = /tmp/x\n"));
    auto [args, warnings] = p.llama_args("m", {});
    CHECK_EQ(args, (std::vector<std::string>{"--model", "/m.gguf"}));
    CHECK_EQ(warnings.size(), 4u);
}

TEST(presets_ids_and_values) {
    CHECK_EQ(section_for("llamacpp::org/m:Q4"), std::string("org/m:Q4"));
    CHECK_EQ(section_for("mlx::org/m"), std::string("mlx:org/m"));
    CHECK_EQ(section_for("plain"), std::string("plain:"));
    CHECK_EQ(val(model_id_for("custom-lab-1:gpt")), std::string("custom-lab-1::gpt"));
    CHECK_EQ(val(model_id_for("custom-:x")), std::string("llamacpp::custom-:x"));
    CHECK_EQ(val(model_id_for("org/m:Q4")), std::string("llamacpp::org/m:Q4"));
    CHECK(!model_id_for("*"));
    CHECK_EQ(encode_value(Json(true)), std::string("1"));
    CHECK_EQ(encode_value(Json("a\\b\r\nc")), std::string("a\\\\b\\nc"));
    CHECK_EQ(decode_value("a\\\\b\\nc"), std::string("a\\b\nc"));
    CHECK_EQ(decode_value("no newline \\t"), std::string("no newline \\t"));
    CHECK_EQ(form_for(std::nullopt).size(), 4u);
    CHECK_EQ(form_for("llamacpp::x").size(), 6u);
    CHECK_EQ(form_for("mlx::x").size(), 2u);   // MLX is gone: an old mlx: section gets the common forms only
    CHECK_EQ(form_for("ollama::x").size(), 2u);
}

TEST(presets_byte_for_byte_with_python) {
    // Goldens made once by the Python app (the removed presets_interop.py, see docs/status/cleanup2.md):
    // fixtures/presets_python/{ops,legacy,blank}.ini ("write") and read_ops.json ("read" of ops.ini).
    auto d = scratch("p_interop");
    const fs::path gold = fs::path(WP05_FIXTURES) / "presets_python";
    for (const char* f : {"ops.ini", "legacy.ini", "blank.ini"}) fs::copy_file(gold / f, d / f, fs::copy_options::overwrite_existing);
    // 1. Files the Python app wrote come back byte for byte through the C++ reader and writer.
    for (const char* f : {"ops.ini", "legacy.ini", "blank.ini"}) {
        const std::string original = wp05::read(d / f);
        Presets p(d / f);
        CHECK_EQ(p.text(), original);
        fs::copy_file(d / f, d / (std::string("cpp-") + f), fs::copy_options::overwrite_existing);
        Presets q(d / (std::string("cpp-") + f));
        REQUIRE(q.save());
        CHECK_EQ(wp05::read(d / (std::string("cpp-") + f)), original);
    }
    // 2. The same operations in C++ produce the same bytes as Python's.
    auto opts = parse_llama_help("-c,    --ctx-size N       size\n--jinja, --no-jinja       use jinja\n-fa,   --flash-attn [on|off|auto]   fa\n"
                                 "--offline        off\n-ngl, --gpu-layers N   layers\n--temp N   temperature\n--fit-target N  margin\n"
                                 "--mmproj FILE  projector\n-m, --model FNAME  model\n");
    {
        Presets p(d / "cpp-ops-fresh.ini");
        REQUIRE(p.ensure("org/m:Q4_K_M", {{"model", "/x/m.gguf"}, {"mmproj", "/x/mm.gguf"}, {"skip", ""}},
                         "Added automatically when this model was found on disk."));
        REQUIRE(p.update("org/m:Q4_K_M", Json::object({{"ctx-size", Json(8192)}, {"temp", Json(0.5)},
                                                        {"astrala-system-prompt", Json("a\nb\\c")}, {"jinja", Json(true)},
                                                        {"flash-attn", Json(false)}, {"top-k", Json(40)}})));
        REQUIRE(p.update("*", Json::object({{"fit-target", Json(1024)}, {"host", Json("0.0.0.0")}})));
        REQUIRE(p.ensure("mlx:org/x", {{"astrala-mlx-backend", "vlm"}}));
        REQUIRE(p.update("org/m:Q4_K_M", Json::object({{"temp", Json()}, {"seed", Json("")}})));
        REQUIRE(p.set_raw("ollama:llama3", "temp = 0.2\n; c\n[bad]\n\n"));
        REQUIRE(p.ensure("custom-lab:gpt", {{"temp", "0.7"}}, "two\nlines"));
        REQUIRE(p.remove("mlx:org/x"));
        CHECK_EQ(wp05::read(d / "cpp-ops-fresh.ini"), wp05::read(d / "ops.ini"));
    }
    // 3. Python read the same bytes (checked equal above) and interpreted them as C++ does (values, llama args,
    //    sampling).
    auto j = Json::parse(wp05::read(gold / "read_ops.json"));
    REQUIRE(j.has_value());
    Presets p(d / "cpp-ops-fresh.ini");
    CHECK_EQ((*j)["text"].str(), p.text());
    for (const auto& s : p.sections()) CHECK_EQ((*j)["sections"][s].dump(), kv_to_json(p.get(s)).dump());
    for (const auto& s : p.llama_sections()) {
        auto [args, warnings] = p.llama_args(s, opts);
        Json a = Json::array(), w = Json::array();
        for (const auto& x : args) a.push_back(Json(x));
        for (const auto& x : warnings) w.push_back(Json(x));
        CHECK_EQ((*j)["args"][s].dump(), Json(Json::Array{a, w}).dump());
    }
    for (const auto& s : p.sections()) {
        if (s == "*") continue;
        CHECK_EQ((*j)["sampling"][s].dump(), p.sampling(*model_id_for(s)).dump());
    }
}

TEST(presets_hostile_text_never_crashes) {
    wp05::Rng rng(0x5eed0005ULL);
    const std::string base = "; c\n[*]\nctx-size = 1\n; lead\n[a/b:Q4]\nmodel = /m.gguf\nastrala-system-prompt = x\\ny\n[mlx:o/r]\n  orrery-x = 1\n";
    auto d = scratch("p_mut");
    Presets p(d / "m.ini");
    for (int i = 0; i < 3000; ++i) {
        const std::string t = wp05::mutate(base, rng);
        REQUIRE(p.set_text(t));
        for (const auto& s : p.sections()) {
            (void)p.get(s);
            (void)p.llama_args(s, {});
        }
        Presets again(d / "m.ini");   // what was written parses again (not always to the same text: Python neither)
        (void)again.text();
    }
}

// ------------------------------------------------------------------ GGUF

TEST(gguf_reads_wanted_keys_and_template) {
    wp05::Gguf g;
    g.head(5).kv_str("general.architecture", "llama").kv_u32("llama.context_length", 8192)
        .kv_str("tokenizer.chat_template", "{{ messages }}").kv_str("tokenizer.ggml.model", "gpt2");
    // a skipped string array (not wanted)
    g.str("tokenizer.ggml.tokens").u32(9).u32(8).u64(2).str("a").str("bb");
    auto j = parse_gguf_metadata(g.b);
    REQUIRE(j.has_value());
    CHECK_EQ((*j)["general.architecture"].str(), std::string("llama"));
    CHECK_EQ((*j)["llama.context_length"].int_or(0), 8192);
    CHECK_EQ(val(gguf_chat_template(*j)), std::string("{{ messages }}"));
    CHECK(!j->contains("tokenizer.ggml.model"));
    CHECK(!j->contains("tokenizer.ggml.tokens"));
    CHECK_EQ((*j)["__gguf__"]["kv_count"].int_or(0), 5);
}

TEST(gguf_hostile_headers) {
    auto bad = [](const std::string& data, std::string_view want) {
        auto r = parse_gguf_metadata(data);
        if (r.has_value()) return false;
        return want.empty() || r.error().message.find(want) != std::string::npos;
    };
    CHECK(bad("GGUF", "too small"));
    CHECK(bad(std::string(24, 'x'), "bad magic"));
    CHECK(bad(wp05::Gguf{}.head(0, 7).b, "unsupported GGUF version 7"));
    CHECK(bad(wp05::Gguf{}.head(1ull << 40).b, "absurd GGUF kv count"));
    CHECK(bad(wp05::Gguf{}.head(1).u64(1ull << 62).b + std::string(8, 'a'), "absurd GGUF string length"));
    CHECK(bad(wp05::Gguf{}.head(1).u64(1000).b + "general.x", "truncated"));
    {   // huge array count
        wp05::Gguf g;
        g.head(1).str("general.a").u32(9).u32(0).u64(1ull << 40);
        CHECK(bad(g.b, "absurd GGUF array length"));
    }
    {   // array count fits the limit but not the file
        wp05::Gguf g;
        g.head(1).str("general.a").u32(9).u32(10).u64(1ull << 27);
        CHECK(bad(g.b, "truncated"));
    }
    {   // nested arrays beyond the nesting limit
        wp05::Gguf g;
        g.head(1).str("general.a").u32(9);
        for (int i = 0; i < 100; ++i) g.u32(9).u64(1);
        g.u32(4).u64(0);
        CHECK(bad(g.b, "nested too deeply"));
    }
    {   // unknown value type
        wp05::Gguf g;
        g.head(1).str("general.a").u32(77);
        CHECK(bad(g.b, "unknown GGUF value type 77"));
    }
    // Truncation at every byte offset of a valid header: an error, never a crash.
    wp05::Gguf g;
    g.head(3).kv_str("general.architecture", "qwen2").kv_str("tokenizer.chat_template", "{% for m in messages %}{{m}}{% endfor %}");
    g.str("qwen2.attention.head_count_kv").u32(9).u32(4).u64(3).u32(1).u32(2).u32(3);
    REQUIRE(parse_gguf_metadata(g.b).has_value());
    CHECK_EQ((*parse_gguf_metadata(g.b))["qwen2.attention.head_count_kv"].size(), 3u);
    for (std::size_t n = 0; n < g.b.size(); ++n) CHECK(!parse_gguf_metadata(g.b.substr(0, n)).has_value());
}

TEST(gguf_mutation_loop) {
    wp05::Rng rng(0x6a0f5eedULL);
    wp05::Gguf g;
    g.head(5).kv_str("general.architecture", "llama").kv_u32("llama.block_count", 32)
        .kv_str("tokenizer.chat_template", "{{ bos_token }}{% for m in messages %}{{ m.content }}{% endfor %}");
    g.str("general.tags").u32(9).u32(9).u64(2).u32(8).u64(1).str("x").u32(5).u64(2).u32(1).u32(2);
    g.str("tokenizer.ggml.scores").u32(9).u32(6).u64(4).u32(0).u32(0).u32(0).u32(0);
    GgufOptions opt;
    opt.max_array = 16;
    std::size_t ok = 0, err = 0;
    for (int i = 0; i < 20000; ++i) {
        const std::string m = wp05::mutate(g.b, rng);
        auto r = parse_gguf_metadata(m, opt);
        (r ? ok : err)++;
    }
    CHECK(ok > 0);
    CHECK(err > 0);
}

TEST(gguf_reads_a_file) {
    auto d = scratch("gguf_file");
    wp05::Gguf g;
    g.head(1).kv_str("general.name", "Tiny");
    write(d / "t.gguf", g.b);
    auto j = read_gguf_metadata(d / "t.gguf");
    REQUIRE(j.has_value());
    CHECK_EQ((*j)["general.name"].str(), std::string("Tiny"));
    CHECK(!read_gguf_metadata(d / "missing.gguf").has_value());
}

// ------------------------------------------------------------------ classify (hub.py)

namespace {
Json cls(std::vector<std::string> files, const Json* config = nullptr, std::vector<std::string> tags = {},
         std::optional<std::string> library = {}, std::optional<std::string> pipeline = {}, std::string repo = "") {
    RepoMeta m{config, std::move(tags), std::move(library), std::move(pipeline), std::move(repo)};
    return classify(files, m);
}
}   // namespace

TEST(classify_cases) {
    auto g = cls({"m-Q4_K_M.gguf", "mmproj-f16.gguf"}, nullptr, {}, {}, {}, "org/x-GGUF");
    CHECK_EQ(g["type"].str(), std::string("gguf"));
    CHECK(g["vision"].truthy());
    CHECK_EQ(g["task"].str(), std::string("chat"));
    CHECK_EQ(g.dump(), std::string(R"({"type":"gguf","vision":true,"embedding":false,"reason":"GGUF weights: runs on llama.cpp.","task":"chat","audio":false})"));
    CHECK_EQ(std::string(cls({"mmproj-f16.gguf", "draft-x.gguf"})["type"].str()), std::string("unsupported"));
    CHECK_EQ(std::string(cls({"nomic-embed-Q8_0.gguf"}, nullptr, {}, {}, {}, "nomic/embed-gguf")["task"].str()), std::string("embedding"));
    Json q = Json::object({{"quantization", Json::object({{"bits", Json(4)}})}, {"model_type", Json("qwen2")}});
    auto m = cls({"config.json", "model.safetensors"}, &q, {}, {}, {}, "mlx-community/Qwen");
    CHECK_EQ(m["type"].str(), std::string("mlx"));
    CHECK(!m["vision"].truthy());
    Json bert = Json::object({{"model_type", Json("bert")}});
    auto e = cls({"config.json", "model.safetensors", "modules.json"}, &bert, {}, {}, {}, "sentence-transformers/all-MiniLM-L6-v2");
    CHECK_EQ(e["type"].str(), std::string("embedding"));
    CHECK_EQ(e["reason"].str(), std::string("Sentence-embedding model for knowledge bases."));
    Json mpnet = Json::object({{"model_type", Json("mpnet")}});
    CHECK(cls({"model.safetensors"}, &mpnet)["reason"].str().find("'mpnet'") != std::string::npos);
    Json mf = Json::object({{"model_file", Json("arch.py")}});
    CHECK(cls({"config.json", "model.safetensors"}, &mf, {"mlx"})["reason"].str().find("custom code") != std::string::npos);
    CHECK(cls({"pytorch_model.bin"})["reason"].str().find("PyTorch") != std::string::npos);
    CHECK_EQ(std::string(cls({"model.onnx"})["reason"].str()), std::string("ONNX weights are not supported."));
    CHECK_EQ(std::string(cls({"README.md"})["reason"].str()), std::string("No MLX or GGUF weights found in this repo."));
    auto stt = cls({"config.json", "weights.safetensors"}, nullptr, {}, {}, {"automatic-speech-recognition"}, "mlx-community/whisper-tiny");
    CHECK_EQ(stt["type"].str(), std::string("stt"));
    CHECK_EQ(stt["task"].str(), std::string("stt"));
    CHECK_EQ(std::string(cls({"kokoro-v1_0.safetensors", "voices/af.safetensors"}, nullptr, {}, {}, {}, "hexgrad/Kokoro-82M")["type"].str()), std::string("unsupported"));
    CHECK_EQ(std::string(cls({"kokoro-v1_0.safetensors", "voices/af.safetensors"}, nullptr, {}, {}, {}, "hexgrad/Kokoro-82M")["task"].str()), std::string("tts"));
    CHECK_EQ(std::string(cls({"model_index.json", "vae/x.safetensors"})["task"].str()), std::string("image"));
    CHECK_EQ(std::string(cls({"model.safetensors"}, nullptr, {}, {}, {}, "BAAI/bge-reranker-v2")["task"].str()), std::string("reranker"));
    Json audio = Json::object({{"audio_config", Json::object()}, {"quantization", Json(1)}});
    CHECK(cls({"config.json", "model.safetensors"}, &audio, {}, {}, {}, "mlx-community/Qwen2-Audio")["audio"].truthy());
}

TEST(reasoning_options_of_the_startup_form) {   // the form's list and the shared list of settings stay the same
    bool found = false;
    for (const auto& group : form_for("llamacpp::x").items())
        for (const auto& f : group["fields"].items()) {
            if (f["key"].string_or("") != "astrala-reasoning") continue;
            found = true;
            REQUIRE(f["options"].size() == feat_providers::kReasoningSettings.size() + 1);
            for (std::size_t i = 0; i < feat_providers::kReasoningSettings.size(); ++i)
                CHECK_EQ(f["options"][i + 1].str(), std::string(feat_providers::kReasoningSettings[i]));
        }
    CHECK(found);
}

TEST(gguf_companions) {   // the file names of the official and community Muse Glimmer 1.5 repos
    CHECK_EQ(gguf_role("dflash-Muse-Glimmer-1.5-30B-INT4-Q4_K.gguf"), std::string("draft"));
    CHECK_EQ(gguf_role("dflash/dflash-Muse-Glimmer-1.5-30B-BF16.gguf"), std::string("draft"));
    CHECK_EQ(gguf_role("mmproj-Muse-Glimmer-1.5-30B-INT4.gguf"), std::string("mmproj"));
    CHECK_EQ(gguf_role("Muse-Glimmer-1.5-30B-INT4-Q4_K.gguf"), std::string("model"));
    for (const char* f : {"eagle3-x-Q8_0.gguf", "dspark-x-Q8_0.gguf"}) CHECK_EQ(gguf_role(f), std::string("draft"));
    CHECK(is_companion_drafter("Some-Model-DFlash-Q8_0.gguf") && !is_companion_drafter("mtp-x-Q4_K_M.gguf"));
    CHECK_EQ(gguf_quant("Muse-Glimmer-1.5-30B-INT4-Q4_K.gguf"), std::string("Q4_K"));
    CHECK_EQ(gguf_quant("Muse-Glimmer-1.5-30B-NVFP4.gguf"), std::string("NVFP4"));
    CHECK_EQ(std::string(cls({"dflash-x-Q8_0.gguf", "mmproj-x.gguf"})["type"].str()), std::string("unsupported"));
}

TEST(gguf_names) {
    CHECK_EQ(gguf_role("x/mmproj-model-f16.gguf"), std::string("mmproj"));
    CHECK_EQ(gguf_role("MTP-x.gguf"), std::string("draft"));
    CHECK_EQ(gguf_role("x-lora-a.gguf"), std::string("other"));
    CHECK_EQ(gguf_role("config.json"), std::string("other"));
    CHECK_EQ(gguf_quant("Qwen3-8B-UD-Q4_K_XL.gguf"), std::string("UD-Q4_K_XL"));
    CHECK_EQ(gguf_quant("m.iq2_xxs-00001-of-00003.gguf"), std::string("IQ2_XXS"));
    CHECK_EQ(gguf_quant("model.gguf"), std::string("GGUF"));
    CHECK_EQ(gguf_stem("Q8_0/m-Q8_0-00002-of-00003.gguf"), std::string("Q8_0/m-Q8_0.gguf"));
    CHECK_EQ(gguf_split("m-00002-of-00003.gguf").value_or(std::pair{0, 0}).second, 3);
}
