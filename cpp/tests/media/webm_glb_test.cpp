// WebM reading and the poster (tests/unit/test_videogen.py::test_webm_info_and_poster, byte-for-byte against
// videogen.poster_from_webm on fake_sd_video clips and .test-data/video-outputs), hostile EBML, and GLB validation.
#include "fixtures.hpp"
#include "test.hpp"

#include <astrala/media/glb.hpp>
#include <astrala/media/image.hpp>
#include <astrala/media/webm.hpp>

#include <format>

using namespace astrala::media;
using media_test::bytes;
using media_test::fixture;

namespace {

std::string opt_str(const std::optional<std::string>& v) { return v ? *v : "None"; }
std::string opt_num(const std::optional<std::uint64_t>& v) { return v ? std::to_string(*v) : "None"; }
std::string opt_sec(const std::optional<double>& v) { return v ? std::format("{}", *v) : "None"; }

// Python's "webm.<name> codec width height frames audio audio_blocks seconds len(first_frame)" line.
std::string summary(const WebmInfo& i, std::size_t last) {
    return std::format("{} {} {} {} {} {} {} {}", opt_str(i.codec), opt_num(i.width), opt_num(i.height), i.frames, opt_str(i.audio),
                       i.audio_blocks, opt_sec(i.seconds), last);
}

std::string join(const std::vector<std::string>& w, std::size_t from) {
    std::string s;
    for (std::size_t i = from; i < w.size(); ++i) s += (i > from ? " " : "") + w[i];
    return s;
}

// One EBML element with an 8-byte size (fake_sd_video.el).
std::vector<std::uint8_t> el(std::uint64_t id, const std::vector<std::uint8_t>& data) {
    std::vector<std::uint8_t> o;
    bool started = false;
    for (int s = 56; s >= 0; s -= 8) {
        const auto b = static_cast<std::uint8_t>((id >> s) & 0xFF);
        if (b != 0 || started) {
            o.push_back(b);
            started = true;
        }
    }
    o.push_back(0x01);
    for (int s = 48; s >= 0; s -= 8) o.push_back(static_cast<std::uint8_t>((data.size() >> s) & 0xFF));
    o.insert(o.end(), data.begin(), data.end());
    return o;
}

void le32(std::vector<std::uint8_t>& o, std::uint32_t v) {
    for (int s = 0; s < 32; s += 8) o.push_back(static_cast<std::uint8_t>((v >> s) & 0xFF));
}

std::vector<std::uint8_t> glb(std::string_view json, std::size_t bin) {
    std::string j(json);
    while (j.size() % 4) j.push_back(' ');
    std::vector<std::uint8_t> o = bytes("glTF");
    le32(o, 2);
    le32(o, static_cast<std::uint32_t>(12 + 8 + j.size() + (bin ? 8 + bin : 0)));
    le32(o, static_cast<std::uint32_t>(j.size()));
    le32(o, 0x4E4F534A);
    o.insert(o.end(), j.begin(), j.end());
    if (bin) {
        le32(o, static_cast<std::uint32_t>(bin));
        le32(o, 0x004E4942);
        o.resize(o.size() + bin, 0x42);
    }
    return o;
}

}   // namespace

TEST(webm_fake_clip_matches_python) {
    const auto data = fixture("fake.webm");
    const auto info = webm_info(data);
    REQUIRE(info.has_value());
    CHECK(info->codec == "V_VP8" && info->width == 32u && info->height == 16u && info->frames == 5);
    const auto rows = media_test::expected("webm.fake");
    REQUIRE(rows.size() == 1);
    CHECK_EQ(summary(*info, info->first_frame ? info->first_frame->size() : 0), join(rows[0], 1));
    const auto poster = poster_from_webm(data);
    REQUIRE(poster.has_value());
    CHECK(*poster == fixture("fake_poster.webp"));   // byte for byte with videogen.poster_from_webm
    CHECK(opt_str(std::optional<std::string>(sniff_image_media(*poster) ? "webp" : "None")) == "webp");
    const auto img = decode_image(*poster);           // ImageIO reads the wrapped key frame
    REQUIRE(img.has_value());
    CHECK(img->width() == 32 && img->height() == 16);
    CHECK(!webm_info(bytes("RIFF....AVI ")));
    CHECK(!poster_from_webm(bytes("\x1a\x45\xdf\xa3\x80")));
    const auto tiny = webm_info(bytes("\x1a\x45\xdf\xa3\x80"));
    REQUIRE(tiny.has_value());
    CHECK(tiny->frames == 0 && !tiny->codec);
}

