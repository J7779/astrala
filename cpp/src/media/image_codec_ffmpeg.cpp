// Decoding, resizing and encoding off macOS: FFmpeg's C libraries (libavcodec decoders and encoders, libswscale for
// the pixel-format conversion) and our own Lanczos resampler. The counterpart of image_codec.cpp (ImageIO +
// CoreGraphics), with the same API, limits, error codes and messages. Differences: no ICC colour management (pixels
// are taken as sRGB, as nearly every web image is), and resampling is Lanczos-3 on premultiplied pixels.
#include "detail.hpp"

#include <astrala/media/image.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>

namespace astrala::media {
namespace {

struct CodecCtxFree {
    void operator()(AVCodecContext* c) const noexcept { avcodec_free_context(&c); }
};
struct FrameFree {
    void operator()(AVFrame* f) const noexcept { av_frame_free(&f); }
};
struct PacketFree {
    void operator()(AVPacket* p) const noexcept { av_packet_free(&p); }
};
struct SwsFree {
    void operator()(SwsContext* s) const noexcept { sws_freeContext(s); }
};
using CodecCtx = std::unique_ptr<AVCodecContext, CodecCtxFree>;
using Frame = std::unique_ptr<AVFrame, FrameFree>;
using Packet = std::unique_ptr<AVPacket, PacketFree>;

std::optional<AVCodecID> decoder_for(Kind k) noexcept {
    switch (k) {
        case Kind::png: return AV_CODEC_ID_PNG;
        case Kind::jpeg: return AV_CODEC_ID_MJPEG;
        case Kind::webp: return AV_CODEC_ID_WEBP;
        case Kind::gif: return AV_CODEC_ID_GIF;
        default: return std::nullopt;
    }
}

// ---- WebP animations: the first ANMF frame as a still WebP (FFmpeg's WebP decoder reads stills only) ----

void put_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
}

// RIFF WEBP holding the image chunks (ALPH, VP8, VP8L) of the first ANMF frame when it covers the whole canvas;
// nullopt when `d` is not an animation or the frame is a sub-rectangle (decoded as is, then refused by the size check).
std::optional<std::vector<std::uint8_t>> first_webp_frame(Bytes d) {
    using detail::has_at;
    using detail::le24;
    using detail::le32;
    if (!has_at(d, 0, "RIFF") || !has_at(d, 8, "WEBP")) return std::nullopt;
    std::size_t at = 12;
    std::size_t chunks = 0;
    while (at + 8 <= d.size() && ++chunks <= kImageMaxChunks) {
        const auto size = le32(d, at + 4);
        if (!size) return std::nullopt;
        const std::size_t body = at + 8;
        if (*size > d.size() - body) return std::nullopt;
        if (has_at(d, at, "ANMF")) {
            // ANMF: x(3) y(3) w-1(3) h-1(3) duration(3) flags(1), then the frame's own chunks.
            if (*size < 16) return std::nullopt;
            const auto x = le24(d, body), y = le24(d, body + 3);
            if (!x || !y || *x != 0 || *y != 0) return std::nullopt;
            std::vector<std::uint8_t> out = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P'};
            const auto frame = d.subspan(body + 16, *size - 16);
            out.insert(out.end(), frame.begin(), frame.end());
            const auto riff = out.size() - 8;
            if (riff > 0xFFFF'FFFFu) return std::nullopt;
            std::vector<std::uint8_t> len;
            put_le32(len, static_cast<std::uint32_t>(riff));
            std::ranges::copy(len, out.begin() + 4);
            return out;
        }
        at = body + *size + (*size & 1u);
    }
    return std::nullopt;
}

// Decodes the first picture of `data` with the decoder of `kind` (the whole file is one packet).
Result<Frame> decode_first(Bytes data, Kind kind, const ImageLimits& limits) {
    static std::once_flag quiet;   // damaged input is reported through our errors, not on stderr
    std::call_once(quiet, [] { av_log_set_level(AV_LOG_QUIET); });
    const auto id = decoder_for(kind);
    if (!id) return fail("unsupported", "Only PNG, JPEG, WebP and GIF images are decoded.", 415);
    const AVCodec* codec = avcodec_find_decoder(*id);
    if (codec == nullptr) return fail("unsupported", "This system cannot decode that image format.", 415);
    CodecCtx ctx(avcodec_alloc_context3(codec));
    if (!ctx) return fail("internal", "Out of memory.", 500);
    ctx->thread_count = 1;
    ctx->max_pixels = static_cast<std::int64_t>(std::min<std::uint64_t>(limits.max_pixels, 0x7FFF'FFFF'FFFFull));
    ctx->err_recognition = AV_EF_EXPLODE;   // damaged data is an error, not a concealed picture
    if (avcodec_open2(ctx.get(), codec, nullptr) < 0) return fail("internal", "The image decoder could not start.", 500);
    if (data.size() > static_cast<std::size_t>(INT32_MAX) - AV_INPUT_BUFFER_PADDING_SIZE)
        return fail("limit", "The image is too large.", 413);
    Packet pkt(av_packet_alloc());
    if (!pkt || av_new_packet(pkt.get(), static_cast<int>(data.size())) < 0) return fail("internal", "Out of memory.", 500);
    std::ranges::copy(data, pkt->data);   // av_new_packet zeroes the padding
    pkt->flags |= AV_PKT_FLAG_KEY;
    Frame frame(av_frame_alloc());
    if (!frame) return fail("internal", "Out of memory.", 500);
    if (avcodec_send_packet(ctx.get(), pkt.get()) < 0) return fail("parse", "The image could not be decoded.", 400);
    int rc = avcodec_receive_frame(ctx.get(), frame.get());
    if (rc == AVERROR(EAGAIN)) {   // some decoders hand the picture out only when drained
        (void)avcodec_send_packet(ctx.get(), nullptr);
        rc = avcodec_receive_frame(ctx.get(), frame.get());
    }
    if (rc < 0 || frame->width <= 0 || frame->height <= 0) return fail("parse", "The image could not be decoded.", 400);
    return frame;
}

// The decoded frame as straight RGBA8 (colour from the frame's own matrix and range).
Result<RgbaImage> to_rgba(const AVFrame& f) {
    auto out = RgbaImage::create(static_cast<std::uint32_t>(f.width), static_cast<std::uint32_t>(f.height));
    if (!out) return out;
    const auto src_fmt = static_cast<AVPixelFormat>(f.format);
    std::unique_ptr<SwsContext, SwsFree> sws(sws_getContext(f.width, f.height, src_fmt, f.width, f.height, AV_PIX_FMT_RGBA,
                                                            SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, nullptr,
                                                            nullptr, nullptr));
    if (!sws) return fail("parse", "The image has a pixel format that cannot be converted.", 400);
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(src_fmt);
    if (desc != nullptr && (desc->flags & AV_PIX_FMT_FLAG_RGB) == 0 && desc->nb_components >= 3) {
        // YCbCr: the frame's matrix (BT.601 when unspecified, as JPEG) and range (JPEG files are full range).
        const int space = f.colorspace == AVCOL_SPC_BT709 ? SWS_CS_ITU709 : SWS_CS_ITU601;
        const int full = f.color_range == AVCOL_RANGE_JPEG || src_fmt == AV_PIX_FMT_YUVJ420P || src_fmt == AV_PIX_FMT_YUVJ422P ||
                                 src_fmt == AV_PIX_FMT_YUVJ444P || src_fmt == AV_PIX_FMT_YUVJ440P || src_fmt == AV_PIX_FMT_YUVJ411P
                             ? 1
                             : 0;
        (void)sws_setColorspaceDetails(sws.get(), sws_getCoefficients(space), full, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0,
                                       1 << 16, 1 << 16);
    }
    std::array<std::uint8_t*, 4> dst{out->pixels().data(), nullptr, nullptr, nullptr};
    std::array<int, 4> dst_stride{static_cast<int>(out->stride()), 0, 0, 0};
    if (sws_scale(sws.get(), f.data, f.linesize, 0, f.height, dst.data(), dst_stride.data()) != f.height)
        return fail("parse", "The image could not be converted.", 400);
    if (desc != nullptr && (desc->flags & AV_PIX_FMT_FLAG_ALPHA) == 0 && (desc->flags & AV_PIX_FMT_FLAG_PAL) == 0) {
        auto px = out->pixels();
        for (std::size_t i = 3; i < px.size(); i += 4) px[i] = 255;
    }
    return out;
}

// EXIF orientation 2..8 applied to the pixels (what ImageIO's kCGImageSourceCreateThumbnailWithTransform does).
Result<RgbaImage> orient(const RgbaImage& in, std::uint8_t o) {
    if (o <= 1 || o > 8) return in;
    const std::uint32_t w = in.width(), h = in.height();
    const bool swap = o >= 5;
    auto out = RgbaImage::create(swap ? h : w, swap ? w : h);
    if (!out) return out;
    for (std::uint32_t y = 0; y < h; ++y) {
        const auto row = in.row(y);
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint32_t dx = x, dy = y;
            switch (o) {
                case 2: dx = w - 1 - x; dy = y; break;               // mirror horizontally
                case 3: dx = w - 1 - x; dy = h - 1 - y; break;       // rotate 180
                case 4: dx = x; dy = h - 1 - y; break;               // mirror vertically
                case 5: dx = y; dy = x; break;                       // transpose
                case 6: dx = h - 1 - y; dy = x; break;               // rotate 90 clockwise
                case 7: dx = h - 1 - y; dy = w - 1 - x; break;       // transverse
                case 8: dx = y; dy = w - 1 - x; break;               // rotate 90 counter-clockwise
                default: break;
            }
            const auto src = row.subspan(std::size_t{x} * 4, 4);
            std::ranges::copy(src, out->row(dy).subspan(std::size_t{dx} * 4, 4).begin());
        }
    }
    return out;
}

// ---- Lanczos-3 resampling on premultiplied float pixels (separable, PIL's support scaling when shrinking) ----

double lanczos3(double x) noexcept {
    x = std::fabs(x);
    if (x < 1e-9) return 1.0;
    if (x >= 3.0) return 0.0;
    const double px = std::numbers::pi * x;
    return 3.0 * std::sin(px) * std::sin(px / 3.0) / (px * px);
}

struct Taps {
    std::vector<std::size_t> first;   // per output sample
    std::vector<std::size_t> count;
    std::vector<double> weights;      // count[i] weights per output sample, at offset[i]
    std::vector<std::size_t> offset;
};

Taps taps(std::uint32_t in, std::uint32_t out) {
    Taps t;
    const double scale = static_cast<double>(in) / out;
    const double filter_scale = std::max(scale, 1.0);
    const double support = 3.0 * filter_scale;
    for (std::uint32_t i = 0; i < out; ++i) {
        const double center = (i + 0.5) * scale;
        const auto lo = static_cast<std::ptrdiff_t>(std::floor(center - support));
        const auto hi = static_cast<std::ptrdiff_t>(std::ceil(center + support));
        const std::size_t a = static_cast<std::size_t>(std::max<std::ptrdiff_t>(lo, 0));
        const std::size_t b = static_cast<std::size_t>(std::min<std::ptrdiff_t>(hi, static_cast<std::ptrdiff_t>(in)));
        t.offset.push_back(t.weights.size());
        double sum = 0;
        for (std::size_t j = a; j < b; ++j) {
            const double w = lanczos3((static_cast<double>(j) + 0.5 - center) / filter_scale);
            t.weights.push_back(w);
            sum += w;
        }
        if (sum != 0) {
            for (std::size_t k = t.offset.back(); k < t.weights.size(); ++k) t.weights[k] /= sum;
        }
        t.first.push_back(a);
        t.count.push_back(b > a ? b - a : 0);
    }
    return t;
}

Result<RgbaImage> render(const RgbaImage& image, std::uint32_t w, std::uint32_t h) {
    auto out = RgbaImage::create(w, h);
    if (!out) return out;
    const std::uint32_t iw = image.width(), ih = image.height();
    // premultiplied input
    std::vector<float> src(std::size_t{iw} * ih * 4);
    const auto px = image.pixels();
    for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
        const float a = px[i + 3] / 255.0f;
        src[i] = px[i] * a;
        src[i + 1] = px[i + 1] * a;
        src[i + 2] = px[i + 2] * a;
        src[i + 3] = px[i + 3];
    }
    const Taps tx = taps(iw, w), ty = taps(ih, h);
    std::vector<float> mid(std::size_t{w} * ih * 4);
    for (std::uint32_t y = 0; y < ih; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            std::array<double, 4> acc{};
            for (std::size_t k = 0; k < tx.count[x]; ++k) {
                const double wt = tx.weights[tx.offset[x] + k];
                const std::size_t s = (std::size_t{y} * iw + tx.first[x] + k) * 4;
                for (std::size_t c = 0; c < 4; ++c) acc[c] += wt * static_cast<double>(src[s + c]);
            }
            const std::size_t d = (std::size_t{y} * w + x) * 4;
            for (std::size_t c = 0; c < 4; ++c) mid[d + c] = static_cast<float>(acc[c]);
        }
    }
    for (std::uint32_t y = 0; y < h; ++y) {
        auto row = out->row(y);
        for (std::uint32_t x = 0; x < w; ++x) {
            std::array<double, 4> acc{};
            for (std::size_t k = 0; k < ty.count[y]; ++k) {
                const double wt = ty.weights[ty.offset[y] + k];
                const std::size_t s = ((ty.first[y] + k) * w + x) * 4;
                for (std::size_t c = 0; c < 4; ++c) acc[c] += wt * static_cast<double>(mid[s + c]);
            }
            const double a = std::clamp(acc[3], 0.0, 255.0);
            const std::size_t d = std::size_t{x} * 4;
            row[d + 3] = static_cast<std::uint8_t>(std::lround(a));
            for (std::size_t c = 0; c < 3; ++c) {
                const double v = a > 0 ? acc[c] * 255.0 / a : 0.0;   // premultiplied -> straight alpha
                row[d + c] = static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0, 255.0)));
            }
            if (row[d + 3] == 0) row[d] = row[d + 1] = row[d + 2] = 0;
        }
    }
    return out;
}

