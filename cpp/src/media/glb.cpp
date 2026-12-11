// GLB validation. astrala/threed.py only checks the "glTF" magic (glb_magic_ok); validate_glb adds the glTF 2.0
// binary container rules (header length, chunk bounds and alignment, JSON then optional BIN).
#include "detail.hpp"

#include <astrala/media/glb.hpp>

namespace astrala::media {
namespace {

constexpr std::uint32_t kChunkJson = 0x4E4F534A;   // "JSON" little-endian
constexpr std::uint32_t kChunkBin = 0x004E4942;    // "BIN\0" little-endian
constexpr std::size_t kHeader = 12, kChunkHeader = 8, kMaxChunks = 1024;

auto bad(std::string_view why) { return fail("parse", std::string("Not a valid GLB file: ") + std::string(why) + ".", 400); }

}   // namespace

bool glb_magic_ok(Bytes data) noexcept { return detail::has_at(data, 0, "glTF"); }

Result<GlbInfo> validate_glb(Bytes data, std::size_t max_bytes, std::size_t max_json) {
    if (data.size() > max_bytes) return fail("limit", "The 3D model file is too large.", 413);
    if (!glb_magic_ok(data)) return bad("no glTF magic");
    const auto version = detail::le32(data, 4), length = detail::le32(data, 8);
    if (!version || !length) return bad("truncated header");
    if (*version != 2) return bad("not version 2");
    if (*length != data.size()) return bad("length does not match the file size");
    GlbInfo info{.version = *version, .length = *length, .json = {}, .bin = std::nullopt};
    std::size_t off = kHeader, index = 0;
    while (off < data.size()) {
        if (index >= kMaxChunks) return bad("too many chunks");
        const auto n = detail::le32(data, off), type = detail::le32(data, off + 4);
        if (!n || !type) return bad("truncated chunk header");
        if (*n % 4 != 0) return bad("chunk not 4-byte aligned");
        const auto body = detail::slice(data, off + kChunkHeader, *n);
        if (!body) return bad("chunk runs past the end");
        if (index == 0) {
            if (*type != kChunkJson) return bad("first chunk is not JSON");
            if (*n == 0) return bad("empty JSON chunk");
            if (*n > max_json) return fail("limit", "The 3D model's JSON is too large.", 413);
            info.json = *body;
        } else if (index == 1 && *type == kChunkBin) {
            info.bin = *body;
        } else if (*type == kChunkJson || *type == kChunkBin) {
            return bad("JSON/BIN chunk out of place");
        }   // other chunk types are ignored, as the specification requires
        off += kChunkHeader + *n;
        ++index;
    }
    if (index == 0) return bad("no JSON chunk");
    return info;
}

}   // namespace astrala::media
