// Static files and file responses: content types, dotfiles, symlinks, Range and conditional edge cases.
#include "fileio.hpp"   // cpp/src/http: pread_at

#include <filesystem>
#include <format>
#include <fstream>
#include <string>

#include "astrala/http/http.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::http;

namespace {

const std::filesystem::path kRoot = std::filesystem::path(ASTRALA_HTTP_TEST_DATA) / "static";
const std::filesystem::path kOutside = std::filesystem::path(ASTRALA_HTTP_TEST_DATA) / "outside";

void write_file(const std::filesystem::path& p, std::string_view data) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << data;
}

void setup() {
    std::filesystem::remove_all(kRoot);
    std::filesystem::remove_all(kOutside);
    write_file(kRoot / "js/app.js", "console.log(1)");
    write_file(kRoot / "css/tokens.css", "a{}");
    write_file(kRoot / "ten.txt", "0123456789");
    write_file(kRoot / "empty.txt", "");
    write_file(kRoot / ".env", "SECRET=1");
    write_file(kRoot / ".git/config", "x");
    write_file(kRoot / "LICENSE", "license");
    write_file(kRoot / "data.bin", "bin");
    write_file(kRoot / "brand/favicon.svg", "<svg/>");
    write_file(kOutside / "secret.txt", "outside");
    // Absolute targets (the test-data folder is a relative path in the Windows build).
    std::filesystem::create_directory_symlink(std::filesystem::absolute(kOutside), kRoot / "escape");
    std::filesystem::create_symlink(std::filesystem::absolute(kOutside / "secret.txt"), kRoot / "link.txt");
    std::filesystem::create_symlink(std::filesystem::absolute(kRoot / "ten.txt"), kRoot / "inside-link.txt");
}

Request get(std::string_view target, Headers h = {}) {
    auto r = Request::synthetic("GET", target, std::move(h));
    return std::move(*r);
}

// The bytes a file response would send.
std::string file_bytes(Response& r) {
    auto* f = r.file_body();
    if (f == nullptr) return r.body();
    std::string out(static_cast<std::size_t>(f->length), '\0');
    const auto n = astrala::fileio::pread_at(f->fd.get(), out.data(), out.size(), static_cast<std::uint64_t>(f->offset));
    out.resize(n < 0 ? 0 : static_cast<std::size_t>(n));
    return out;
}

}   // namespace

TEST(content_types) {
    CHECK_EQ(content_type_for("a.js"), std::string_view("text/javascript; charset=utf-8"));
    CHECK_EQ(content_type_for("x/a.MJS"), std::string_view("text/javascript; charset=utf-8"));
    CHECK_EQ(content_type_for("a.css"), std::string_view("text/css; charset=utf-8"));
    CHECK_EQ(content_type_for("a.html"), std::string_view("text/html; charset=utf-8"));
    CHECK_EQ(content_type_for("a.svg"), std::string_view("image/svg+xml"));
    CHECK_EQ(content_type_for("a.woff2"), std::string_view("font/woff2"));
    CHECK_EQ(content_type_for("a.json"), std::string_view("application/json"));
    CHECK_EQ(content_type_for("a.png"), std::string_view("image/png"));
    CHECK_EQ(content_type_for("a.webp"), std::string_view("image/webp"));
    CHECK_EQ(content_type_for("a.wasm"), std::string_view("application/wasm"));
    CHECK_EQ(content_type_for("a.txt"), std::string_view("text/plain; charset=utf-8"));
    CHECK_EQ(content_type_for("a.ico"), std::string_view("image/x-icon"));
    CHECK_EQ(content_type_for("site.webmanifest"), std::string_view("application/manifest+json"));
    CHECK(content_type_for("LICENSE").empty());
    CHECK(content_type_for(".js").empty());
    CHECK(content_type_for("a.exe").empty());
}

TEST(static_serving_rules) {
    setup();
    auto files = StaticFiles::open(kRoot);
    REQUIRE(files.has_value());
    auto serve = [&](std::string_view rel) -> Result<Response> {
        Request q = get("/static/x");
        return files->serve(q, rel);
    };
    auto ok = serve("js/app.js");
    REQUIRE(ok.has_value());
    CHECK_EQ(ok->status(), 200);
    CHECK_EQ(ok->headers().get_or("content-type", ""), std::string_view("text/javascript; charset=utf-8"));
    CHECK_EQ(ok->headers().get_or("x-content-type-options", ""), std::string_view("nosniff"));
    CHECK_EQ(ok->headers().get_or("cache-control", ""), std::string_view("no-cache"));
    CHECK(ok->headers().get("etag").has_value());
    CHECK(ok->headers().get("last-modified").has_value());
    CHECK_EQ(file_bytes(*ok), std::string("console.log(1)"));
    for (std::string_view denied : {"", "js", "js/", ".env", ".git/config", "js/.hidden", "LICENSE", "data.bin",
                                    "escape/secret.txt", "link.txt", "nope.js", "../outside/secret.txt", "js/../../outside/secret.txt"}) {
        auto r = serve(denied);
        CHECK(!r.has_value());
        if (r) std::fputs(std::format("    served: {:?}\n", denied).c_str(), stderr);
        if (!r) CHECK_EQ(r.error().status, 404);
    }
    auto inside = serve("inside-link.txt");   // a symlink that stays inside the root is fine
    REQUIRE(inside.has_value());
    CHECK_EQ(file_bytes(*inside), std::string("0123456789"));
    auto post = Request::synthetic("POST", "/static/js/app.js");
    auto p = files->serve(*post, "js/app.js");
    REQUIRE(!p.has_value());
    CHECK_EQ(p.error().status, 405);
    // mounted on a router
    Router router;
    REQUIRE(mount_static(router, "/static", std::make_shared<const StaticFiles>(std::move(*files))).has_value());
    Request q = get("/static//css/tokens.css");
    Response rr = router.handle(q);
    CHECK_EQ(rr.status(), 200);
    Request q2 = get("/static/.env");
    CHECK_EQ(router.handle(q2).status(), 404);
}