TEST(webm_audio_only_clip_matches_python) {
    const auto info = webm_info(fixture("opus.webm"));
    REQUIRE(info.has_value());
    const auto rows = media_test::expected("webm.opus");
    REQUIRE(rows.size() == 1);
    CHECK_EQ(summary(*info, info->first_frame ? info->first_frame->size() : 0), join(rows[0], 1));
    CHECK(!poster_from_webm(fixture("opus.webm")));
}

TEST(webm_real_outputs_match_python) {
    std::size_t n = 0;
    for (const auto& r : media_test::expected("webm.file")) {
        const auto data = media_test::read_file(media_test::repo() / ".test-data/video-outputs" / r[1]);
        if (data.empty()) continue;
        const auto info = webm_info(data);
        REQUIRE(info.has_value());
        const auto poster = poster_from_webm(data);
        const std::string stem = r[1].substr(0, r[1].size() - 5);
        const auto want = media_test::read_file(media_test::repo() / ".test-data/cpp-media/expected" / (stem + ".poster.webp"));
        CHECK_EQ(summary(*info, poster ? poster->size() : 0), join(r, 2));
        REQUIRE(poster.has_value());
        // The Python posters were saved into the unversioned .test-data/cpp-media/expected/; compare with them when
        // they are still there. Otherwise the poster must be the RIFF/WEBP wrapping of the clip's first VP8 key frame
        // (byte for byte against the Python poster of fixtures/fake.webm in webm_fake_clip_matches_python).
        if (!want.empty()) {
            CHECK(*poster == want);
        } else {
            REQUIRE(info->first_frame.has_value());
            const auto wrapped = vp8_to_webp(*info->first_frame);
            REQUIRE(wrapped.has_value());
            CHECK(*poster == *wrapped);
            CHECK(poster->size() > 20 && std::string(poster->begin(), poster->begin() + 4) == "RIFF" &&
                  std::string(poster->begin() + 8, poster->begin() + 16) == "WEBPVP8 ");
        }
        const auto img = decode_image(*poster);
        REQUIRE(img.has_value());
        CHECK(img->width() == info->width && img->height() == info->height);
        ++n;
    }
    std::fputs(std::format("  [info] real WebM clips compared byte for byte: {}\n", n).c_str(), stderr);
}

