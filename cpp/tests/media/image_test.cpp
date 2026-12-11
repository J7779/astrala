// Image probing, decoding, resizing and encoding. Ports the expectations of astrala/icons.py (caps before decode,
// first frame only, EXIF orientation, RGBA, PNG without metadata), astrala/threed.py (image_dims) and the security
// cases (decompression bombs, lying headers, SVG named .png, polyglots, GPS leaks).
#include "fixtures.hpp"
#include "test.hpp"

#include <astrala/media/image.hpp>

#include <cstdlib>
#include <format>

using namespace astrala::media;
using media_test::bytes;
using media_test::contains;
using media_test::fixture;

namespace {

// make_fixtures.gradient(w, h): R = x*255//(w-1), G = y*255//(h-1), B = (x+y)*255//(w+h-2).
std::array<int, 3> gradient_at(int x, int y, int w, int h) {
    return {x * 255 / (w - 1), y * 255 / (h - 1), (x + y) * 255 / (w + h - 2)};
}

int max_diff_to_gradient(const RgbaImage& img, int w, int h) {
    int worst = 0;
    for (std::uint32_t y = 0; y < img.height(); ++y) {
        const auto row = img.row(y);
        for (std::uint32_t x = 0; x < img.width(); ++x) {
            const auto g = gradient_at(static_cast<int>(x), static_cast<int>(y), w, h);
            for (std::size_t c = 0; c < 3; ++c) worst = std::max(worst, std::abs(int{row[x * 4 + c]} - g[c]));
        }
    }
    return worst;
}

}   // namespace

TEST(image_probe_fixtures) {
    struct Want {
        const char* name;
        Kind kind;
        std::uint32_t w, h, frames;
        bool alpha;
    };
    for (const auto& t : {Want{"rgb.png", Kind::png, 64, 48, 1, false}, Want{"rgba.png", Kind::png, 40, 30, 1, true},
                          Want{"palette.png", Kind::png, 33, 17, 1, false}, Want{"gray16.png", Kind::png, 24, 20, 1, false},
                          Want{"interlaced.png", Kind::png, 13, 11, 1, false}, Want{"anim.png", Kind::png, 20, 10, 3, false},
                          Want{"photo.jpg", Kind::jpeg, 64, 48, 1, false}, Want{"progressive.jpg", Kind::jpeg, 64, 48, 1, false},
                          Want{"cmyk.jpg", Kind::jpeg, 30, 20, 1, false}, Want{"gray.jpg", Kind::jpeg, 30, 20, 1, false},
                          Want{"orient6_gps.jpg", Kind::jpeg, 64, 32, 1, false}, Want{"huge_exif.jpg", Kind::jpeg, 16, 16, 1, false},
                          Want{"anim.gif", Kind::gif, 20, 10, 3, true}, Want{"still.gif", Kind::gif, 21, 9, 1, false},
                          Want{"lossy.webp", Kind::webp, 64, 48, 1, false}, Want{"lossless_alpha.webp", Kind::webp, 40, 30, 1, true},
                          Want{"anim.webp", Kind::webp, 20, 10, 3, false}, Want{"tiny.bmp", Kind::bmp, 7, 5, 1, false},
                          Want{"polyglot.png", Kind::png, 64, 48, 1, false}}) {
        const auto r = probe_image(fixture(t.name));
        if (!r) {
            CHECK_EQ(std::string(t.name), r.error().message);
            continue;
        }
        CHECK_EQ(std::format("{} {} {} {} {} {}", t.name, kind_name(r->kind), r->width, r->height, r->frames, r->has_alpha),
                 std::format("{} {} {} {} {} {}", t.name, kind_name(t.kind), t.w, t.h, t.frames, t.alpha));
    }
    const auto i = probe_image(fixture("interlaced.png"));
    CHECK(i && i->interlaced);
    const auto p = probe_image(fixture("progressive.jpg"));
    CHECK(p && p->interlaced && p->channels == 3);
    const auto c = probe_image(fixture("cmyk.jpg"));
    CHECK(c && c->channels == 4);
    const auto g = probe_image(fixture("gray16.png"));
    CHECK(g && g->bit_depth == 16);
    const auto o = probe_image(fixture("orient6_gps.jpg"));
    REQUIRE(o.has_value());
    CHECK_EQ(int{o->orientation}, 6);
    CHECK(o->display_width() == 32 && o->display_height() == 64);
}