TEST(range_and_conditional_edge_cases) {
    setup();
    auto files = StaticFiles::open(kRoot);
    REQUIRE(files.has_value());
    auto with = [&](std::string_view name, std::string_view value, std::string_view rel = "ten.txt") {
        Headers h;
        h.add(std::string(name), std::string(value));
        Request q = get("/x", h);
        auto r = files->serve(q, rel);
        return std::move(*r);
    };
    struct Case {
        std::string_view range;
        int status;
        std::string_view body;
        std::string_view content_range;
    };
    const Case cases[] = {
        {"bytes=0-3", 206, "0123", "bytes 0-3/10"},
        {"bytes=2-2", 206, "2", "bytes 2-2/10"},
        {"bytes=7-", 206, "789", "bytes 7-9/10"},
        {"bytes=-3", 206, "789", "bytes 7-9/10"},
        {"bytes=-20", 206, "0123456789", "bytes 0-9/10"},
        {"bytes=5-100", 206, "56789", "bytes 5-9/10"},
        {"bytes=9-9", 206, "9", "bytes 9-9/10"},
        {"BYTES=0-0", 206, "0", "bytes 0-0/10"},
        {"bytes=10-", 416, "", "bytes */10"},
        {"bytes=10-20", 416, "", "bytes */10"},
        {"bytes=-0", 416, "", "bytes */10"},
        {"bytes=3-1", 200, "0123456789", ""},
        {"bytes=0-1,3-4", 200, "0123456789", ""},
        {"bytes=abc", 200, "0123456789", ""},
        {"bytes=-", 200, "0123456789", ""},
        {"items=0-1", 200, "0123456789", ""},
        {"bytes=99999999999999999999-", 200, "0123456789", ""},
        {"bytes=18446744073709551615-", 200, "0123456789", ""},
        {"bytes=1844674407370955161-", 416, "", "bytes */10"},
    };
    for (const auto& c : cases) {
        Response r = with("Range", c.range);
        CHECK_EQ(r.status(), c.status);
        CHECK_EQ(file_bytes(r), std::string(c.body));
        CHECK_EQ(r.headers().get_or("content-range", ""), c.content_range);
        if (r.status() != c.status) std::fputs(std::format("    range: {:?}\n", c.range).c_str(), stderr);
    }
    Response empty = with("Range", "bytes=0-", "empty.txt");
    CHECK_EQ(empty.status(), 416);
    // conditional requests
    Response full = with("X", "1");
    const std::string etag(full.headers().get_or("etag", ""));
    const std::string lm(full.headers().get_or("last-modified", ""));
    CHECK_EQ(with("If-None-Match", etag).status(), 304);
    CHECK_EQ(with("If-None-Match", "W/" + etag).status(), 304);
    CHECK_EQ(with("If-None-Match", "\"other\", " + etag).status(), 304);
    CHECK_EQ(with("If-None-Match", "*").status(), 304);
    CHECK_EQ(with("If-None-Match", "\"other\"").status(), 200);
    CHECK_EQ(with("If-Modified-Since", lm).status(), 304);
    CHECK_EQ(with("If-Modified-Since", "Thu, 01 Jan 1970 00:00:00 GMT").status(), 200);
    CHECK_EQ(with("If-Modified-Since", "garbage").status(), 200);
    Response nm = with("If-None-Match", etag);
    CHECK(nm.headers().get("etag").has_value());
    CHECK(nm.body().empty());
    // If-Range: a matching validator allows the range, a stale one serves the whole file
    Headers h;
    h.add("Range", "bytes=0-1");
    h.add("If-Range", etag);
    Request q = get("/x", h);
    CHECK_EQ(files->serve(q, "ten.txt")->status(), 206);
    Headers h2;
    h2.add("Range", "bytes=0-1");
    h2.add("If-Range", "\"stale\"");
    Request q2 = get("/x", h2);
    CHECK_EQ(files->serve(q2, "ten.txt")->status(), 200);
    Headers h3;
    h3.add("Range", "bytes=0-1");
    h3.add("If-Range", lm);
    Request q3 = get("/x", h3);
    CHECK_EQ(files->serve(q3, "ten.txt")->status(), 206);
    // serve_file on a path
    Request plain = get("/x");
    auto sf = serve_file(plain, kRoot / "ten.txt", "text/plain");
    REQUIRE(sf.has_value());
    CHECK_EQ(file_bytes(*sf), std::string("0123456789"));
    CHECK(!serve_file(plain, kRoot / "missing", "text/plain").has_value());
    CHECK(!serve_file(plain, kRoot / "js", "text/plain").has_value());
}
