// Decoding, resizing and encoding through ImageIO + CoreGraphics (C APIs). Replaces PIL in astrala/icons.py
// (Image.open(formats=[kind]), exif_transpose, convert("RGBA"), crop, resize(LANCZOS), save PNG without info/EXIF),
// astrala/threed.py (image_dims) and astrala/store.py (file_to_data_url).
#include "detail.hpp"

#include <astrala/media/image.hpp>

#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <mutex>

namespace astrala::media {
namespace {

using detail::CfRef;

CFStringRef uti_for(Kind k) noexcept {
    switch (k) {
        case Kind::png: return CFSTR("public.png");
        case Kind::jpeg: return CFSTR("public.jpeg");
        case Kind::webp: return CFSTR("org.webmproject.webp");
        case Kind::gif: return CFSTR("com.compuserve.gif");
        default: return nullptr;
    }
}

CfRef<CFDictionaryRef> dict(std::span<const void*> keys, std::span<const void*> values) {
    return CfRef<CFDictionaryRef>(CFDictionaryCreate(kCFAllocatorDefault, keys.data(), values.data(),
                                                     static_cast<CFIndex>(keys.size()), &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks));
}

CfRef<CFNumberRef> number(int v) { return CfRef<CFNumberRef>(CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &v)); }
CfRef<CFNumberRef> number(double v) {
    return CfRef<CFNumberRef>(CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &v));
}

std::optional<std::int64_t> dict_int(CFDictionaryRef d, CFStringRef key) noexcept {
    const void* v = CFDictionaryGetValue(d, key);
    if (v == nullptr || CFGetTypeID(v) != CFNumberGetTypeID()) return std::nullopt;
    std::int64_t out = 0;
    // C API boundary: the value was checked to be a CFNumber just above.
    if (!CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberSInt64Type, &out)) return std::nullopt;
    return out;
}

CfRef<CGColorSpaceRef> srgb() { return CfRef<CGColorSpaceRef>(CGColorSpaceCreateWithName(kCGColorSpaceSRGB)); }

// Draws `img` into a new w x h straight-alpha RGBA8 sRGB buffer with high-quality interpolation.
Result<RgbaImage> render(CGImageRef img, std::uint32_t w, std::uint32_t h) {
    auto out = RgbaImage::create(w, h);
    if (!out) return out;
    const auto cs = srgb();
    if (!cs) return fail("internal", "No sRGB colour space.", 500);
    const CfRef<CGContextRef> ctx(CGBitmapContextCreate(out->pixels().data(), w, h, 8, out->stride(), cs.get(),
                                                        static_cast<std::uint32_t>(kCGImageAlphaPremultipliedLast) |
                                                            static_cast<std::uint32_t>(kCGBitmapByteOrder32Big)));
    if (!ctx) return fail("internal", "Could not create a drawing context.", 500);
    CGContextSetInterpolationQuality(ctx.get(), kCGInterpolationHigh);
    CGContextSetBlendMode(ctx.get(), kCGBlendModeCopy);
    CGContextDrawImage(ctx.get(), CGRectMake(0, 0, w, h), img);
    // Premultiplied -> straight alpha.
    auto px = out->pixels();
    for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
        const unsigned a = px[i + 3];
        if (a == 0 || a == 255) continue;
        for (std::size_t c = 0; c < 3; ++c) {
            const unsigned v = (px[i + c] * 255u + a / 2) / a;
            px[i + c] = static_cast<std::uint8_t>(std::min(v, 255u));
        }
    }
    return out;
}

// A CGImage over the buffer (no copy; valid while `image` lives). alpha=false ignores the alpha byte.
CfRef<CGImageRef> as_cgimage(const RgbaImage& image, bool alpha) {
    const auto px = image.pixels();
    const CfRef<CGDataProviderRef> prov(CGDataProviderCreateWithData(nullptr, px.data(), px.size(), nullptr));
    const auto cs = srgb();
    if (!prov || !cs) return {};
    const auto info = static_cast<std::uint32_t>(alpha ? kCGImageAlphaLast : kCGImageAlphaNoneSkipLast) |
                      static_cast<std::uint32_t>(kCGBitmapByteOrder32Big);
    return CfRef<CGImageRef>(CGImageCreate(image.width(), image.height(), 8, 32, image.stride(), cs.get(), info, prov.get(),
                                           nullptr, true, kCGRenderingIntentDefault));
}

Result<std::vector<std::uint8_t>> encode(const RgbaImage& image, CFStringRef uti, bool alpha, std::optional<double> quality) {
    if (image.width() == 0 || image.height() == 0) return fail("invalid", "Empty image.", 400);
    const auto img = as_cgimage(image, alpha);
    if (!img) return fail("internal", "Could not wrap the pixels.", 500);
    const CfRef<CFMutableDataRef> out(CFDataCreateMutable(kCFAllocatorDefault, 0));
    if (!out) return fail("internal", "Out of memory.", 500);
    const CfRef<CGImageDestinationRef> dest(CGImageDestinationCreateWithData(out.get(), uti, 1, nullptr));
    if (!dest) return fail("unsupported", "This system cannot write that image format.", 501);
    CfRef<CFDictionaryRef> props;
    CfRef<CFNumberRef> q;
    if (quality) {
        q = number(*quality);
        std::array<const void*, 1> k{kCGImageDestinationLossyCompressionQuality};
        std::array<const void*, 1> v{q.get()};
        props = dict(k, v);
    }
    // Only the pixels are added: no source properties, so no EXIF/GPS/XMP/IPTC/text can be carried over.
    CGImageDestinationAddImage(dest.get(), img.get(), props.get());
    if (!CGImageDestinationFinalize(dest.get())) return fail("internal", "The image could not be encoded.", 500);
    const CFIndex n = CFDataGetLength(out.get());
    const UInt8* p = CFDataGetBytePtr(out.get());
    if (n <= 0 || p == nullptr) return fail("internal", "The encoder produced nothing.", 500);
    const std::span<const std::uint8_t> bytes(p, static_cast<std::size_t>(n));
    return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
}

