// Header-only image probing (no pixel data is decompressed). Replaces PIL's Image.open(...).size checks in
// astrala/icons.py (raster_to_png: MAX_SIDE / MAX_PIXELS before load), astrala/threed.py (image_dims + side caps),
// astrala/imagegen.py (png_size). Formats: PNG (incl. APNG), JPEG (incl. EXIF orientation), GIF, WebP, BMP.
#include "detail.hpp"

#include <astrala/media/image.hpp>

#include <format>

namespace astrala::media {
namespace {

using detail::be16;
using detail::be32;
using detail::has_at;
using detail::le16;
using detail::le24;
using detail::le32;
using detail::slice;
using detail::u8;

constexpr std::uint32_t kPngMaxChunk = 0x7FFF'FFFFu;   // PNG spec: chunk length < 2^31

auto damaged(std::string_view what) { return fail("parse", std::format("The image is damaged ({}).", what), 400); }

bool png_depth_ok(std::uint8_t color, std::uint8_t depth) noexcept {
    switch (color) {
        case 0: return depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16;
        case 3: return depth == 1 || depth == 2 || depth == 4 || depth == 8;
        case 2: case 4: case 6: return depth == 8 || depth == 16;
        default: return false;
    }
}

Result<ImageInfo> probe_png(Bytes d) {
    ImageInfo info{.kind = Kind::png};
    if (be32(d, 8) != 13u || !has_at(d, 12, "IHDR")) return damaged("no IHDR");
    const auto w = be32(d, 16), h = be32(d, 20);
    const auto depth = u8(d, 24), color = u8(d, 25), comp = u8(d, 26), filter = u8(d, 27), lace = u8(d, 28);
    if (!w || !h || !depth || !color || !comp || !filter || !lace) return damaged("short header");
    if (*w > kPngMaxChunk || *h > kPngMaxChunk || !png_depth_ok(*color, *depth) || *comp != 0 || *filter != 0 || *lace > 1)
        return damaged("invalid IHDR");
    info.width = *w;
    info.height = *h;
    info.bit_depth = *depth;
    info.interlaced = *lace == 1;
    info.has_alpha = *color == 4 || *color == 6;
    info.channels = *color == 2 ? 3 : *color == 4 ? 2 : *color == 6 ? 4 : 1;
    std::size_t off = 8, chunks = 0;
    bool idat = false;
    while (true) {
        if (++chunks > kImageMaxChunks) return fail("limit", "The image has too many chunks.", 413);
        const auto len = be32(d, off);
        if (!len || *len > kPngMaxChunk) return damaged("truncated");
        const auto body = slice(d, off + 8, *len);
        if (!body || !slice(d, off + 8 + *len, 4)) return damaged("truncated");
        if (has_at(d, off + 4, "IDAT")) idat = true;
        if (has_at(d, off + 4, "tRNS")) info.has_alpha = true;
        if (has_at(d, off + 4, "acTL")) {
            const auto n = be32(*body, 0);
            if (!n || *n == 0) return damaged("acTL");
            if (*n > kImageMaxFrames) return fail("limit", "The animation has too many frames.", 413);
            info.frames = *n;
        }
        if (has_at(d, off + 4, "IEND")) break;
        off += std::size_t{*len} + 12;
    }
    if (!idat) return damaged("no image data");
    return info;
}

std::uint8_t exif_orientation(Bytes app1) noexcept {   // app1 = segment payload after the length
    if (!has_at(app1, 0, std::string_view("Exif\0\0", 6))) return 1;
    const Bytes t = app1.subspan(6);
    const bool le = has_at(t, 0, "II");
    if (!le && !has_at(t, 0, "MM")) return 1;
    auto r16 = [&](std::size_t o) { return le ? le16(t, o) : be16(t, o); };
    auto r32 = [&](std::size_t o) { return le ? le32(t, o) : be32(t, o); };
    if (r16(2) != 42u) return 1;
    const auto ifd = r32(4);
    if (!ifd) return 1;
    const auto count = r16(*ifd);
    if (!count) return 1;
    for (std::size_t i = 0; i < *count; ++i) {
        const std::size_t e = std::size_t{*ifd} + 2 + i * 12;
        const auto tag = r16(e), type = r16(e + 2);
        if (!tag || !type) return 1;
        if (*tag == 0x0112 && *type == 3) {
            const auto v = r16(e + 8);
            return v && *v >= 1 && *v <= 8 ? static_cast<std::uint8_t>(*v) : 1;
        }
    }
    return 1;
}

bool is_sof(std::uint8_t m) noexcept {
    return m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC;
}

Result<ImageInfo> probe_jpeg(Bytes d) {
    ImageInfo info{.kind = Kind::jpeg};
    std::size_t off = 2, segments = 0;
    bool sof = false;
    while (true) {
        if (++segments > kImageMaxChunks) return fail("limit", "The image has too many segments.", 413);
        if (u8(d, off) != 0xFF) return damaged("marker expected");
        while (u8(d, off) == 0xFF) ++off;   // fill bytes
        const auto m = u8(d, off);
        if (!m) return damaged("truncated");
        ++off;
        if (*m == 0xD9) return damaged("no scan");
        if ((*m >= 0xD0 && *m <= 0xD7) || *m == 0x01) continue;   // no length
        const auto len = be16(d, off);
        if (!len || *len < 2 || !slice(d, off, *len)) return damaged("truncated");
        const Bytes seg = d.subspan(off + 2, *len - 2u);
        if (*m == 0xE1 && info.orientation == 1) info.orientation = exif_orientation(seg);
        if (is_sof(*m)) {
            const auto p = u8(seg, 0), n = u8(seg, 5);
            const auto h = be16(seg, 1), w = be16(seg, 3);
            if (!p || !h || !w || !n || *h == 0 || *w == 0 || (*n != 1 && *n != 3 && *n != 4)) return damaged("SOF");
            info.width = *w;
            info.height = *h;
            info.bit_depth = *p;
            info.channels = *n;
            info.interlaced = *m == 0xC2 || *m == 0xC6 || *m == 0xCA || *m == 0xCE;
            sof = true;
        }
        off += *len;
        if (*m == 0xDA) break;   // entropy-coded data follows
    }
    if (!sof) return damaged("no frame header");
    // A complete file has an EOI marker after the scan; a file cut inside the scan does not.
    bool eoi = false;
    for (std::size_t i = d.size(); i >= off + 2; --i) {
        if (d[i - 2] == 0xFF && d[i - 1] == 0xD9) {
            eoi = true;
            break;
        }
    }
    if (!eoi) return damaged("truncated scan");
    return info;
}

// Skips GIF data sub-blocks starting at off; returns the offset after the terminator.
std::optional<std::size_t> gif_skip_blocks(Bytes d, std::size_t off, std::size_t& blocks) noexcept {
    while (true) {
        if (++blocks > kImageMaxChunks * 10) return std::nullopt;
        const auto n = u8(d, off);
        if (!n) return std::nullopt;
        ++off;
        if (*n == 0) return off;
        if (!slice(d, off, *n)) return std::nullopt;
        off += *n;
    }
}

Result<ImageInfo> probe_gif(Bytes d) {
    ImageInfo info{.kind = Kind::gif, .frames = 0};
    const auto w = le16(d, 6), h = le16(d, 8);
    const auto flags = u8(d, 10);
    if (!w || !h || !flags) return damaged("short header");
    info.width = *w;
    info.height = *h;
    info.channels = 1;
    std::size_t off = 13, blocks = 0;
    if (*flags & 0x80) off += 3u * (std::size_t{1} << ((*flags & 7u) + 1));
    while (true) {
        const auto b = u8(d, off);
        if (!b) {
            if (info.frames > 0) break;   // missing trailer after a complete frame: accepted (browsers do)
            return damaged("truncated");
        }
        if (*b == 0x3B) break;
        if (*b == 0x21) {
            const auto label = u8(d, off + 1);
            if (!label) return damaged("truncated");
            if (*label == 0xF9) {
                const auto packed = u8(d, off + 3);
                if (packed && (*packed & 1u)) info.has_alpha = true;
            }
            const auto next = gif_skip_blocks(d, off + 2, blocks);
            if (!next) return damaged("truncated");
            off = *next;
        } else if (*b == 0x2C) {
            const auto fl = u8(d, off + 9);
            if (!fl || !u8(d, off + 10)) return damaged("truncated");
            if (*fl & 0x40) info.interlaced = true;
            std::size_t p = off + 10;
            if (*fl & 0x80) p += 3u * (std::size_t{1} << ((*fl & 7u) + 1));
            if (!u8(d, p)) return damaged("truncated");   // LZW minimum code size
            const auto next = gif_skip_blocks(d, p + 1, blocks);
            if (!next) return damaged("truncated");
            off = *next;
            if (++info.frames > kImageMaxFrames) return fail("limit", "The animation has too many frames.", 413);
        } else {
            return damaged("unknown block");
        }
    }
    if (info.frames == 0) return damaged("no image");
    return info;
}

Result<ImageInfo> probe_webp(Bytes d) {
    ImageInfo info{.kind = Kind::webp};
    const auto riff = le32(d, 4);
    if (!riff || *riff < 4 || std::size_t{*riff} > d.size() - 8) return damaged("truncated");
    const Bytes body = d.subspan(12, std::size_t{*riff} - 4);   // chunks after "WEBP"
    auto chunk = [&](std::size_t off) -> std::optional<std::pair<std::size_t, Bytes>> {   // (fourcc offset, data)
        const auto n = le32(body, off + 4);
        if (!n) return std::nullopt;
        const auto data = slice(body, off + 8, *n);
        if (!data) return std::nullopt;
        return std::pair{off, *data};
    };
    const auto first = chunk(0);
    if (!first) return damaged("truncated");
    const Bytes c = first->second;
    if (has_at(body, 0, "VP8 ")) {
        if (!has_at(c, 3, "\x9d\x01\x2a")) return damaged("VP8 start code");
        const auto w = le16(c, 6), h = le16(c, 8);
        if (!w || !h) return damaged("truncated");
        info.width = *w & 0x3FFFu;
        info.height = *h & 0x3FFFu;
        info.channels = 3;
    } else if (has_at(body, 0, "VP8L")) {
        const auto bits = le32(c, 1);
        if (u8(c, 0) != 0x2F || !bits) return damaged("VP8L signature");
        info.width = (*bits & 0x3FFFu) + 1;
        info.height = ((*bits >> 14) & 0x3FFFu) + 1;
        info.has_alpha = ((*bits >> 28) & 1u) != 0;
        info.channels = info.has_alpha ? 4 : 3;
    } else if (has_at(body, 0, "VP8X")) {
        const auto flags = u8(c, 0);
        const auto w = le24(c, 4), h = le24(c, 7);
        if (!flags || !w || !h) return damaged("truncated");
        info.width = *w + 1;
        info.height = *h + 1;
        info.has_alpha = (*flags & 0x10u) != 0;
        const bool anim = (*flags & 0x02u) != 0;
        std::size_t off = 0, chunks = 0, frames = 0;
        bool image = false;
        while (off < body.size()) {
            if (++chunks > kImageMaxChunks) return fail("limit", "The image has too many chunks.", 413);
            const auto ch = chunk(off);
            if (!ch) return damaged("truncated");
            if (has_at(body, off, "ANMF")) ++frames;
            if (has_at(body, off, "VP8 ") || has_at(body, off, "VP8L") || has_at(body, off, "ANMF")) image = true;
            off += 8 + ch->second.size() + (ch->second.size() & 1u);
        }
        if (!image) return damaged("no image data");
        if (anim) {
            if (frames == 0) return damaged("animation without frames");
            if (frames > kImageMaxFrames) return fail("limit", "The animation has too many frames.", 413);
            info.frames = static_cast<std::uint32_t>(frames);
        }
        info.channels = info.has_alpha ? 4 : 3;
    } else {
        return damaged("unknown WebP chunk");
    }
    return info;
}

Result<ImageInfo> probe_bmp(Bytes d) {
    ImageInfo info{.kind = Kind::bmp};
    const auto dib = le32(d, 14);
    if (!dib) return damaged("truncated");
    if (*dib == 12) {
        const auto w = le16(d, 18), h = le16(d, 20);
        if (!w || !h) return damaged("truncated");
        info.width = *w;
        info.height = *h;
    } else {
        const auto w = le32(d, 18), h = le32(d, 22);
        const auto bpp = le16(d, 28);
        if (!w || !h || !bpp) return damaged("truncated");
        const auto sw = static_cast<std::int32_t>(*w), sh = static_cast<std::int32_t>(*h);
        if (sw <= 0 || sh == 0 || sh == INT32_MIN) return damaged("size");
        info.width = static_cast<std::uint32_t>(sw);
        info.height = static_cast<std::uint32_t>(sh < 0 ? -sh : sh);
        info.has_alpha = *bpp == 32;
    }
    return info;
}

}   // namespace

Result<ImageInfo> probe_image(Bytes data, const ImageLimits& limits) {
    if (data.size() > limits.max_bytes)
        return fail("limit", std::format("The image is larger than {} MB.", limits.max_bytes / (1024 * 1024)), 413);
    Result<ImageInfo> r = fail("unsupported", "This is not a PNG, JPEG, WebP or GIF image.", 415);
    switch (sniff(data)) {
        case Kind::png: r = probe_png(data); break;
        case Kind::jpeg: r = probe_jpeg(data); break;
        case Kind::gif: r = probe_gif(data); break;
        case Kind::webp: r = probe_webp(data); break;
        case Kind::bmp: r = probe_bmp(data); break;
        default: break;
    }
    if (!r) return r;
    const std::uint64_t w = r->width, h = r->height;
    if (w < limits.min_side || h < limits.min_side || w == 0 || h == 0)
        return fail("limit", std::format("The image is too small ({} x {}).", w, h), 400);
    if (w > limits.max_side || h > limits.max_side || w * h > limits.max_pixels)
        return fail("limit", std::format("The image is too large ({} x {}). Use one up to {} px per side.", w, h,
                                         limits.max_side), 413);
    return r;
}

}   // namespace astrala::media