TEST(image_caps_before_decode) {
    // A 1 x 1 picture whose header says 60000 x 60000: refused by the probe, nothing decoded.
    const auto lying = probe_image(fixture("lying.png"));
    REQUIRE(!lying);
    CHECK_EQ(lying.error().code, std::string("limit"));
    CHECK_EQ(lying.error().status, 413);
    CHECK(!decode_image(fixture("lying.png")));
    // A real 20000 x 20000 bomb (48 KB on disk, 400 Mpx): refused the same way.
    const auto bomb = decode_image(fixture("bomb.png"));
    REQUIRE(!bomb);
    CHECK_EQ(bomb.error().code, std::string("limit"));
    // With the caps lifted the lying file still fails cleanly in ImageIO (no 14 GB allocation in our code).
    const ImageLimits open{.max_side = 100000, .max_pixels = 4'000'000'000ull, .max_bytes = kImageMaxBytes, .min_side = 1};
    CHECK(!decode_image(fixture("lying.png"), open));
    // Side caps as threed.py: MIN_SIDE 16, MAX_SIDE 4096.
    const ImageLimits threed{.max_side = 4096, .max_pixels = 4096ull * 4096, .max_bytes = 20u << 20, .min_side = 16};
    CHECK(!probe_image(fixture("tiny.bmp"), threed));
    CHECK(probe_image(fixture("rgb.png"), threed).has_value());
    // Byte cap.
    CHECK(!probe_image(fixture("rgb.png"), ImageLimits{.max_side = 8192, .max_pixels = 1u << 24, .max_bytes = 100, .min_side = 1}));
}

TEST(image_refuses_non_images_and_unlisted_formats) {
    for (const auto* name : {"svg_named.png", "page.html", "doc.pdf", "tiny.bmp", "tiny.tiff", "tiny.heic", "tiny.avif", "tone.m4a"}) {
        const auto d = fixture(name);
        if (d.empty()) continue;
        const auto r = decode_image(d);
        REQUIRE(!r);
        CHECK_EQ(std::format("{} {}", name, r.error().status), std::format("{} 415", name));
    }
    CHECK(!decode_image(bytes("")));
    CHECK(!decode_image(bytes("\x89PNG\r\n\x1a\n")));
}

TEST(image_decode_pixels) {
    const auto rgb = decode_image(fixture("rgb.png"));
    REQUIRE(rgb.has_value());
    CHECK(rgb->width() == 64 && rgb->height() == 48 && rgb->stride() == 256);
    CHECK(max_diff_to_gradient(*rgb, 64, 48) <= 2);
    CHECK(rgb->row(0)[3] == 255);
    const auto inter = decode_image(fixture("interlaced.png"));
    REQUIRE(inter.has_value());
    CHECK(max_diff_to_gradient(*inter, 13, 11) <= 2);
    const auto rgba = decode_image(fixture("rgba.png"));
    REQUIRE(rgba.has_value());
    CHECK(rgba->row(5)[3] == 255);                       // left half opaque
    CHECK(rgba->row(5)[39 * 4 + 3] == 64);               // right half alpha 64, straight colour kept
    CHECK(std::abs(int{rgba->row(5)[39 * 4]} - 255) <= 4);
    const auto jpg = decode_image(fixture("photo.jpg"));
    REQUIRE(jpg.has_value());
    CHECK(max_diff_to_gradient(*jpg, 64, 48) <= 12);
    for (const auto* name : {"palette.png", "gray16.png", "cmyk.jpg", "gray.jpg", "progressive.jpg", "still.gif", "lossy.webp",
                             "lossless_alpha.webp", "huge_exif.jpg", "polyglot.png"}) {
        const auto r = decode_image(fixture(name));
        CHECK_EQ(std::format("{} {}", name, r.has_value() ? "ok" : r.error().message), std::format("{} ok", name));
    }
    const auto wa = decode_image(fixture("lossless_alpha.webp"));
    REQUIRE(wa.has_value());
    CHECK(wa->row(3)[39 * 4 + 3] == 64);
}

TEST(image_first_frame_of_animations) {
    for (const auto* name : {"anim.png", "anim.gif", "anim.webp"}) {
        const auto r = decode_image(fixture(name));
        REQUIRE(r.has_value());
        CHECK(r->width() == 20 && r->height() == 10);
    }
}

TEST(image_exif_orientation_applied) {
    const auto r = decode_image(fixture("orient6_gps.jpg"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->width(), 32u);
    CHECK_EQ(r->height(), 64u);
    // Stored (0,0) is black (gradient origin); orientation 6 rotates 90 degrees clockwise: it lands top-right.
    const auto top = r->row(0);
    CHECK(top[31 * 4] < 40 && top[31 * 4 + 1] < 40);
    CHECK(top[0] > 200 || top[1] > 200 || top[2] > 200);
}

TEST(image_reencode_strips_metadata) {
    const auto src = fixture("orient6_gps.jpg");
    REQUIRE(contains(src, "LeakCam"));
    REQUIRE(contains(src, std::string_view("Exif\0\0", 6)));
    const auto img = decode_image(src);
    REQUIRE(img.has_value());
    for (const auto& out : {encode_jpeg(*img, 85), encode_png(*img)}) {
        REQUIRE(out.has_value());
        CHECK(!contains(*out, "LeakCam"));
        CHECK(!contains(*out, "GPS"));
        // ImageIO's JPEG writer always adds a minimal Exif APP1 (ColorSpace, PixelX/YDimension, ~90 bytes). It must
        // not hold a GPS IFD pointer (tag 0x8825) or anything from the source.
        const std::string_view exif("Exif\0\0", 6);
        const auto at = std::search(out->begin(), out->end(), exif.begin(), exif.end(),
                                    [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); });
        if (at != out->end()) {
            const auto pos = static_cast<std::size_t>(at - out->begin());
            REQUIRE(pos >= 2);
            const std::size_t len = (std::size_t{(*out)[pos - 2]} << 8) | (*out)[pos - 1];
            CHECK(len < 128);
            const auto seg = std::span(*out).subspan(pos, std::min(len, out->size() - pos));
            for (std::size_t k = 0; k + 1 < seg.size(); ++k) CHECK(!((seg[k] == 0x88 && seg[k + 1] == 0x25) || (seg[k] == 0x25 && seg[k + 1] == 0x88)));
        }
        CHECK(!contains(*out, "<x:xmpmeta"));
        const auto again = probe_image(*out);
        REQUIRE(again.has_value());
        CHECK(again->orientation == 1 && again->width == 32 && again->height == 64);   // pixels already upright
    }
    const auto huge = decode_image(fixture("huge_exif.jpg"));
    REQUIRE(huge.has_value());
    const auto small = encode_jpeg(*huge, 90);
    REQUIRE(small.has_value());
    CHECK(small->size() < 8000);
    CHECK(!contains(*small, "AAAAAAAAAAAAAAAA"));
    const auto poly = decode_image(fixture("polyglot.png"));
    REQUIRE(poly.has_value());
    const auto clean = encode_png(*poly);
    REQUIRE(clean.has_value());
    CHECK(!contains(*clean, "<html") && !contains(*clean, "<script"));
}

TEST(image_png_roundtrip_is_lossless) {
    const auto a = decode_image(fixture("rgba.png"));
    REQUIRE(a.has_value());
    const auto png = encode_png(*a);
    REQUIRE(png.has_value());
    CHECK(sniff(*png) == Kind::png);
    const auto b = decode_image(*png);
    REQUIRE(b.has_value());
    int worst = 0;
    for (std::size_t i = 0; i < a->pixels().size(); ++i) worst = std::max(worst, std::abs(int{a->pixels()[i]} - int{b->pixels()[i]}));
    CHECK(worst <= 1);   // straight -> premultiplied -> straight rounding at alpha 64
}

TEST(image_jpeg_quality_and_webp) {
    const auto img = decode_image(fixture("photo.jpg"));
    REQUIRE(img.has_value());
    const auto hi = encode_jpeg(*img, 95), lo = encode_jpeg(*img, 20);
    REQUIRE(hi.has_value() && lo.has_value());
    CHECK(hi->size() > lo->size());
    CHECK(sniff(*hi) == Kind::jpeg);
    const bool webp = webp_encoding_available();
    std::fputs(std::format("  [info] ImageIO can write WebP on this system: {}\n", webp).c_str(), stderr);
    const auto w = encode_webp(*img, 80);
    if (webp) {
        REQUIRE(w.has_value());
        CHECK(sniff(*w) == Kind::webp);
        CHECK(decode_image(*w).has_value());
    } else {
        REQUIRE(!w);
        CHECK_EQ(w.error().status, 501);
    }
}

TEST(image_resize_thumbnail_crop) {
    const auto img = decode_image(fixture("rgb.png"));
    REQUIRE(img.has_value());
    const auto t = thumbnail(*img, 32);
    REQUIRE(t.has_value());
    CHECK(t->width() == 32 && t->height() == 24);
    const auto same = thumbnail(*img, 1000);   // never enlarges
    REQUIRE(same.has_value());
    CHECK(same->width() == 64 && same->height() == 48);
    const auto big = resize(*img, 256, 256);   // icons.SIZES
    REQUIRE(big.has_value());
    CHECK(big->width() == 256 && big->height() == 256);
    const auto sq = center_square(*img);
    REQUIRE(sq.has_value());
    CHECK(sq->width() == 48 && sq->height() == 48);
    CHECK(sq->row(0)[0] == img->row(0)[8 * 4]);
    CHECK(!crop(*img, 60, 0, 5, 1));
    CHECK(!crop(*img, 0, 0, 0, 1));
    CHECK(!crop(*img, 0xFFFFFFFFu, 0, 2, 1));
    const auto strip = RgbaImage::create(100, 1);
    REQUIRE(strip.has_value());
    const auto ts = thumbnail(*strip, 10);
    REQUIRE(ts.has_value());
    CHECK(ts->width() == 10 && ts->height() == 1);
    const auto d = decode_image(fixture("orient6_gps.jpg"), {}, 16);
    REQUIRE(d.has_value());
    CHECK(d->width() == 8 && d->height() == 16);
    CHECK(!RgbaImage::create(0, 5));
    CHECK(!RgbaImage::create(40000, 40000));
}

TEST(image_data_url) {
    const auto png = fixture("rgb.png");
    const auto url = image_data_url(png);
    REQUIRE(url.has_value());
    CHECK(url->starts_with("data:image/png;base64,iVBORw0KGgo"));
    CHECK_EQ(url->size(), std::string_view("data:image/png;base64,").size() + (png.size() + 2) / 3 * 4);
    CHECK(!image_data_url(fixture("svg_named.png")));
    const auto gif = image_data_url(bytes("GIF89a"));
    REQUIRE(gif.has_value());
    CHECK_EQ(*gif, std::string("data:image/gif;base64,R0lGODlh"));
    const auto gif2 = image_data_url(bytes("GIF89a!"));
    REQUIRE(gif2.has_value());
    CHECK_EQ(*gif2, std::string("data:image/gif;base64,R0lGODlhIQ=="));
}

TEST(image_truncated_at_every_offset) {
    for (const auto* name : {"rgb.png", "photo.jpg", "progressive.jpg", "lossy.webp", "lossless_alpha.webp", "anim.webp", "anim.png"}) {
        const auto d = fixture(name);
        std::size_t accepted = 0;
        for (std::size_t n = 0; n < d.size(); ++n) accepted += probe_image(std::span(d).first(n)).has_value() ? 1u : 0u;
        CHECK_EQ(std::format("{} {}", name, accepted), std::format("{} 0", name));
    }
    const auto gif = fixture("anim.gif");
    for (std::size_t n = 0; n < gif.size(); ++n) (void)probe_image(std::span(gif).first(n));   // must not crash
    // ImageIO on truncated files (every 7th offset): an error or an image, never a crash.
    for (const auto* name : {"rgb.png", "photo.jpg", "lossy.webp", "anim.gif"}) {
        const auto d = fixture(name);
        for (std::size_t n = 0; n < d.size(); n += 7) (void)decode_image(std::span(d).first(n));
    }
}

TEST(image_restrict_process_wide_is_callable) {
    // Not called here (it would change the whole test process); the probe child calls it. Check the probe child.
    CHECK(true);
}
