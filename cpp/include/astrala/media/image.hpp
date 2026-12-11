// Images: header probing without decoding, decoding through ImageIO for allow-listed formats only, sRGB RGBA8
// buffers, high-quality resizing, metadata-free PNG/JPEG/WebP encoding, data URLs.
// Python reference: astrala/icons.py (raster_to_png, MAX_PIXELS/MAX_SIDE), astrala/threed.py (image_dims, side caps),
// astrala/store.py (save_data_url, file_to_data_url, MAX_IMAGE_BYTES), astrala/imagegen.py (png_size).
//
// Hostile media: probe_image() is this library's own bounded parser. decode_image() hands the bytes to Apple's
// ImageIO inside the calling process. To keep a framework crash out of the server, run decoding in a short-lived
// child (cpp/src/media/probe_main.cpp, target astrala-media-probe).
#pragma once

#include <astrala/base/result.hpp>
#include <astrala/media/sniff.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace astrala::media {

inline constexpr std::uint32_t kImageMaxSide = 8192;                 // icons.MAX_SIDE
inline constexpr std::uint64_t kImageMaxPixels = 16'000'000;         // icons.MAX_PIXELS (4000 x 4000)
inline constexpr std::size_t kImageMaxBytes = 20u * 1024 * 1024;     // store.MAX_IMAGE_BYTES, threed/videogen MAX_UPLOAD
inline constexpr std::uint32_t kImageMaxFrames = 10'000;             // frames counted while probing animations
inline constexpr std::size_t kImageMaxChunks = 100'000;              // PNG chunks / JPEG segments / GIF blocks walked

struct ImageLimits {
    std::uint32_t max_side = kImageMaxSide;      // width and height each
    std::uint64_t max_pixels = kImageMaxPixels;  // width * height (decoded RGBA = 4 bytes per pixel)
    std::size_t max_bytes = kImageMaxBytes;      // encoded input
    std::uint32_t min_side = 1;
};

struct ImageInfo {
    Kind kind = Kind::unknown;
    std::uint32_t width = 0;        // as stored (before EXIF orientation)
    std::uint32_t height = 0;
    std::uint32_t frames = 1;       // >1 for APNG / animated GIF / animated WebP
    bool has_alpha = false;
    std::uint8_t bit_depth = 8;     // per channel as stored
    std::uint8_t channels = 0;      // stored components (JPEG 1/3/4, PNG 1..4); 0 = not known from the header
    bool interlaced = false;        // Adam7 PNG / progressive JPEG / interlaced GIF
    std::uint8_t orientation = 1;   // EXIF orientation 1..8 (JPEG only; 1 elsewhere)
    // Width/height after applying the orientation (5..8 swap them).
    [[nodiscard]] std::uint32_t display_width() const noexcept { return orientation >= 5 ? height : width; }
    [[nodiscard]] std::uint32_t display_height() const noexcept { return orientation >= 5 ? width : height; }
};

// Type, size, frames, alpha from the headers only (PNG, JPEG, GIF, WebP, BMP); no pixel data is decompressed.
// Applies `limits` (bytes, min/max side, pixel count) so a decompression bomb is refused here.
// Errors: "unsupported" (415) for other kinds, "parse" (400) for damaged headers, "limit" (413) for caps.
[[nodiscard]] Result<ImageInfo> probe_image(Bytes data, const ImageLimits& limits = {});

// Straight (not premultiplied) 8-bit RGBA in sRGB, rows top to bottom, stride == width * 4.
class RgbaImage {
public:
    RgbaImage() = default;
    // A zeroed image; fails ("limit") if a side is 0, above kImageMaxSide * 4, or the byte size overflows.
    [[nodiscard]] static Result<RgbaImage> create(std::uint32_t width, std::uint32_t height);
    [[nodiscard]] std::uint32_t width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t height() const noexcept { return height_; }
    [[nodiscard]] std::size_t stride() const noexcept { return std::size_t{width_} * 4; }
    [[nodiscard]] std::span<std::uint8_t> pixels() noexcept { return pixels_; }
    [[nodiscard]] std::span<const std::uint8_t> pixels() const noexcept { return pixels_; }
    // One row (bounds-checked by the hardened span); y < height().
    [[nodiscard]] std::span<std::uint8_t> row(std::uint32_t y) noexcept { return std::span(pixels_).subspan(y * stride(), stride()); }
    [[nodiscard]] std::span<const std::uint8_t> row(std::uint32_t y) const noexcept {
        return std::span(pixels_).subspan(y * stride(), stride());
    }

private:
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    std::vector<std::uint8_t> pixels_;
};

// Decode the first frame of a PNG/JPEG/WebP/GIF (the decode allow-list; the kind comes from sniff(), ImageIO must
// agree, and its reported size must equal the probed one), apply EXIF orientation, convert to sRGB RGBA8.
// `max_side` > 0 additionally shrinks the result to fit (like PIL's Image.thumbnail).
[[nodiscard]] Result<RgbaImage> decode_image(Bytes data, const ImageLimits& limits = {}, std::uint32_t max_side = 0);

// Resample to exactly width x height with CoreGraphics high-quality interpolation.
[[nodiscard]] Result<RgbaImage> resize(const RgbaImage& image, std::uint32_t width, std::uint32_t height);
// Shrink (never enlarge) so both sides are <= max_side, keeping the aspect ratio (PIL thumbnail rounding).
[[nodiscard]] Result<RgbaImage> thumbnail(const RgbaImage& image, std::uint32_t max_side);
// The rectangle [x, x+w) x [y, y+h); fails if it is not inside the image or empty.
[[nodiscard]] Result<RgbaImage> crop(const RgbaImage& image, std::uint32_t x, std::uint32_t y, std::uint32_t w,
                                     std::uint32_t h);
// The centred square of side min(width, height) (icons.raster_to_png's crop).
[[nodiscard]] Result<RgbaImage> center_square(const RgbaImage& image);

// PNG of the pixels only: no EXIF, GPS, XMP, text chunks or source ICC profile carried over (sRGB tagged).
[[nodiscard]] Result<std::vector<std::uint8_t>> encode_png(const RgbaImage& image);
// JPEG (quality 1..100) of the pixels only; alpha is dropped (colour kept, like PIL convert("RGB")).
[[nodiscard]] Result<std::vector<std::uint8_t>> encode_jpeg(const RgbaImage& image, int quality = 90);
// True when ImageIO on this system can write WebP (CGImageDestinationCopyTypeIdentifiers).
[[nodiscard]] bool webp_encoding_available() noexcept;
// WebP (quality 1..100); "unsupported" (501) when webp_encoding_available() is false.
[[nodiscard]] Result<std::vector<std::uint8_t>> encode_webp(const RgbaImage& image, int quality = 80);

// "data:image/<png|jpeg|webp|gif>;base64,..." for an image whose sniffed kind is one of those (store.file_to_data_url).
[[nodiscard]] Result<std::string> image_data_url(Bytes data);

// Restrict ImageIO in this whole process to PNG/JPEG/WebP/GIF (CGImageSourceSetAllowableTypes; once per process).
// Meant for the probe child; the server process may also call it if nothing else in it needs other formats.
[[nodiscard]] Status restrict_image_decoders_process_wide();

}   // namespace astrala::media
