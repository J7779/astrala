// WP-09 feat_publish: custom agent icons. Python reference: astrala/icons.py.
// Uploaded images are never stored or served as they arrived: PNG/JPEG/WebP are probed by our own bounded parser,
// decoded in the sandboxed astrala-media-probe child and re-encoded as metadata-free PNG (256 and 64 px); SVG goes
// through a strict allow-list sanitiser (own XML reader: no DOCTYPE, no entities, no processing instructions) and is
// served with a CSP that forbids scripts and network access.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::feat_publish::icons {

inline constexpr std::size_t kMaxUploadBytes = 2 * 1024 * 1024;   // MAX_UPLOAD_BYTES
inline constexpr std::size_t kMaxSvgBytes = 256 * 1024;           // MAX_SVG_BYTES
inline constexpr std::uint64_t kMaxPixels = 16'000'000;           // MAX_PIXELS
inline constexpr std::uint32_t kMaxSide = 8192;                   // MAX_SIDE
inline constexpr std::size_t kMaxSvgElements = 3000;              // MAX_SVG_ELEMENTS
inline constexpr std::size_t kMaxSvgDepth = 48;                   // MAX_SVG_DEPTH
inline constexpr std::size_t kMaxValueChars = 20'000;             // _value_ok
inline constexpr std::size_t kParseDepthCeiling = 256;            // the XML reader refuses deeper nesting outright
inline constexpr std::string_view kServeCsp = "default-src 'none'; style-src 'unsafe-inline'; sandbox";

// IconError: Error{"icon", <Python's text>, 400}.
// icons.sniff: "PNG" | "JPEG" | "WEBP" | "SVG", or nullopt.
[[nodiscard]] std::optional<std::string_view> sniff(std::string_view data) noexcept;
// icons.sanitize_svg: a clean copy (ElementTree's serialisation, byte for byte) or an "icon" error.
[[nodiscard]] Result<std::string> sanitize_svg(std::string_view data);
// icons.raster_to_png: {256 px PNG, 64 px PNG} of the centred square. Decoding runs in astrala-media-probe.
[[nodiscard]] Result<std::pair<std::string, std::string>> raster_to_png(std::string_view data, std::string_view kind,
                                                                        const std::filesystem::path& work);
// icons.process: [(file name, bytes)], the icon itself first.
[[nodiscard]] Result<std::vector<std::pair<std::string, std::string>>> process(std::string_view data,
                                                                               std::optional<std::string_view> content_type,
                                                                               const std::filesystem::path& work);
// icons.store: writes the files (0600, atomically) and returns "/icons/<first name>".
[[nodiscard]] Result<std::string> store(const std::vector<std::pair<std::string, std::string>>& files,
                                        const std::filesystem::path& folder);
[[nodiscard]] bool name_ok(std::string_view name) noexcept;        // NAME_RE
[[nodiscard]] bool ref_ok(std::string_view ref) noexcept;          // REF_RE
[[nodiscard]] std::optional<std::string> small_ref(std::string_view ref);
// The file behind /icons/<name>, only for generated names that exist as regular files.
[[nodiscard]] std::optional<std::filesystem::path> resolve(std::string_view name, const std::filesystem::path& folder);
// Removes the files behind a reference; returns how many were removed. Malformed references are ignored.
int remove(std::string_view ref, const std::filesystem::path& folder) noexcept;
[[nodiscard]] std::vector<std::pair<std::string, std::string>> headers(std::string_view name);
[[nodiscard]] std::string_view media_type(std::string_view name) noexcept;

}   // namespace astrala::feat_publish::icons
