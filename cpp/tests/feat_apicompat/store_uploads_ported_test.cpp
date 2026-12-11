// Port of tests/unit/test_store_uploads.py (builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3)): images arriving as
// data: URLs are checked by content and size before they are written (store.save_data_url ->
// feat_apicompat::save_data_url). The PNG is the media tests' fixture rgb.png. Python lowered MAX_IMAGE_BYTES to 1000
// for the size case; here the real 20 MB cap (media::kImageMaxBytes) is passed by one byte.
#include <unistd.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>

#include "astrala/crypto/codec.hpp"
#include "astrala/feat_apicompat/apicompat.hpp"
#include "astrala/media/image.hpp"
#include "test.hpp"

namespace ac = astrala::feat_apicompat;
namespace stdfs = std::filesystem;

namespace {

std::string png() {
    std::ifstream f(stdfs::path(__FILE__).parent_path().parent_path() / "media" / "fixtures" / "rgb.png", std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

std::string url(std::string_view kind, std::string_view data) {
    return std::format("data:image/{};base64,{}", kind, astrala::crypto::codec::base64_encode(astrala::crypto::as_bytes(data)));
}

std::string uploads(std::string_view name) {
    const auto p = stdfs::path(ASTRALA_APP_SCRATCH) / std::format("store-uploads-ported-{}-{}", name, ::getpid()) / "uploads";
    std::error_code ec;
    stdfs::remove_all(p.parent_path(), ec);
    stdfs::create_directories(p.parent_path(), ec);
    return p.string();
}

bool empty_or_missing(const std::string& dir) {
    std::error_code ec;
    return !stdfs::exists(dir, ec) || stdfs::is_empty(dir, ec);
}

}   // namespace

TEST(store_uploads_ported_real_png_is_saved_once) {
    const std::string dir = uploads("once");
    const std::string data = png();
    REQUIRE(data.size() > 8);
    auto p = ac::save_data_url(dir, url("png", data));
    REQUIRE(p.has_value());
    CHECK(p->ends_with(".png"));
    std::ifstream f(dir + "/" + stdfs::path(*p).filename().string(), std::ios::binary);
    CHECK(std::string(std::istreambuf_iterator<char>(f), {}) == data);
    CHECK(ac::save_data_url(dir, url("png", data)) == p);
}

TEST(store_uploads_ported_label_does_not_decide_the_type) {
    const std::string dir = uploads("label");
    auto p = ac::save_data_url(dir, url("jpeg", png()));   // says jpeg, is a png
    REQUIRE(p.has_value());
    CHECK(p->ends_with(".png"));
}

TEST(store_uploads_ported_non_images_are_refused) {
    const std::string dir = uploads("non-images");
    for (const std::string& data : {std::string("<svg xmlns='http://www.w3.org/2000/svg'><script>alert(1)</script></svg>"),
                                    std::string("<html><script>alert(1)</script></html>"), std::string("MZ\x90\x00 not an image", 18),
                                    std::string(), std::string("GIF8"), std::string("\x89PNG")}) {
        CHECK(!ac::save_data_url(dir, url("png", data)).has_value());
    }
    CHECK(empty_or_missing(dir));
}

TEST(store_uploads_ported_other_urls_are_refused) {
    const std::string dir = uploads("other");
    for (const char* bad : {"data:image/svg+xml;base64,PHN2Zz4=", "data:text/html;base64,PGh0bWw+", "http://x/y.png", "data:image/png,rawbytes", ""})
        CHECK(!ac::save_data_url(dir, bad).has_value());
    CHECK(empty_or_missing(dir));
}

TEST(store_uploads_ported_oversized_data_is_refused) {
    const std::string dir = uploads("big");
    std::string big = png();
    big.append(astrala::media::kImageMaxBytes + 1 - big.size(), '\0');
    CHECK(!ac::save_data_url(dir, url("png", big)).has_value());
    CHECK(ac::save_data_url(dir, url("png", png())).has_value());
}
