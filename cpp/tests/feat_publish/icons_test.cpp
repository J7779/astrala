// Icons: SVG allow-list sanitiser against hostile input (and a fixed-seed mutation loop: never crashes, never lets
// script, event handlers, external references or entities through), raster checks by content, the upload route and
// the serving headers.
#include <random>
#include <regex>

#include "astrala/feat_publish/icons.hpp"
#include "astrala/media/image.hpp"
#include "fakes.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_publish;

namespace {

constexpr std::string_view kNs = R"(xmlns="http://www.w3.org/2000/svg")";

std::string svg(std::string_view inner) { return std::format("<svg {}>{}</svg>", kNs, inner); }

// What must never survive sanitising.
bool unsafe(const std::string& out) {
    std::string scan = out;
    if (scan.starts_with("<svg xmlns=\"http://www.w3.org/2000/svg\"")) scan.erase(0, 40);
    for (std::string_view ok : {"&amp;", "&lt;", "&gt;", "&quot;", "&#10;", "&#13;", "&#09;"}) {
        for (auto p = scan.find(ok); p != std::string::npos; p = scan.find(ok, p)) scan.replace(p, ok.size(), " ");
    }
    static const std::regex bad2(R"(<script|<foreignObject|<image|<use[ />]|<a[ />]|<iframe|<animate|<set[ />]|<[^>]*\son[a-z]+=|="[^"]*(javascript:|data:|https?:|//)|xlink:|<!|<\?|&|<style>[^<]*(url\s*\(|@import))",
                                 std::regex::icase);
    return std::regex_search(scan, bad2);
}

}   // namespace

TEST(svg_hostile_inputs_are_cleaned_or_refused) {
    const std::vector<std::string> hostile = {
        svg("<script>alert(1)</script><path d='M0 0'/>"),
        svg("<path d='M0 0' onload='alert(1)' OnClick='x'/>"),
        svg("<a href='javascript:alert(1)'><path d='M0 0'/></a>"),
        svg("<image href='https://evil/x.png'/><path d='M0 0'/>"),
        svg("<use href='#x'/><path d='M0 0'/>"),
        svg("<foreignObject><body xmlns='http://www.w3.org/1999/xhtml'><script>x</script></body></foreignObject><path d='M0 0'/>"),
        svg("<style>@import url(https://evil/x.css); .a{}</style><path d='M0 0'/>"),
        svg("<style>.a{background:url(https://evil)}</style><path d='M0 0'/>"),
        svg("<path d='M0 0' style='fill:url(https://evil/x)'/>"),
        svg("<path d='M0 0' fill='url(#ok)' stroke='url( \"#g\" )'/>"),
        svg("<linearGradient id='g' href='https://evil/x'/><linearGradient id='h' href='#g'/><path d='M0 0'/>"),
        svg("<path d='M0 0' style='behavior:url(x.htc)'/>"),
        svg("<path d='M0 0' style='-moz-binding:url(x)'/>"),
        svg("<path d='M0 0' style='width:expression(alert(1))'/>"),
        svg("<animate attributeName='href' to='javascript:alert(1)'/><path d='M0 0'/>"),
        svg("<set attributeName='onload' to='alert(1)'/><path d='M0 0'/>"),
        svg("<path xmlns:x='http://www.w3.org/1999/xlink' x:href='javascript:1' d='M0 0'/>"),
        "<!DOCTYPE svg [<!ENTITY x 'y'>]>" + svg("<text>&x;</text>"),
        svg("<text>&x;</text>"),
        "<?xml-stylesheet href='https://evil'?>" + svg("<path d='M0 0'/>"),
        svg("<path d='M0 0'/><?pi x?>"),
        svg("<text>&#0;</text>"),
        svg("<text>a</text") ,
        svg("<x:path d='M0 0'/>"),
        "<svg " + std::string(kNs) + " a='1' a='2'><path d='M0 0'/></svg>",
        svg("<path d='M0 0'/>") + "<svg/>",
        "<html " + std::string(kNs) + "><path d='M0 0'/></html>",
        svg("<text>\xc3\x28</text>"),
        svg("<path d='M0 0' fill='&#x6a;avascript:x'/>"),
        svg("<path d='M0 0' fill='java&#x9;script:x'/>"),
        svg("<style><![CDATA[</style><script>alert(1)</script>]]></style><path d='M0 0'/>"),
        svg("<path d='M0 0' fill='data:text/html,x'/>"),
        svg("<path d='M0 0' fill='//evil'/>"),
        svg("<title><script>x</script>t</title><path d='M0 0'/>"),
    };
    for (const auto& input : hostile) {
        auto r = icons::sanitize_svg(input);
        if (r) {
            if (unsafe(*r)) CHECK_EQ(*r, std::string("<safe output>"));
            CHECK(r->starts_with("<svg xmlns=\"http://www.w3.org/2000/svg\""));
        }
    }
    CHECK(!icons::sanitize_svg(std::string(icons::kMaxSvgBytes + 1, ' ')).has_value());
    std::string deep = std::string("<svg ") + std::string(kNs) + ">";
    for (int i = 0; i < 100000; ++i) deep += "<g>";
    CHECK(!icons::sanitize_svg(deep).has_value());   // depth bounded (no recursion blow-up), size bounded
}

TEST(svg_fixed_seed_mutation_loop) {
    const std::vector<std::string> seeds = {
        svg("<g fill='#f00'><path d='M0 0 L1 1'/><circle r='2' cx='1' cy='1'/></g><text x='1'>Hi<tspan>t</tspan>x</text>"),
        svg("<defs><linearGradient id='g'><stop offset='0' stop-color='#fff'/></linearGradient></defs><rect width='1' height='1' fill='url(#g)'/>"),
        svg("<style>.a{fill:red}</style><title>T &amp; t</title><path class='a' d='M0 0'/>"),
    };
    const std::string alphabet = "<>/=\"'&;#:x!?[]-() \n\tonloadscriptjavascript:hrefurl@import\\\x00\xff\xc3";
    std::mt19937 rng(0xA57A1A);
    int accepted = 0;
    for (int i = 0; i < 4000; ++i) {
        std::string s = seeds[static_cast<std::size_t>(i) % seeds.size()];
        const int edits = 1 + static_cast<int>(rng() % 6);
        for (int e = 0; e < edits; ++e) {
            const std::size_t pos = rng() % (s.size() + 1);
            switch (rng() % 4) {
                case 0: s.insert(pos, 1, alphabet[rng() % alphabet.size()]); break;
                case 1: if (pos < s.size()) s.erase(pos, 1); break;
                case 2: if (pos < s.size()) s[pos] = alphabet[rng() % alphabet.size()]; break;
                default: {
                    static const std::vector<std::string> chunks = {"<script>", " onload='x'", "javascript:", "<a href='x'>", "&ent;",
                                                                    "<!ENTITY", "]]>", "<![CDATA[", "<image/>", " href='https://e'"};
                    s.insert(pos, chunks[rng() % chunks.size()]);
                }
            }
        }
        auto r = icons::sanitize_svg(s);
        if (r) {
            ++accepted;
            if (unsafe(*r)) CHECK_EQ(*r, std::string("<safe output>"));
            // the output parses again and is stable (sanitising twice changes nothing)
            auto again = icons::sanitize_svg(*r);
            CHECK(again.has_value());
            if (again) CHECK_EQ(*again, *r);
        }
    }
    CHECK(accepted > 100);
}

TEST(icon_upload_checks_content_and_serves_safely) {
    pubtest::World w("icons");
    REQUIRE(w.app->ok());
    auto up = w.app->post("/api/publish/ag_a/icon", svg("<script>x</script><path d='M0 0' onclick='x'/>"), "Content-Type: image/svg+xml\r\n");
    CHECK_EQ(up.status, 200);
    const std::string ref = up.json()["icon_image"].str();
    CHECK(icons::ref_ok(ref));
    auto served = w.app->get(ref);
    CHECK_EQ(served.status, 200);
    CHECK(served.body.find("script") == std::string::npos);
    CHECK(served.body.find("onclick") == std::string::npos);
    CHECK(served.header("content-security-policy").find("default-src 'none'") != std::string::npos);
    CHECK_EQ(served.header("x-content-type-options"), std::string("nosniff"));
    // declared type must match the content; HTML and GIF are refused by content
    CHECK_EQ(w.app->post("/api/publish/ag_a/icon", svg("<path d='M0 0'/>"), "Content-Type: image/png\r\n").status, 400);
    CHECK_EQ(w.app->post("/api/publish/ag_a/icon", "<html><script>x</script></html>", "Content-Type: image/svg+xml\r\n").status, 400);
    CHECK_EQ(w.app->post("/api/publish/ag_a/icon", "GIF89a....", "Content-Type: image/gif\r\n").status, 400);
    // a PNG header with garbage behind it is not an image
    CHECK_EQ(w.app->post("/api/publish/ag_a/icon", std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, 'x'), "Content-Type: image/png\r\n").status, 400);
    // names that are not icon names never reach the disk
    CHECK_EQ(w.app->get("/icons/..%2Fconfig.json").status, 404);
    CHECK_EQ(w.app->get("/icons/" + std::string(32, 'a') + ".html").status, 404);
    auto del = w.app->del("/api/publish/ag_a/icon");
    CHECK_EQ(del.status, 200);
    CHECK_EQ(w.app->get(ref).status, 404);
}

TEST(raster_icon_goes_through_the_sandboxed_probe) {
    auto img = media::RgbaImage::create(40, 20);
    REQUIRE(img.has_value());
    for (auto& b : img->pixels()) b = 200;
    auto png = media::encode_png(*img);
    REQUIRE(png.has_value());
    const std::string data(png->begin(), png->end());
    const auto work = std::filesystem::path(testing::scratch_base()) / "icon-work";
    auto files = icons::process(data, "image/png", work);
    if (!files && files.error().status == 503 && std::getenv("ASTRALA_MEDIA_PROBE") == nullptr) return;   // no probe child here
    REQUIRE(files.has_value());
    REQUIRE(files->size() == 2u);
    CHECK((*files)[0].first.ends_with(".png"));
    CHECK((*files)[1].first.ends_with("-64.png"));
    auto big = media::probe_image(media::Bytes(reinterpret_cast<const std::uint8_t*>((*files)[0].second.data()), (*files)[0].second.size()));
    REQUIRE(big.has_value());
    CHECK_EQ(big->width, 256u);
    CHECK_EQ(big->height, 256u);
    // a JPEG declared as PNG is refused by content
    CHECK(!icons::process(data, "image/jpeg", work).has_value());
}