// ---- encoding ----

enum class Out : std::uint8_t { png, jpeg, webp };

Result<std::vector<std::uint8_t>> encode(const RgbaImage& image, Out what, std::optional<int> quality) {
    if (image.width() == 0 || image.height() == 0) return fail("invalid", "Empty image.", 400);
    const AVCodec* codec = nullptr;
    switch (what) {
        case Out::png: codec = avcodec_find_encoder(AV_CODEC_ID_PNG); break;
        case Out::jpeg: codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG); break;
        case Out::webp: codec = avcodec_find_encoder_by_name("libwebp"); break;
    }
    if (codec == nullptr) return fail("unsupported", "This system cannot write that image format.", 501);
    CodecCtx ctx(avcodec_alloc_context3(codec));
    if (!ctx) return fail("internal", "Out of memory.", 500);
    const int w = static_cast<int>(image.width()), h = static_cast<int>(image.height());
    ctx->width = w;
    ctx->height = h;
    ctx->time_base = AVRational{1, 25};
    ctx->thread_count = 1;
    ctx->flags |= AV_CODEC_FLAG_BITEXACT;   // no encoder name or version written into the file
    ctx->color_primaries = AVCOL_PRI_BT709;
    ctx->color_trc = AVCOL_TRC_IEC61966_2_1;   // sRGB
    AVPixelFormat fmt = AV_PIX_FMT_RGBA;
    if (what == Out::jpeg) {
        fmt = AV_PIX_FMT_YUVJ420P;
        ctx->color_range = AVCOL_RANGE_JPEG;
        ctx->colorspace = AVCOL_SPC_BT470BG;
        // libjpeg-style quality 1..100 onto the MJPEG quantiser scale 31..1
        const int q = std::clamp(static_cast<int>(std::lround(1.0 + (100.0 - *quality) * 30.0 / 99.0)), 1, 31);
        ctx->flags |= AV_CODEC_FLAG_QSCALE;
        ctx->global_quality = FF_QP2LAMBDA * q;
        ctx->qmin = 1;
        ctx->qmax = 31;
    } else if (what == Out::webp) {
        fmt = AV_PIX_FMT_RGB32;   // what libwebp takes with alpha (native-endian ARGB words)
        ctx->global_quality = FF_QP2LAMBDA * std::clamp(*quality, 1, 100);
        ctx->flags |= AV_CODEC_FLAG_QSCALE;
    }
    ctx->pix_fmt = fmt;
    if (avcodec_open2(ctx.get(), codec, nullptr) < 0) return fail("internal", "The image encoder could not start.", 500);
    Frame frame(av_frame_alloc());
    if (!frame) return fail("internal", "Out of memory.", 500);
    frame->width = w;
    frame->height = h;
    frame->format = fmt;
    frame->color_primaries = ctx->color_primaries;
    frame->color_trc = ctx->color_trc;
    frame->color_range = ctx->color_range;
    frame->colorspace = ctx->colorspace;
    frame->pts = 0;
    if (what == Out::jpeg) frame->quality = ctx->global_quality;
    if (av_frame_get_buffer(frame.get(), 0) < 0) return fail("internal", "Out of memory.", 500);
    std::unique_ptr<SwsContext, SwsFree> sws(sws_getContext(w, h, AV_PIX_FMT_RGBA, w, h, fmt,
                                                            SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, nullptr,
                                                            nullptr, nullptr));
    if (!sws) return fail("internal", "Could not convert the pixels.", 500);
    if (what == Out::jpeg) {
        (void)sws_setColorspaceDetails(sws.get(), sws_getCoefficients(SWS_CS_DEFAULT), 1, sws_getCoefficients(SWS_CS_ITU601), 1, 0,
                                       1 << 16, 1 << 16);
    }
    const std::array<const std::uint8_t*, 4> src{image.pixels().data(), nullptr, nullptr, nullptr};
    const std::array<int, 4> src_stride{static_cast<int>(image.stride()), 0, 0, 0};
    if (sws_scale(sws.get(), src.data(), src_stride.data(), 0, h, frame->data, frame->linesize) != h)
        return fail("internal", "Could not convert the pixels.", 500);
    if (avcodec_send_frame(ctx.get(), frame.get()) < 0 || avcodec_send_frame(ctx.get(), nullptr) < 0)
        return fail("internal", "The image could not be encoded.", 500);
    Packet pkt(av_packet_alloc());
    if (!pkt) return fail("internal", "Out of memory.", 500);
    std::vector<std::uint8_t> out;
    while (true) {
        const int rc = avcodec_receive_packet(ctx.get(), pkt.get());
        if (rc == AVERROR_EOF) break;
        if (rc < 0) return fail("internal", "The image could not be encoded.", 500);
        const std::span<const std::uint8_t> bytes(pkt->data, static_cast<std::size_t>(pkt->size));
        out.insert(out.end(), bytes.begin(), bytes.end());
        av_packet_unref(pkt.get());
    }
    if (out.empty()) return fail("internal", "The encoder produced nothing.", 500);
    return out;
}

