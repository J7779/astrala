// Byte-for-byte comparison with the Python reference: fixtures/share.json was produced by gen_fixtures.py from
// astrala/sharehtml.py (markdown, inline, render_chat) and astrala/analytics.py (session_markdown).
#include <regex>
#include <cctype>
#include <format>
#include <fstream>
#include <sstream>

#include "astrala/base/fs.hpp"
#include "chats_internal.hpp"
#include "test.hpp"

using astrala::Json;
using namespace astrala::feat_chats;

namespace {
Json load_fixture() {
    auto text = astrala::fs::read_file(std::string(ASTRALA_CHATS_FIXTURES) + "/share.json", 64 * 1024 * 1024);
    if (!text) return Json();
    auto j = Json::parse(*text);
    return j ? *j : Json();
}
// Replaces the first "YYYY-MM-DD HH:MM" (the export time when a chat has no "updated") by "X".
std::string no_stamp(std::string s) {
    for (std::size_t i = 0; i + 16 <= s.size(); ++i) {
        const std::string_view w(s.data() + i, 16);
        if (w[4] == '-' && w[7] == '-' && w[10] == ' ' && w[13] == ':' && std::isdigit(static_cast<unsigned char>(w[0])) != 0) {
            s.replace(i, 16, "X");
            break;
        }
    }
    return s;
}
}   // namespace

TEST(share_markdown_matches_python) {
    const Json fx = load_fixture();
    REQUIRE(fx["cases"].size() > 1000);
    std::size_t bad = 0, shown = 0;
    for (const Json& c : fx["cases"].items()) {
        const std::string& src = c["src"].str();
        auto md = share_markdown(src);
        auto in = share_inline(src);
        const bool ok = md && in && *md == c["markdown"].str() && *in == c["inline"].str();
        if (!ok) {
            ++bad;
            if (shown++ < 5)
                std::fprintf(stderr, "  mismatch src=%s\n   py md=%s\n   c  md=%s\n   py in=%s\n   c  in=%s\n", Json(src).dump().c_str(),
                             c["markdown"].dump().c_str(), Json(md.value_or("<error>")).dump().c_str(), c["inline"].dump().c_str(),
                             Json(in.value_or("<error>")).dump().c_str());
        }
    }
    CHECK_EQ(bad, 0u);
}

TEST(render_chat_matches_python) {
    const Json fx = load_fixture();
    std::size_t n = 0;
    for (const Json& r : fx["renders"].items()) {
        auto page = render_chat(r["chat"], r["reasoning"].bool_or(true), r["tools"].bool_or(true), "", "Astrala & <Co>", now_unix());
        REQUIRE(page);
        // The footer carries the day of rendering: the frozen Python page's date is compared as a date only.
        static const std::regex footer_date("on [0-9]{4}-[0-9]{2}-[0-9]{2}</footer>");
        *page = std::regex_replace(*page, footer_date, "on <date></footer>");
        const std::string want = std::regex_replace(r["page"].str(), footer_date, "on <date></footer>");
        if (*page != want) std::fprintf(stderr, "  render mismatch %zu\n   py=%s\n   c =%s\n", n, Json(want).dump().c_str(), Json(*page).dump().c_str());
        CHECK(*page == want);
        ++n;
    }
    CHECK_EQ(n, 12u);
}

TEST(session_markdown_matches_python) {
    const Json fx = load_fixture();
    for (const Json& m : fx["session_md"].items()) {
        std::string got = session_markdown(m["chat"], static_cast<int>(m["level"].int_or(1)), now_unix());
        std::string want = m["md"].str();
        if (!m["chat"]["updated"].truthy()) {
            got = no_stamp(got);
            want = no_stamp(want);
        }
        if (got != want) std::fprintf(stderr, "  md mismatch\n   py=%s\n   c =%s\n", Json(want).dump().c_str(), Json(got).dump().c_str());
        CHECK(got == want);
    }
}
