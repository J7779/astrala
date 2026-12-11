// feat_knowledge (WP-08): the built-in sentence embedder. Python reference: astrala/embeddings.py (BertEmbedder,
// _erf_gelu, _gelu, _layer_norm, prefixes_for, DEFAULT_MODEL) and the `tokenizers` library it calls
// (Tokenizer.from_file with a BertNormalizer / BertPreTokenizer / WordPiece / Template- or BertProcessing
// tokenizer.json, enable_truncation(max_len), no padding). Weights come from model.safetensors only, read by the
// strict parser below; no other weight format is ever read. Matrix work uses Accelerate (BLAS).
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_knowledge {

// ------------------------------------------------------------------------------------------------ safetensors

inline constexpr std::uint64_t kSafetensorsMaxHeader = 16u * 1024 * 1024;           // JSON header bytes
inline constexpr std::uint64_t kSafetensorsMaxFile = 8ull * 1024 * 1024 * 1024;     // whole file
inline constexpr std::size_t kSafetensorsMaxTensors = 65'536;
inline constexpr std::size_t kSafetensorsMaxRank = 8;

enum class DType : std::uint8_t { f32, f16, bf16, f64, i64, i32, i16, i8, u8, boolean };

struct TensorInfo {
    std::string name;
    DType dtype = DType::f32;
    std::vector<std::uint64_t> shape;
    std::uint64_t begin = 0, end = 0;   // byte range inside the data section
};

// A parsed safetensors file: the validated header plus the raw bytes. Errors ("invalid", status 422) for: a file
// shorter than 8 bytes, a header length above kSafetensorsMaxHeader or past the end, a header that is not a JSON
// object (or not UTF-8, or not starting with '{'), duplicate keys, an entry that is not an object with exactly
// dtype/shape/data_offsets, an unknown dtype, a shape that is not a list of non-negative integers (rank above
// kSafetensorsMaxRank, product overflow), offsets that are not two integers begin <= end, a byte size that does not
// equal shape x dtype size, tensors that overlap, leave gaps, or do not cover the data section exactly.
class SafeTensors {
public:
    [[nodiscard]] static Result<SafeTensors> parse(std::string bytes);
    [[nodiscard]] static Result<SafeTensors> load(const std::filesystem::path& file);

    [[nodiscard]] const std::vector<TensorInfo>& tensors() const noexcept { return tensors_; }
    [[nodiscard]] const TensorInfo* find(std::string_view name) const noexcept;
    [[nodiscard]] const Json& metadata() const noexcept { return metadata_; }
    // The tensor converted to float32 (F32, F16, BF16, F64 only; "invalid" for integer and bool tensors).
    [[nodiscard]] Result<std::vector<float>> to_f32(const TensorInfo& t) const;

private:
    std::string bytes_;
    std::size_t data_start_ = 0;
    std::vector<TensorInfo> tensors_;
    Json metadata_;
};

// ------------------------------------------------------------------------------------------------ tokenizer

inline constexpr std::uint64_t kTokenizerJsonMax = 64u * 1024 * 1024;
inline constexpr std::size_t kMaxInputCharsPerWordDefault = 100;

// tokenizer.json of a BERT-family model: BertNormalizer, BertPreTokenizer, WordPiece, TemplateProcessing or
// BertProcessing, added tokens. Anything else is "unsupported". Thread-safe (const after construction).
class WordPieceTokenizer {
public:
    [[nodiscard]] static Result<WordPieceTokenizer> from_json(const Json& tokenizer_json);
    [[nodiscard]] static Result<WordPieceTokenizer> from_file(const std::filesystem::path& file);

    // Token ids of one text with the special tokens, truncated to max_length ids in total (0 = no truncation),
    // exactly as Tokenizer.encode(text) after enable_truncation(max_length).
    [[nodiscard]] std::vector<std::int64_t> encode(std::string_view text, std::size_t max_length) const;
    // The BertNormalizer output for a text (for tests).
    [[nodiscard]] std::u32string normalize(std::u32string_view text) const;
    [[nodiscard]] std::size_t vocab_size() const noexcept { return vocab_.size(); }

private:
    struct Added {
        std::u32string content;
        std::int64_t id = 0;
        bool single_word = false, lstrip = false, rstrip = false, normalized = false;
    };
    void word_piece(std::u32string_view word, std::vector<std::int64_t>& out) const;
    void encode_plain(std::u32string_view segment, std::vector<std::int64_t>& out) const;
    void split_added(std::u32string_view text, bool normalized_pass, std::vector<std::int64_t>& out) const;

    bool clean_text_ = true, chinese_ = true, strip_ = true, lowercase_ = true;
    std::map<std::u32string, std::int64_t, std::less<>> vocab_;
    std::u32string prefix_ = U"##";
    std::size_t max_chars_ = kMaxInputCharsPerWordDefault;
    std::int64_t unk_ = 0;
    std::vector<std::int64_t> before_, after_;   // special tokens around a single sequence
    std::vector<Added> added_;
};

// ------------------------------------------------------------------------------------------------ encoder

inline constexpr std::size_t kEmbedBatch = 16;               // BertEmbedder.embed(batch_size=16)
inline constexpr std::size_t kMaxSeqDefault = 256;           // max_len when sentence_bert_config.json is missing
inline constexpr std::uint64_t kConfigJsonMax = 4u * 1024 * 1024;

// embeddings.prefixes_for: (query prefix, passage prefix) for a model name.
[[nodiscard]] std::pair<std::string, std::string> prefixes_for(std::string_view name);

// A BERT encoder with sentence-transformers pooling, loaded from a model folder (config.json, model.safetensors,
// tokenizer.json, optional sentence_bert_config.json and 1_Pooling/config.json). Errors: "invalid" for a model
// that is not BERT ("The built-in encoder supports BERT-family models; this one is '<type>'."), missing or
// mis-shaped weights, bad config values. embed() is serialised by an internal mutex (Python: self._lock).
class BertEmbedder {
public:
    [[nodiscard]] static Result<std::unique_ptr<BertEmbedder>> load(const std::filesystem::path& folder);

    // L2-normalised float32 vectors, one per text, in input order.
    [[nodiscard]] std::vector<std::vector<float>> embed(const std::vector<std::string>& texts) const;
    [[nodiscard]] std::size_t dim() const noexcept { return dim_; }
    [[nodiscard]] std::size_t max_len() const noexcept { return max_len_; }
    [[nodiscard]] const WordPieceTokenizer& tokenizer() const noexcept { return *tok_; }

private:
    BertEmbedder() = default;
    struct Layer {
        std::vector<float> wq, bq, wk, bk, wv, bv, wo, bo, ln1w, ln1b, wi, bi, wo2, bo2, ln2w, ln2b;
    };
    [[nodiscard]] std::vector<float> encode_one(std::span<const std::int64_t> ids) const;

    std::unique_ptr<WordPieceTokenizer> tok_;
    std::size_t layers_ = 0, heads_ = 0, dim_ = 0, inter_ = 0, vocab_ = 0, positions_ = 0, max_len_ = kMaxSeqDefault;
    float eps_ = 1e-12F;
    bool erf_gelu_ = true, cls_pooling_ = false;
    std::vector<float> word_, pos_, type0_, ln_w_, ln_b_;
    std::vector<Layer> layer_;
    mutable std::mutex mu_;   // serialises embed() as Python's self._lock
};

}   // namespace astrala::feat_knowledge
