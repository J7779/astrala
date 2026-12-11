// Port of tests/unit/test_chatx.py Markdown / share-page / policy rows (astrala/sharehtml.py,
// astrala/features/chatx.py POLICY) onto feat_chats. Builder port-u2. The extraction rows are
// docs/extract_test.cpp ported_chatx_expectations; Python's html.parser audit is a small tag/attribute scanner here.
#include <filesystem>
#include <fstream>
#include <regex>

#include "astrala/app/policy.hpp"
#include "chats_internal.hpp"
#include "fixture.hpp"
#include "test.hpp"

using astrala::Json;
using namespace astrala::feat_chats;
using namespace chats_test;
namespace stdfs = std::filesystem;

namespace {

struct Audit {
    std::vector<std::string> tags;
    std::vector<std::tuple<std::string, std::string, std::string>> attrs;   // tag, name, value
};

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Start tags and their attributes, as html.parser reports them (enough for generated, well-formed output).
Audit audit(const std::string& doc) {
    Audit a;
    static const std::regex tag(R"(<([a-zA-Z][a-zA-Z0-9]*)((?:\s+[^\s=>/]+(?:\s*=\s*(?:"[^"]*"|'[^']*'|[^\s>]+))?)*)\s*/?>)");
    static const std::regex attr(R"re(([^\s=>/]+)(?:\s*=\s*("([^"]*)"|'([^']*)'|([^\s>]+)))?)re");
    for (auto it = std::sregex_iterator(doc.begin(), doc.end(), tag); it != std::sregex_iterator(); ++it) {
        const std::string name = lower((*it)[1].str());
        a.tags.push_back(name);
        const std::string rest = (*it)[2].str();
        for (auto at = std::sregex_iterator(rest.begin(), rest.end(), attr); at != std::sregex_iterator(); ++at) {
            std::string v = (*at)[3].matched ? (*at)[3].str() : (*at)[4].matched ? (*at)[4].str() : (*at)[5].str();
            for (std::size_t p; (p = v.find("&amp;")) != std::string::npos;) v.replace(p, 5, "&");
            for (std::size_t p; (p = v.find("&quot;")) != std::string::npos;) v.replace(p, 6, "\"");
            a.attrs.emplace_back(name, lower((*at)[1].str()), v);
        }
    }
    return a;
}

bool safe_href(const std::string& v) { return v.starts_with("http:") || v.starts_with("https:") || v.starts_with("mailto:"); }

const std::vector<std::string> kHostile = {
    "<script>alert(1)</script>",
    "<img src=x onerror=alert(1)>",
    "[click](javascript:alert(1))",
    "[click](JaVaScRiPt:alert(1))",
    "[x](data:text/html;base64,PHNjcmlwdD4=)",
    "[x](https://ok.example/\" onmouseover=\"alert(1))",
    "[x](https://a.example/\"onclick=alert(1)//)",
    "![img](https://tracker.example/pixel.png)",
    "https://example.com/\"><script>alert(1)</script>",
    "```html\n</code></pre><script>alert(1)</script>\n```",
    "```\"><script>x</script>\n```",
    "| <b onclick=x>a</b> | b |\n|---|---|\n| <svg onload=alert(1)> | `<iframe>` |",
    "<a href=\"javascript:alert(1)\">x</a>",
    "**<style>body{}</style>** _<math><mi xlink:href=\"javascript:1\">_",
    "> <form action=https://evil><input name=a></form>",
    "- <object data=x></object>\n- [ok](mailto:a@b.c)",
    std::string("\0<scr\0ipt>", 10),
};

void write_bytes(const stdfs::path& p, const std::string& b) { std::ofstream(p, std::ios::binary) << b; }

}   // namespace

TEST(chatx_markdown_basics) {
    auto out = share_markdown("# Title\n\nSome **bold**, *em*, `code <x>` and [link](https://example.com/a?b=1&c=2).\n\n"
                              "- one\n- two\n  - nested\n\n1. first\n2. second\n\n```python\nif a < b:\n    pass\n```\n\n"
                              "| a | b |\n|---|---|\n| 1 | 2 |\n\n> quoted\n\n---");
    REQUIRE(out.has_value());
    for (const char* want : {"<h2>Title</h2>", "<strong>bold</strong>", "<em>em</em>", "<code>code &lt;x&gt;</code>",
                             "<a href=\"https://example.com/a?b=1&amp;c=2\" rel=\"noopener noreferrer\">link</a>", "<ul><li>one</li><li>two",
                             "<li>nested</li>", "<ol><li>first</li><li>second</li></ol>", "<code class=\"lang-python\">if a &lt; b:\n    pass</code>",
                             "<th>a</th>", "<td>2</td>", "<blockquote>", "<hr>"})
        CHECK_EQ(std::format("{} {}", want, out->find(want) != std::string::npos), std::format("{} true", want));
}

TEST(chatx_markdown_is_inert_with_hostile_input) {
    for (const auto& src : kHostile) {
        auto out = share_markdown(src);
        REQUIRE(out.has_value());
        const std::string low = lower(*out);
        for (const char* tag : {"script", "img", "iframe", "svg", "form", "object", "style", "math", "b "})
            CHECK_EQ(std::format("{} <{} {}", src, tag, low.find(std::string("<") + tag) != std::string::npos), std::format("{} <{} false", src, tag));
        for (const auto& [tag, k, v] : audit(*out).attrs) {
            CHECK_EQ(std::format("{} {}", tag, k), std::format("{} {}", tag, (k == "href" || k == "rel" || k == "class" || k == "start") ? k : "?"));
            if (k == "href") CHECK(safe_href(v));
            else CHECK(v.find('"') == std::string::npos);
        }
    }
}

TEST(chatx_share_page_with_hostile_transcript) {
    const auto root = stdfs::path(astrala::testing::scratch_base()) / "chatx-ported";
    std::error_code ec;
    stdfs::remove_all(root, ec);
    const auto uploads = root / "uploads";
    stdfs::create_directories(uploads, ec);
    const std::string png_head("\x89PNG\r\n\x1a\n", 8);
    write_bytes(uploads / "a.png", png_head + std::string(100, '\0'));
    write_bytes(uploads / "b.png", png_head + std::string(kShareMaxImage + 1, '\0'));
    write_bytes(root / "secret.png", png_head + std::string(10, '\0'));
    std::string joined;
    for (const auto& h : kHostile) joined += (joined.empty() ? "" : "\n\n") + h;
    Json images = Json::array();
    for (const auto& p : {uploads / "a.png", uploads / "b.png", root / "secret.png"}) images.push_back(p.string());
    Json msgs = Json::array();
    msgs.push_back(Json::object({{"role", "user"}, {"content", joined}, {"images", images}}));
    msgs.push_back(Json::parse(R"({"role": "assistant", "content": "Answer <svg/onload=alert(1)>", "reasoning_content": "<script>think()</script>",
        "tool_calls": [{"id": "c1", "name": "<img src=x onerror=alert(1)>", "arguments": {"q": "</pre><script>1</script>"}}],
        "stats": {"output_tokens": "<b>9</b>", "tps": 3}})").value());
    msgs.push_back(Json::parse(R"({"role": "tool", "tool_call_id": "c1", "content": "<script>alert('tool')</script>"})").value());
    msgs.push_back(Json::parse(R"({"role": "notice", "content": "<img src=x onerror=1>"})").value());
    const Json chat = Json::object({{"title", "<script>alert('t')</script>"}, {"model", "m\"><img src=x onerror=1>"}, {"agent_name", "<b>A</b>"},
                                    {"updated", 1.7e9}, {"messages", msgs}});
    auto doc = render_chat(chat, true, true, uploads, "Astrala", 0);
    REQUIRE(doc.has_value());
    const Audit a = audit(*doc);
    for (const char* t : {"script", "svg", "iframe"}) CHECK(std::ranges::find(a.tags, std::string(t)) == a.tags.end());
    for (const auto& [tag, k, v] : a.attrs) {
        CHECK(!k.starts_with("on"));
        if (k == "href") CHECK(safe_href(v));
        if (k == "src") CHECK(tag == "img" && v.starts_with("data:image/png;base64,"));
    }
    CHECK_EQ(std::ranges::count(a.tags, std::string("img")), 1);   // the small upload only
    CHECK(doc->find("<details><summary>Reasoning</summary>") != std::string::npos);
    CHECK(doc->find("Tool call:") != std::string::npos);
    CHECK(doc->find("&lt;script&gt;alert(&#x27;tool&#x27;)&lt;/script&gt;") != std::string::npos);
    CHECK(doc->find("prefers-color-scheme:dark") != std::string::npos);
    CHECK(doc->find("http-equiv=\"Content-Security-Policy\"") != std::string::npos);
    CHECK(doc->find("<link") == std::string::npos && doc->find("@import") == std::string::npos && doc->find("url(") == std::string::npos);
    auto quiet = render_chat(chat, false, false, uploads, "Astrala", 0);
    REQUIRE(quiet.has_value());
    CHECK(quiet->find("Reasoning") == std::string::npos);
    CHECK(quiet->find("Tool call:") == std::string::npos);
    stdfs::remove_all(root, ec);
}

TEST(chatx_policy_covers_every_route) {
    TestApp app(options(true, "chatx-policy"));
    REQUIRE(app.ok());
    auto& pol = app.services().policy();
    for (const char* path : {"/api/attachments/extract", "/api/prompts", "/api/prompts/abc/x", "/api/prompts/export", "/api/compare/runs",
                             "/api/compare/runs/abc", "/canvas/frame"})
        CHECK_EQ(std::format("{} {}", path, astrala::app::role_name(pol.required_role("GET", path))), std::format("{} user", path));
    CHECK_EQ(std::string(astrala::app::role_name(pol.required_role("GET", "/canvas/katex.css"))), std::string("public"));
}
