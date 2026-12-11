// Port of the non-MLX cases of tests/unit/test_media.py test_classify_tasks and
// test_embedding_flag_and_audio_and_vision_flags (astrala/hub.py classify / media_task), builder port-u3, see
// cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3). The MLX cases (mlx-community whisper / Kokoro / pocket-tts / Qwen, MLX audio and
// vision chat) are not ported: MLX is removed (.scratch/NOPY.md).
#include <string>
#include <vector>

#include "astrala/feat_localmodels/library.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_localmodels;

namespace {

const std::vector<std::string> kW = {"config.json", "model.safetensors", "tokenizer.json"};

std::vector<std::string> plus(std::vector<std::string> a, std::initializer_list<std::string> b) {
    a.insert(a.end(), b);
    return a;
}

struct Case {
    std::vector<std::string> files;
    std::optional<Json> config;
    std::string repo;
    std::optional<std::string> pipeline;
    std::string task, type;
};

}   // namespace

TEST(classify_ported_tasks) {
    const std::vector<Case> cases = {
        {kW, Json::object({{"model_type", "whisper"}}), "openai/whisper-tiny", "automatic-speech-recognition", "stt", "unsupported"},
        {{"kokoro-v1_0.pth", "config.json"}, Json::object(), "hexgrad/Kokoro-82M", "text-to-speech", "tts", "unsupported"},
        {{"model_index.json", "transformer/a.safetensors", "vae/b.safetensors"}, std::nullopt, "black-forest-labs/FLUX.1-schnell",
         std::nullopt, "image", "unsupported"},
        {{"transformer/a.safetensors", "vae/b.safetensors", "text_encoder/c.safetensors"}, std::nullopt, "x/some-mflux-4bit",
         std::nullopt, "image", "unsupported"},
        {kW, Json::object({{"model_type", "bert"}, {"architectures", Json(Json::Array{Json("BertForSequenceClassification")})}}),
         "cross-encoder/ms-marco-MiniLM-L-6-v2", std::nullopt, "reranker", "unsupported"},
        {kW, Json::object({{"model_type", "xlm-roberta"}}), "BAAI/bge-reranker-v2-m3", "text-classification", "reranker", "unsupported"},
        {plus(kW, {"modules.json"}), Json::object({{"model_type", "bert"}}), "sentence-transformers/all-MiniLM-L6-v2", std::nullopt,
         "embedding", "embedding"},
        {{"m-Q4_K_M.gguf"}, std::nullopt, "org/Model-GGUF", std::nullopt, "chat", "gguf"},
    };
    for (const auto& c : cases) {
        RepoMeta m{c.config ? &*c.config : nullptr, {}, std::nullopt, c.pipeline, c.repo};
        const Json r = classify(c.files, m);
        const bool ok = r["task"].str() == c.task && r["type"].str() == c.type;
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "  %s: %s\n", c.repo.c_str(), r.dump().c_str());
        CHECK(r.contains("vision"));
        CHECK(r.contains("audio"));
        CHECK(r["reason"].truthy());
    }
}

TEST(classify_ported_embedding_flag_and_media_task) {
    const Json bert = Json::object({{"model_type", "bert"}});
    CHECK(classify(plus(kW, {"modules.json"}), RepoMeta{&bert, {}, std::nullopt, std::nullopt, "a/b"})["embedding"] == Json(true));
    const Json g = classify({"nomic-embed-Q8_0.gguf"}, RepoMeta{nullptr, {}, std::nullopt, std::string("feature-extraction"), "x/nomic-embed-GGUF"});
    CHECK(g["embedding"] == Json(true));
    CHECK_EQ(g["task"].str(), std::string("embedding"));
    CHECK(media_task({}, RepoMeta{nullptr, {"text-to-speech"}, std::nullopt, std::nullopt, "x/y"}) == std::optional<std::string>("tts"));
    CHECK(media_task({}, RepoMeta{nullptr, {}, std::string("diffusers"), std::nullopt, "x/y"}) == std::optional<std::string>("image"));
}

// tests/unit/test_parser.py::test_classify_model_files, line by line (the lines classify_cases / gguf_names in
// units_test.cpp do not make with these exact inputs).
TEST(classify_ported_model_files_from_test_parser) {
    const RepoMeta none{nullptr, {}, std::nullopt, std::nullopt, ""};
    const Json g = classify({"a-Q4_K_M.gguf", "mmproj-a-Q8_0.gguf"}, none);
    CHECK_EQ(g["type"].str(), std::string("gguf"));
    CHECK(g["vision"] == Json(true));
    CHECK_EQ(classify({"mmproj-a.gguf"}, none)["type"].str(), std::string("unsupported"));
    const Json q4 = Json::object({{"quantization", Json::object({{"bits", 4}})}});
    CHECK_EQ(classify({"config.json", "model.safetensors"}, RepoMeta{&q4, {}, std::nullopt, std::nullopt, ""})["type"].str(), std::string("mlx"));
    const Json vis = Json::object({{"quantization", Json::object()}, {"vision_config", Json::object()}});
    CHECK(classify({"config.json", "model.safetensors", "preprocessor_config.json"}, RepoMeta{&vis, {}, std::nullopt, std::nullopt, ""})["vision"].truthy());
    const Json bert = Json::object({{"model_type", "bert"}});
    CHECK_EQ(classify({"config.json", "model.safetensors", "modules.json"}, RepoMeta{&bert, {}, std::nullopt, std::nullopt, ""})["type"].str(),
             std::string("embedding"));
    const Json gpt2 = Json::object({{"model_type", "gpt2"}});
    CHECK_EQ(classify({"config.json", "model.safetensors"}, RepoMeta{&gpt2, {}, std::nullopt, std::nullopt, ""})["type"].str(), std::string("unsupported"));
    CHECK_EQ(classify({"model.onnx"}, none)["type"].str(), std::string("unsupported"));
    CHECK_EQ(gguf_role("mtp-x-Q4_K_M.gguf"), std::string("draft"));
    CHECK_EQ(gguf_role("x-Q4_K_M.gguf"), std::string("model"));
    CHECK_EQ(gguf_quant("Qwen-Q4_K_M.gguf"), std::string("Q4_K_M"));
    CHECK_EQ(gguf_quant("m.UD-Q2_K_XL-00001-of-00003.gguf"), std::string("UD-Q2_K_XL"));
    CHECK_EQ(gguf_quant("m-BF16.gguf"), std::string("BF16"));
}