int clamp_quality(int q) noexcept { return std::clamp(q, 1, 100); }

}   // namespace

Result<RgbaImage> decode_image(Bytes data, const ImageLimits& limits, std::uint32_t max_side) {
    auto info = probe_image(data, limits);
    if (!info) return std::unexpected(info.error());
    if (!decoder_for(info->kind)) return fail("unsupported", "Only PNG, JPEG, WebP and GIF images are decoded.", 415);
    std::optional<std::vector<std::uint8_t>> still;
    if (info->kind == Kind::webp && info->frames > 1) {
        still = first_webp_frame(data);
        if (!still) return fail("parse", "The image could not be decoded.", 400);
    }
    auto frame = decode_first(still ? Bytes(*still) : data, info->kind, limits);
    if (!frame) return std::unexpected(frame.error());
    if (static_cast<std::uint32_t>((*frame)->width) != info->width || static_cast<std::uint32_t>((*frame)->height) != info->height)
        return fail("parse", "The image size does not match its header.", 400);
    auto rgba = to_rgba(**frame);
    if (!rgba) return rgba;
    auto out = orient(*rgba, info->orientation);
    if (!out) return out;
    if (out->width() != info->display_width() || out->height() != info->display_height())
        return fail("parse", "The decoded image has an unexpected size.", 400);
    if (max_side == 0) return out;
    return thumbnail(*out, max_side);
}

Result<RgbaImage> resize(const RgbaImage& image, std::uint32_t width, std::uint32_t height) {
    if (image.width() == 0) return fail("invalid", "Empty image.", 400);
    return render(image, width, height);
}

Result<std::vector<std::uint8_t>> encode_png(const RgbaImage& image) { return encode(image, Out::png, std::nullopt); }

Result<std::vector<std::uint8_t>> encode_jpeg(const RgbaImage& image, int quality) {
    return encode(image, Out::jpeg, clamp_quality(quality));
}

bool webp_encoding_available() noexcept { return avcodec_find_encoder_by_name("libwebp") != nullptr; }

Result<std::vector<std::uint8_t>> encode_webp(const RgbaImage& image, int quality) {
    if (!webp_encoding_available()) return fail("unsupported", "This system's FFmpeg cannot write WebP.", 501);
    return encode(image, Out::webp, clamp_quality(quality));
}

Status restrict_image_decoders_process_wide() {
    // Nothing to switch off here: decode_image opens only the PNG, MJPEG, WebP and GIF decoders, by codec id, after
    // our own probe has identified the format; no other image decoder is ever reached through this library.
    return {};
}

}   // namespace astrala::media