int clamp_quality(int q) noexcept { return std::clamp(q, 1, 100); }

}   // namespace

Result<RgbaImage> decode_image(Bytes data, const ImageLimits& limits, std::uint32_t max_side) {
    auto info = probe_image(data, limits);
    if (!info) return std::unexpected(info.error());
    const CFStringRef uti = uti_for(info->kind);
    if (uti == nullptr) return fail("unsupported", "Only PNG, JPEG, WebP and GIF images are decoded.", 415);
    const auto cfdata = detail::borrow_data(data);
    if (!cfdata) return fail("internal", "Out of memory.", 500);
    std::array<const void*, 2> ok{kCGImageSourceTypeIdentifierHint, kCGImageSourceShouldCache};
    std::array<const void*, 2> ov{uti, kCFBooleanFalse};
    const auto opts = dict(ok, ov);
    const CfRef<CGImageSourceRef> src(CGImageSourceCreateWithData(cfdata.get(), opts.get()));
    if (!src) return fail("parse", "The image could not be read.", 400);
    // ImageIO must see the same format our sniffing found (the hint does not restrict it by itself).
    const CFStringRef seen = CGImageSourceGetType(src.get());
    if (seen == nullptr || CFStringCompare(seen, uti, 0) != kCFCompareEqualTo)
        return fail("parse", "The image is not what its header says.", 400);
    if (CGImageSourceGetCount(src.get()) < 1) return fail("parse", "The image has no frames.", 400);
    const CfRef<CFDictionaryRef> props(CGImageSourceCopyPropertiesAtIndex(src.get(), 0, opts.get()));
    if (!props) return fail("parse", "The image could not be read.", 400);
    const auto pw = dict_int(props.get(), kCGImagePropertyPixelWidth);
    const auto ph = dict_int(props.get(), kCGImagePropertyPixelHeight);
    if (!pw || !ph || *pw != info->width || *ph != info->height)
        return fail("parse", "The image size does not match its header.", 400);
    const int full = static_cast<int>(std::max(info->width, info->height));
    const auto maxpx = number(full);
    std::array<const void*, 4> tk{kCGImageSourceCreateThumbnailFromImageAlways, kCGImageSourceCreateThumbnailWithTransform,
                                        kCGImageSourceThumbnailMaxPixelSize, kCGImageSourceShouldCacheImmediately};
    std::array<const void*, 4> tv{kCFBooleanTrue, kCFBooleanTrue, maxpx.get(), kCFBooleanTrue};
    const auto topts = dict(tk, tv);
    const CfRef<CGImageRef> img(CGImageSourceCreateThumbnailAtIndex(src.get(), 0, topts.get()));
    if (!img) return fail("parse", "The image could not be decoded.", 400);
    const std::size_t w = CGImageGetWidth(img.get()), h = CGImageGetHeight(img.get());
    if (w != info->display_width() || h != info->display_height())
        return fail("parse", "The decoded image has an unexpected size.", 400);
    auto out = render(img.get(), static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
    if (!out || max_side == 0) return out;
    return thumbnail(*out, max_side);
}

Result<RgbaImage> resize(const RgbaImage& image, std::uint32_t width, std::uint32_t height) {
    if (image.width() == 0) return fail("invalid", "Empty image.", 400);
    const auto img = as_cgimage(image, true);
    if (!img) return fail("internal", "Could not wrap the pixels.", 500);
    return render(img.get(), width, height);
}

Result<std::vector<std::uint8_t>> encode_png(const RgbaImage& image) {
    return encode(image, CFSTR("public.png"), true, std::nullopt);
}

Result<std::vector<std::uint8_t>> encode_jpeg(const RgbaImage& image, int quality) {
    return encode(image, CFSTR("public.jpeg"), false, clamp_quality(quality) / 100.0);
}

bool webp_encoding_available() noexcept {
    const CfRef<CFArrayRef> types(CGImageDestinationCopyTypeIdentifiers());
    if (!types) return false;
    return CFArrayContainsValue(types.get(), CFRangeMake(0, CFArrayGetCount(types.get())), CFSTR("org.webmproject.webp"));
}

Result<std::vector<std::uint8_t>> encode_webp(const RgbaImage& image, int quality) {
    if (!webp_encoding_available()) return fail("unsupported", "This system's ImageIO cannot write WebP.", 501);
    return encode(image, CFSTR("org.webmproject.webp"), true, clamp_quality(quality) / 100.0);
}

Status restrict_image_decoders_process_wide() {
    static std::once_flag once;
    static OSStatus result = 0;
    std::call_once(once, [] {
        std::array<const void*, 4> types{CFSTR("public.png"), CFSTR("public.jpeg"), CFSTR("org.webmproject.webp"),
                                               CFSTR("com.compuserve.gif")};
        const CfRef<CFArrayRef> arr(CFArrayCreate(kCFAllocatorDefault, types.data(), types.size(), &kCFTypeArrayCallBacks));
        result = arr ? CGImageSourceSetAllowableTypes(arr.get()) : -1;
    });
    if (result != 0) return fail("internal", std::format("CGImageSourceSetAllowableTypes failed ({}).", result), 500);
    return {};
}

}   // namespace astrala::media
