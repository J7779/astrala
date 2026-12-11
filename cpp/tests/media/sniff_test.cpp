// Sniffers against the Python answers recorded by make_fixtures.py, plus the cases of tests/unit/test_audioin.py,
// tests/unit/test_store_uploads.py and the security cases (SVG/HTML smuggled as images).
#include "fixtures.hpp"
#include "test.hpp"

#include <astrala/media/sniff.hpp>

#include <map>

using namespace astrala::media;
using media_test::bytes;
using media_test::fixture;
using media_test::py;

namespace {
std::optional<std::string_view> opt(std::optional<std::string_view> v) { return v; }
std::string show(std::optional<std::string_view> v) { return v ? std::string(*v) : "None"; }
}   // namespace

TEST(sniff_matches_python_on_every_fixture) {
    const auto rows = media_test::expected("sniff");
    REQUIRE(rows.size() >= 40);
    for (const auto& r : rows) {
        REQUIRE(r.size() == 7);
        const auto d = fixture(r[1]);
        REQUIRE(!d.empty());
        CHECK_EQ(show(sniff_image_store(d)) + " " + r[1], show(py(r[2])) + " " + r[1]);
        CHECK_EQ(show(sniff_image_media(d)) + " " + r[1], show(py(r[3])) + " " + r[1]);
        CHECK_EQ(show(sniff_audio_in(d)) + " " + r[1], show(py(r[4])) + " " + r[1]);
        CHECK_EQ(std::string(sniff_audio_any(d) ? "1" : "0") + " " + r[1], r[5] + " " + r[1]);
        CHECK_EQ(show(sniff_icon(d)) + " " + r[1], show(py(r[6])) + " " + r[1]);
    }
}

TEST(sniff_general_kinds) {
    const std::map<std::string, Kind> want = {
        {"rgb.png", Kind::png}, {"anim.png", Kind::png}, {"photo.jpg", Kind::jpeg}, {"cmyk.jpg", Kind::jpeg},
        {"anim.gif", Kind::gif}, {"lossy.webp", Kind::webp}, {"tiny.bmp", Kind::bmp}, {"tiny.tiff", Kind::tiff},
        {"tiny.heic", Kind::heic}, {"tiny.avif", Kind::avif}, {"svg_named.png", Kind::svg}, {"polyglot.png", Kind::png},
        {"page.html", Kind::html}, {"doc.pdf", Kind::pdf}, {"tone22_16.wav", Kind::wav}, {"tone.m4a", Kind::m4a},
        {"tone.flac", Kind::flac}, {"opus.ogg", Kind::ogg}, {"opus.webm", Kind::webm}, {"fake.webm", Kind::webm},
        {"tone.aiff", Kind::aiff}, {"tone.caf", Kind::caf}};
    for (const auto& [name, kind] : want) {
        const auto d = fixture(name);
        if (d.empty() && (name == "tiny.heic" || name == "tiny.avif")) continue;   // sips could not write it
        CHECK_EQ(std::string(kind_name(sniff(d))) + " " + name, std::string(kind_name(kind)) + " " + name);
    }
    CHECK(sniff(bytes("glTF\x02\0\0\0")) == Kind::glb);
    CHECK(sniff(bytes("ID3\x04" + std::string(20, '\0'))) == Kind::mp3);
    CHECK(sniff(bytes("\xff\xfb\x90\x00" + std::string(20, '\0'))) == Kind::mp3);
    CHECK(sniff(bytes("\xff\xf1\x50\x80" + std::string(20, '\0'))) == Kind::unknown);   // AAC ADTS is not MP3
    CHECK(sniff(bytes("\xef\xbb\xbf  <svg width='1'></svg>")) == Kind::svg);
    CHECK(sniff(bytes("<HTML><script>alert(1)</script>")) == Kind::html);
    CHECK(sniff(bytes("<script>alert(1)</script>")) == Kind::html);
    CHECK(sniff(bytes("<?xml version='1.0'?><note/>")) == Kind::unknown);
    CHECK(sniff(bytes("")) == Kind::unknown);
    CHECK(sniff(bytes("BM")) == Kind::unknown);   // too short to be a BMP header
    CHECK(mime_type(Kind::webm) == "video/webm" && mime_type(Kind::wav) == "audio/wav");
    CHECK(is_raster(Kind::gif) && !is_raster(Kind::svg) && is_audio_container(Kind::ogg) && !is_audio_container(Kind::png));
}

