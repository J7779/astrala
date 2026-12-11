// Port of tests/security/test_markdown.py (slice X1). WEB-2: the chat Markdown renderer never produces an attribute or
// tag chosen by the text it renders. Runs static/js/md.js under node, as the Python test did (skipped without node).
#include <algorithm>
#include <format>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

#if !ASTRALA_WINDOWS
#include <unistd.h>
#endif

#include "kit/kit.hpp"

using namespace astrala::kit;
using namespace std::string_literals;

namespace {

const std::vector<std::string> HOSTILE{
    "![a https://example.com/x/data-poc=1/](https://example.com/y.png)",
    "![a](https://example.com/[b)](https://example.com/z/data-poc=2/)",
    "[x https://e.com/onerror=1/](https://e.com/a)",
    "[1] https://e.com/style=position:fixed/ ![q](https://e.com/i.png)",
    "\0" "0" "\0" " `code` " "\0" "1" "\0" " <img src=x onerror=1> [t](javascript:alert(1))"s,
    "**[b](https://e.com/a_b_c)** _x_ ![i `c` j](https://e.com/p.png) https://e.com/?q=`z`",
};
const std::map<std::string, std::set<std::string>> ALLOWED{
    {"img", {"alt", "src", "loading"}}, {"a", {"href", "target", "rel"}}, {"button", {"class", "data-cite", "title"}}};

std::string which(std::string_view name) {
    const auto path = getenv_str("PATH").value_or("");
#if ASTRALA_WINDOWS
    // Windows: PATH is separated by ';' and a program is <name>.exe (no execute bit).
    std::size_t start = 0;
    while (start <= path.size()) {
        const auto end = path.find(';', start);
        const std::string dir = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!dir.empty()) {
            const auto p = stdfs::path(dir) / (std::string(name) + ".exe");
            std::error_code ec;
            if (stdfs::is_regular_file(p, ec)) return p.string();
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return "";
}
#else
    std::size_t start = 0;
    while (start <= path.size()) {
        const auto end = path.find(':', start);
        const std::string dir = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!dir.empty()) {
            const auto p = stdfs::path(dir) / name;
            std::error_code ec;
            if (stdfs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0) return p.string();
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return "";
}
#endif

std::string replace_once(std::string s, std::string_view from, std::string_view to) {
    const auto at = s.find(from);
    if (at != std::string::npos) s.replace(at, from.size(), to);
    return s;
}

}   // namespace

TEST(test_markdown_inline_output_has_only_known_attributes) {
    const std::string node = which("node");
    if (node.empty()) skip("node is not installed");
    const auto tmp = tmp_path();
    const std::string src = read_file(repo_root() / "static/js/md.js");
    const std::string esc =
        "const esc = (s) => String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;')"
        ".replace(/\"/g,'&quot;').replace(/'/g,'&#39;');";
    CHECK(src.find("import { esc } from './core.js';") != std::string::npos);
    write_file(tmp / "md.mjs", replace_once(src, "import { esc } from './core.js';", esc));
    Json inputs = Json::array();
    for (const auto& h : HOSTILE) inputs.push_back(h);
    write_file(tmp / "run.mjs", "import { md } from './md.mjs';\n" + std::format("const inputs = {};\n", dumps(inputs)) +
                                    "console.log(JSON.stringify(inputs.map((t) => md(t, { cite: () => 'Source \"one\"' }))));\n");
    const auto out = run_command({node, (tmp / "run.mjs").string()}, environ_pairs(), tmp, {}, std::chrono::seconds(30));
    ASSERT_MSG(out.returncode == 0, out.output.substr(out.output.size() > 800 ? out.output.size() - 800 : 0));
    // stdout and stderr are interleaved by run_command: the JSON is the last non-empty line
    std::string last;
    {
        std::size_t start = 0;
        while (start < out.output.size()) {
            const auto end = out.output.find('\n', start);
            std::string line = out.output.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (!line.empty()) last = line;
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }
    const Json htmls = J(last);
    REQUIRE(htmls.size() == HOSTILE.size());
    const std::regex tag_re(R"(<([a-zA-Z0-9]+)((?:\s[^<>]*)?)>)");
    const std::regex name_re(R"re(\s([^\s="]+)="[^"]*")re");
    const std::regex href_re(R"re(href="([^"]*)")re");
    const std::set<std::string> tags{"p", "img", "a", "strong", "em", "del", "code", "button"};
    for (std::size_t i = 0; i < HOSTILE.size(); ++i) {
        const std::string& text = HOSTILE[i];
        const std::string html = htmls[i].str();
        CHECK(html.find('\0') == std::string::npos);
        for (std::sregex_iterator it(html.begin(), html.end(), tag_re), end; it != end; ++it) {
            const std::string tag = (*it)[1].str();
            const std::string attrs = (*it)[2].str();
            ASSERT_MSG(tags.contains(tag), std::format("({}, {})", text, tag));
            std::set<std::string> names;
            for (std::sregex_iterator n(attrs.begin(), attrs.end(), name_re); n != end; ++n) names.insert((*n)[1].str());
            std::string leftover = std::regex_replace(attrs, name_re, "");
            leftover.erase(0, leftover.find_first_not_of(" \t\r\n\f\v"));
            leftover.erase(leftover.find_last_not_of(" \t\r\n\f\v") + 1);
            const auto allowed = ALLOWED.contains(tag) ? ALLOWED.at(tag) : std::set<std::string>{};
            ASSERT_MSG(std::ranges::includes(allowed, names) && leftover.empty(), std::format("({}, {})", text, html));
        }
        std::string hrefs;
        for (std::sregex_iterator h(html.begin(), html.end(), href_re), end; h != end; ++h) hrefs += (*h)[1].str();
        CHECK(hrefs.find("javascript:") == std::string::npos);
    }
}

KIT_MAIN
