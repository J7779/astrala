// GGUF key/value header reader (port of astrala/modelinfo.py read_gguf_metadata / _parse_gguf / _gguf_value).
// Reads the header only, never tensor data. Every length and count from the file is checked against the limits
// below and against the bytes that remain before anything is allocated; nested arrays are limited in depth.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_localmodels {

inline constexpr std::uint64_t kGgufMaxString = 64ull * 1024 * 1024;   // _MAX_STR
inline constexpr std::uint64_t kGgufMaxArray = 1ull << 28;             // _MAX_ARRAY
inline constexpr std::uint64_t kGgufMaxKv = 1ull << 20;                // _MAX_KV
inline constexpr std::uint64_t kGgufDimArrayLimit = 4096;              // _DIM_ARRAY_LIMIT
inline constexpr std::size_t kGgufMaxKeptKeys = 16384;                 // kept keys (Json objects insert linearly)
inline constexpr int kGgufMaxNesting = 32;                             // nested arrays (Python: recursion limit)
inline constexpr std::size_t kGgufMaxLoadedBytes = 256ull * 1024 * 1024;   // total size of loaded values

struct GgufOptions {
    std::uint64_t max_array = 0;   // arrays longer than this are reported as {"__array__": type, "count": n}
    std::vector<std::string> want_prefixes{"general.", "tokenizer.chat_template", "clip.", "mtmd."};
};

// The kept keys (wanted prefixes, general.architecture, dimension keys) plus "__gguf__": {version, tensor_count,
// kv_count}. Errors: code "invalid" with Python's ValueError text ("not a GGUF file (bad magic)", "truncated GGUF
// header", "absurd GGUF string length N", ...), "io" when the file cannot be read.
[[nodiscard]] Result<Json> parse_gguf_metadata(std::string_view data, const GgufOptions& options = {});
[[nodiscard]] Result<Json> read_gguf_metadata(const std::filesystem::path& path, const GgufOptions& options = {});

// tokenizer.chat_template of a parsed header, if it is a string.
[[nodiscard]] std::optional<std::string> gguf_chat_template(const Json& metadata);

}   // namespace astrala::feat_localmodels