TEST(webm_hostile_inputs) {
    const auto data = fixture("fake.webm");
    for (std::size_t n = 0; n < data.size(); ++n) {
        const auto cut = std::span(data).first(n);
        (void)webm_info(cut);
        const auto p = poster_from_webm(cut);
        if (p) CHECK(p->size() <= n + 20);
    }
    const std::vector<std::uint8_t> head = bytes("\x1a\x45\xdf\xa3\x80");
    // A Segment whose size is near 2^63 / 2^56 and an unknown-size Segment: bounded by the buffer.
    for (const auto sz : {std::string_view("\x01\x7f\xff\xff\xff\xff\xff\xfe", 8), std::string_view("\x01\xff\xff\xff\xff\xff\xff\xff", 8),
                          std::string_view("\xff", 1), std::string_view("\x01\x00\x00\x00\x00\x00\x00\x00", 8)}) {
        std::vector<std::uint8_t> d = head;
        const std::vector<std::uint8_t> seg = bytes("\x18\x53\x80\x67");
        d.insert(d.end(), seg.begin(), seg.end());
        d.insert(d.end(), sz.begin(), sz.end());
        const auto cl = el(0x1F43B675, el(0xA3, bytes("\x81\x00\x00\x80" "abcdefghijklmnop")));
        d.insert(d.end(), cl.begin(), cl.end());
        const auto r = webm_info(d);
        REQUIRE(r.has_value());
        CHECK(r->frames <= 1);
    }
    // Zero-length elements everywhere.
    std::vector<std::uint8_t> zeros = head;
    for (int i = 0; i < 1000; ++i) {
        zeros.push_back(0xA3);
        zeros.push_back(0x80);
    }
    const auto z = webm_info(zeros);
    CHECK(!z);   // a zero-length block's track number is read past it (Python: IndexError at the end) -> error, no crash
    // Deep nesting: 100 Segments inside each other.
    std::vector<std::uint8_t> deep = bytes("payload");
    for (int i = 0; i < 100; ++i) deep = el(0x18538067, deep);
    deep.insert(deep.begin(), head.begin(), head.end());
    const auto d = webm_info(deep);
    REQUIRE(!d);
    CHECK_EQ(d.error().code, std::string("limit"));
    // Element-count bomb: 2.1 million two-byte Void elements.
    std::vector<std::uint8_t> many = head;
    many.reserve(4'300'000);
    for (std::size_t i = 0; i < 2'100'000; ++i) {
        many.push_back(0xEC);
        many.push_back(0x80);
    }
    const auto m = webm_info(many);
    REQUIRE(!m);
    CHECK_EQ(m.error().code, std::string("limit"));
    // Duration of a bad width is refused like Python's struct.error.
    std::vector<std::uint8_t> dur = head;
    const auto bad = el(0x18538067, el(0x4489, bytes("abc")));
    dur.insert(dur.end(), bad.begin(), bad.end());
    CHECK(!webm_info(dur));
}

TEST(webm_vp8_to_webp_layout) {
    const auto odd = vp8_to_webp(bytes("abc"));
    REQUIRE(odd.has_value());
    CHECK_EQ(odd->size(), std::size_t{24});
    CHECK(odd->at(4) == 16 && odd->at(16) == 3 && odd->back() == 0);   // RIFF size 4+8+3+1, chunk size 3, pad
    const auto even = vp8_to_webp(bytes("ab"));
    REQUIRE(even.has_value());
    CHECK_EQ(even->size(), std::size_t{22});
}

TEST(glb_validation) {
    const auto ok = glb(R"({"asset":{"version":"2.0"}})", 16);
    CHECK(glb_magic_ok(ok));
    const auto v = validate_glb(ok);
    REQUIRE(v.has_value());
    CHECK(v->version == 2 && v->bin && v->bin->size() == 16 && v->json.size() % 4 == 0);
    CHECK(validate_glb(glb(R"({"asset":{}})", 0)).has_value());
    for (std::size_t n = 0; n < ok.size(); ++n) CHECK(!validate_glb(std::span(ok).first(n)));
    auto wrong_len = ok;
    wrong_len[8] ^= 4;
    CHECK(!validate_glb(wrong_len));
    auto v1 = ok;
    v1[4] = 1;
    CHECK(!validate_glb(v1));
    auto huge = ok;
    huge[12] = 0xFC; huge[13] = 0xFF; huge[14] = 0xFF; huge[15] = 0xFF;   // JSON chunk length near 4 GB
    CHECK(!validate_glb(huge));
    auto bin_first = ok;
    bin_first[16] = 0x42; bin_first[17] = 0x49; bin_first[18] = 0x4E; bin_first[19] = 0;
    CHECK(!validate_glb(bin_first));
    CHECK(!validate_glb(ok, 1024, 8));                 // JSON over the cap
    CHECK(!validate_glb(ok, 10));                      // file over the cap
    CHECK(!glb_magic_ok(bytes("gltf")) && !validate_glb(bytes("")));
}
