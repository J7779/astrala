// The platform-neutral part of the image API (shared by image_codec.cpp on macOS and image_codec_ffmpeg.cpp
// elsewhere): the RGBA buffer, thumbnail sizing, cropping and data URLs.
#include <astrala/media/image.hpp>

#include <algorithm>
#include <cmath>
#include <format>

namespace astrala::media {
namespace {

constexpr std::uint32_t kMaxCreatedSide = kImageMaxSide * 4;   // RgbaImage::create's own ceiling

}   // namespace

Result<RgbaImage> RgbaImage::create(std::uint32_t width, std::uint32_t height) {
    if (width == 0 || height == 0 || width > kMaxCreatedSide || height > kMaxCreatedSide)
        return fail("limit", std::format("Image size {} x {} is out of range.", width, height), 413);
    std::size_t bytes = 0;
    if (__builtin_mul_overflow(std::size_t{width}, std::size_t{height}, &bytes) || __builtin_mul_overflow(bytes, 4u, &bytes))
        return fail("limit", "Image size overflows.", 413);
    RgbaImage img;
    img.width_ = width;
    img.height_ = height;
    img.pixels_.assign(bytes, 0);
    return img;
}

Result<RgbaImage> thumbnail(const RgbaImage& image, std::uint32_t max_side) {
    if (max_side == 0) return fail("invalid", "max_side must be positive.", 400);
    const std::uint32_t w = image.width(), h = image.height();
    if (w <= max_side && h <= max_side) return resize(image, w, h);   // a copy
    // PIL Image.thumbnail: the long side becomes max_side, the other keeps the aspect ratio (rounded, >= 1).
    const double scale = static_cast<double>(max_side) / std::max(w, h);
    const auto other = [&](std::uint32_t v) {
        return static_cast<std::uint32_t>(std::max(1.0, std::round(static_cast<double>(v) * scale)));
    };
    return w >= h ? resize(image, max_side, other(h)) : resize(image, other(w), max_side);
}

Result<RgbaImage> crop(const RgbaImage& image, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
    if (w == 0 || h == 0 || x > image.width() || y > image.height() || w > image.width() - x || h > image.height() - y)
        return fail("invalid", "The crop rectangle is outside the image.", 400);
    auto out = RgbaImage::create(w, h);
    if (!out) return out;
    for (std::uint32_t r = 0; r < h; ++r) {
        const auto src = image.row(y + r).subspan(std::size_t{x} * 4, std::size_t{w} * 4);
        std::ranges::copy(src, out->row(r).begin());
    }
    return out;
}

Result<RgbaImage> center_square(const RgbaImage& image) {
    const std::uint32_t side = std::min(image.width(), image.height());
    return crop(image, (image.width() - side) / 2, (image.height() - side) / 2, side, side);
}

Result<std::string> image_data_url(Bytes data) {
    const auto kind = sniff_image_store(data);
    if (!kind) return fail("unsupported", "Not a PNG, JPEG, WebP or GIF image.", 415);
    static constexpr std::string_view abc = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out = std::format("data:image/{};base64,", *kind);
    out.reserve(out.size() + (data.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 2 < data.size(); i += 3) {
        const std::uint32_t v = (std::uint32_t{data[i]} << 16) | (std::uint32_t{data[i + 1]} << 8) | data[i + 2];
        for (int s = 18; s >= 0; s -= 6) out.push_back(abc[(v >> s) & 63u]);
    }
    if (const std::size_t rest = data.size() - i; rest > 0) {
        std::uint32_t v = std::uint32_t{data[i]} << 16;
        if (rest == 2) v |= std::uint32_t{data[i + 1]} << 8;
        out.push_back(abc[(v >> 18) & 63u]);
        out.push_back(abc[(v >> 12) & 63u]);
        out.push_back(rest == 2 ? abc[(v >> 6) & 63u] : '=');
        out.push_back('=');
    }
    return out;
}

}   // namespace astrala::media
