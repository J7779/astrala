// What a byte buffer really is, from its content only (never from a name or a Content-Type).
// Python reference: astrala/media.py (sniff_image), astrala/store.py (sniff_image), astrala/audioin.py (sniff),
// astrala/audiogen.py (sniff_audio), astrala/icons.py (sniff), astrala/extract.py (OCR magic),
// astrala/api_ollama.py (_mime), astrala/threed.py (GLB magic).
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace astrala::media {

using Bytes = std::span<const std::uint8_t>;

enum class Kind : std::uint8_t {
    unknown, png, jpeg, webp, gif, heic, avif, bmp, tiff, svg, html, pdf,
    wav, mp3, m4a, flac, ogg, webm, aiff, caf, glb,
};

// Short lower-case name ("png", "jpeg", "webm", ...; "unknown"). Never fails.
[[nodiscard]] std::string_view kind_name(Kind kind) noexcept;
// The media type the application serves this kind with ("image/png", ...; "application/octet-stream" for unknown).
[[nodiscard]] std::string_view mime_type(Kind kind) noexcept;
// True for png/jpeg/webp/gif/heic/avif/bmp/tiff (raster formats; svg and html are not images here).
[[nodiscard]] bool is_raster(Kind kind) noexcept;
// True for wav/mp3/m4a/flac/ogg/webm/aiff/caf.
[[nodiscard]] bool is_audio_container(Kind kind) noexcept;

// Full classification of every type the application accepts or refuses. Looks at no more than the first 8 KiB.
// Binary magics win over text: a PNG with HTML appended is png; SVG and HTML are recognised so they can be refused.
[[nodiscard]] Kind sniff(Bytes data) noexcept;

// ---- exact ports of the Python sniffers (same answers for the same bytes) ----
// store.sniff_image: "png" | "jpeg" | "webp" | "gif".
[[nodiscard]] std::optional<std::string_view> sniff_image_store(Bytes data) noexcept;
// media.sniff_image: "png" | "jpg" | "webp" (Python raises MediaError(502) for anything else).
[[nodiscard]] std::optional<std::string_view> sniff_image_media(Bytes data) noexcept;
// audioin.sniff: "wav" | "flac" | "ogg" | "aiff" | "caf" | "m4a" | "mp3" | "webm"; nullopt under 12 bytes.
[[nodiscard]] std::optional<std::string_view> sniff_audio_in(Bytes data) noexcept;
// audiogen.sniff_audio: any known audio container magic or an MPEG frame sync.
[[nodiscard]] bool sniff_audio_any(Bytes data) noexcept;
// icons.sniff: "PNG" | "JPEG" | "WEBP" | "SVG".
[[nodiscard]] std::optional<std::string_view> sniff_icon(Bytes data) noexcept;
// extract.ocr_image's gate: PNG/JPEG/GIF/TIFF/BMP/HEIC/WebP magic.
[[nodiscard]] bool ocr_image_magic(Bytes data) noexcept;
// api_ollama._mime on the decoded first bytes of a base64 image: image/jpeg|gif|webp, else image/png.
[[nodiscard]] std::string_view ollama_image_mime(Bytes head) noexcept;

}   // namespace astrala::media
