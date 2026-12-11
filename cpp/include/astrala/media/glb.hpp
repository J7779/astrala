// Binary glTF (GLB) validation before a 3D model file is stored or served.
// Python reference: astrala/threed.py (`files["glb"][:4] != b"glTF"` -> "wrote no GLB file"); the structural checks
// below follow the glTF 2.0 specification's GLB layout and are stricter than the Python code.
#pragma once

#include <astrala/base/result.hpp>
#include <astrala/media/sniff.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>

namespace astrala::media {

inline constexpr std::size_t kGlbMaxBytes = 512u * 1024 * 1024;
inline constexpr std::size_t kGlbMaxJsonBytes = 64u * 1024 * 1024;

struct GlbInfo {
    std::uint32_t version = 0;
    std::uint32_t length = 0;
    Bytes json;                    // the JSON chunk's bytes (view into the input; trailing space padding included)
    std::optional<Bytes> bin;      // the BIN chunk if present
};

// threed.py's check: the file starts with "glTF".
[[nodiscard]] bool glb_magic_ok(Bytes data) noexcept;

// Header magic "glTF", version 2, header length == buffer size, first chunk JSON (4-byte aligned, inside the file,
// <= max_json), optional second chunk BIN, nothing but whole chunks after it. "parse" (400) or "limit" (413).
[[nodiscard]] Result<GlbInfo> validate_glb(Bytes data, std::size_t max_bytes = kGlbMaxBytes,
                                           std::size_t max_json = kGlbMaxJsonBytes);

}   // namespace astrala::media