TEST(sniff_audioin_python_cases) {   // tests/unit/test_audioin.py::test_sniff_by_content_not_name
    CHECK(opt(sniff_audio_in(bytes("ID3\x04" + std::string(20, '\0')))) == "mp3");
    CHECK(opt(sniff_audio_in(bytes("\xff\xfb\x90\x00" + std::string(20, '\0')))) == "mp3");
    CHECK(opt(sniff_audio_in(bytes("fLaC" + std::string(20, '\0')))) == "flac");
    CHECK(opt(sniff_audio_in(bytes("OggS" + std::string(20, '\0')))) == "ogg");
    CHECK(opt(sniff_audio_in(bytes(std::string("\0\0\0\x20", 4) + "ftypM4A " + std::string(20, '\0')))) == "m4a");
    CHECK(opt(sniff_audio_in(bytes("\x1a\x45\xdf\xa3" + std::string(20, '\0')))) == "webm");
    CHECK(!sniff_audio_in(bytes("\x89PNG\r\n\x1a\n" + std::string(20, '\0'))));
    CHECK(!sniff_audio_in(bytes("<html><script>alert(1)</script>")));
    CHECK(!sniff_audio_in(bytes("\xff\xf1\x50\x80" + std::string(20, '\0'))));
    CHECK(!sniff_audio_in(bytes("RIFF")));   // under 12 bytes
    CHECK(sniff_audio_any(bytes("\xff\xf1\x50\x80")));   // audiogen's looser frame-sync test accepts ADTS
    CHECK(!sniff_audio_any(bytes("<html>hello</html>")));
    CHECK(!sniff_audio_any(bytes("")));
}

TEST(sniff_store_refuses_non_images) {   // tests/unit/test_store_uploads.py::test_non_images_are_refused
    for (const auto* s : {"<svg xmlns='http://www.w3.org/2000/svg'><script>alert(1)</script></svg>",
                          "<html><script>alert(1)</script></html>", "MZ\x90\x00 not an image", "", "GIF8", "\x89PNG"}) {
        CHECK(!sniff_image_store(bytes(s)));
        CHECK(!sniff_image_media(bytes(s)));
    }
    CHECK(opt(sniff_image_store(fixture("rgb.png"))) == "png");
    CHECK(opt(sniff_image_media(fixture("photo.jpg"))) == "jpg");
    CHECK(opt(sniff_image_store(fixture("photo.jpg"))) == "jpeg");
}

TEST(sniff_icon_svg_rules) {   // astrala/icons.py::sniff
    CHECK(opt(sniff_icon(bytes("<!-- c --><svg>"))) == "SVG");
    CHECK(!sniff_icon(bytes("<!-- c --><svgx>")));
    CHECK(!sniff_icon(bytes("<html><svg></svg></html>")));   // must start with <?xml, <svg or <!--
    CHECK(opt(sniff_icon(bytes("\t\r\n <svg\n/>"))) == "SVG");
    std::string far = "<?xml version='1.0'?>" + std::string(9000, ' ') + "<svg>";
    CHECK(!sniff_icon(bytes(far)));   // the <svg tag must be in the first 8192 bytes
}

TEST(sniff_ocr_and_ollama) {
    CHECK(ocr_image_magic(fixture("tiny.tiff")) && ocr_image_magic(fixture("tiny.bmp")) && ocr_image_magic(fixture("lossy.webp")));
    CHECK(!ocr_image_magic(fixture("svg_named.png")) && !ocr_image_magic(bytes("%PDF-1.4")));
    CHECK(ollama_image_mime(fixture("photo.jpg")) == "image/jpeg");
    CHECK(ollama_image_mime(fixture("anim.gif")) == "image/gif");
    CHECK(ollama_image_mime(fixture("lossy.webp")) == "image/webp");
    CHECK(ollama_image_mime(bytes("anything")) == "image/png");
}
