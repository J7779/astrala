// A chat as one standalone HTML file. Port of astrala/sharehtml.py (esc, _href, inline, markdown, _image, _args,
// render_chat). The transcript is untrusted: everything is escaped first (html.escape quote=True) and only a fixed
// set of tags is emitted; href only for http, https and mailto. Regular expressions run on textlib (linear time);
// the two patterns with back-references (code spans, horizontal rules) are hand-written equivalents.
#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <format>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "assets.inc"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/textlib/regex.hpp"
#include "chats_internal.hpp"

namespace astrala::feat_chats {

namespace {

using textlib::Match;
using textlib::Regex;

struct Patterns {
    Regex link, autolink, bold1, bold2, em1, em2, del, placeholder, fence, list, head, tsep, cell_split, quote_prefix,
        tight_p, digit, href_bad, safe_scheme;
};

// Compiled once (fixed patterns written by us; char look-around is what they need, never user patterns).
Result<Patterns> build_patterns() {
#define ASTRALA_RX(var, fl, pat)                                                                        \
    auto var = Regex::compile(pat, textlib::RegexOptions{.flags = static_cast<unsigned>(fl), .allow_char_lookaround = true}); \
    if (!var) return std::unexpected(var.error());
    ASTRALA_RX(link, 0, R"((!?)\[([^\]\n]{0,500})\]\(([^()\s]{1,2000})(?:\s+&quot;[^\n]*?&quot;)?\))")
    ASTRALA_RX(autolink, 0, R"((?<![\w/\"=])(https?://[^\s<>\x00]+[^\s<>\x00.,;:!?)\]']))")
    ASTRALA_RX(bold1, 0, R"(\*\*(?=\S)(.+?)(?<=\S)\*\*)")
    ASTRALA_RX(bold2, 0, R"(__(?=\S)(.+?)(?<=\S)__)")
    ASTRALA_RX(em1, 0, R"((?<![\w*])\*(?=\S)(.+?)(?<=\S)\*(?![\w*]))")
    ASTRALA_RX(em2, 0, R"((?<![\w_])_(?=\S)(.+?)(?<=\S)_(?![\w_]))")
    ASTRALA_RX(del, 0, R"(~~(?=\S)(.+?)(?<=\S)~~)")
    ASTRALA_RX(placeholder, 0, R"(\x00(\d+)\x00)")
    ASTRALA_RX(fence, 0, R"(^ {0,3}(`{3,}|~{3,})\s*([\w+#.-]*))")
    ASTRALA_RX(list, 0, R"(^( *)([-*+]|\d{1,9}[.)])\s+(.*)$)")
    ASTRALA_RX(head, 0, R"(^ {0,3}(#{1,6})\s+(.*?)\s*#*\s*$)")
    ASTRALA_RX(tsep, 0, R"(^\s*\|?\s*:?-{2,}:?\s*(\|\s*:?-{2,}:?\s*)*\|?\s*$)")
    ASTRALA_RX(cell_split, 0, R"((?<!\\)\|)")
    ASTRALA_RX(quote_prefix, 0, R"(^\s*> ?)")
    ASTRALA_RX(tight_p, textlib::kDotAll, R"(^<p>(.*?)</p>)")
    ASTRALA_RX(digit, 0, R"(\d)")
    ASTRALA_RX(href_bad, 0, R"([\x00-\x20\x7f])")
    ASTRALA_RX(safe_scheme, textlib::kIgnoreCase, R"(^(https?:|mailto:))")
#undef ASTRALA_RX
    return Patterns{*link, *autolink, *bold1, *bold2, *em1, *em2, *del, *placeholder, *fence, *list, *head, *tsep,
                    *cell_split, *quote_prefix, *tight_p, *digit, *href_bad, *safe_scheme};
}

const Result<Patterns>& patterns() {
    static const Result<Patterns> p = build_patterns();
    return p;
}

std::string esc(std::string_view s) { return text::html_escape(s); }
std::string esc_json(const Json& v) { return v.is_null() ? std::string() : esc(py_str(v)); }

// html.unescape for text esc() produced (the five entities, with or without the semicolon as html5 allows).
std::string unescape_ours(std::string_view s) {
    static constexpr std::pair<std::string_view, char> kEntities[] = {
        {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&#x27;", '\''},
        {"&amp", '&'}, {"&lt", '<'}, {"&gt", '>'}, {"&quot", '"'}, {"&#x27", '\''}};
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        bool hit = false;
        if (s[i] == '&') {
            for (const auto& [name, ch] : kEntities) {
                if (s.substr(i).starts_with(name)) {
                    out += ch;
                    i += name.size();
                    hit = true;
                    break;
                }
            }
        }
        if (!hit) out += s[i++];
    }
    return out;
}

// sharehtml._href: the escaped URL when it is http(s)/mailto without control characters or spaces.
Result<std::optional<std::string>> href(const Patterns& p, std::string_view raw) {
    const std::string url(py_strip(unescape_ours(raw)));
    auto bad = p.href_bad.contains(url);
    if (!bad) return std::unexpected(bad.error());
    auto safe = p.safe_scheme.contains(url);
    if (!safe) return std::unexpected(safe.error());
    if (*bad || !*safe) return std::optional<std::string>();
    return std::optional<std::string>(esc(url));
}

// re.sub(r"(`+)(.+?)\1", fn, text): the leftmost run of backticks, its longest usable length first, then the
// shortest content (no newline) followed by the same number of backticks.
std::string code_spans(std::string_view t, const std::function<std::string(std::string_view)>& keep) {
    std::string out;
    std::size_t i = 0;
    while (i < t.size()) {
        if (t[i] != '`') {
            out += t[i++];
            continue;
        }
        std::size_t run = 0;
        while (i + run < t.size() && t[i + run] == '`') ++run;
        bool matched = false;
        for (std::size_t k = run; k >= 1 && !matched; --k) {
            const std::size_t c = i + k;
            if (c >= t.size() || t[c] == '\n') continue;
            // content = t[c, e) with e > c, no '\n' inside; then k backticks.
            std::size_t e = c + 1;
            while (e <= t.size()) {
                if (t[e - 1] == '\n') break;
                if (e + k <= t.size() && t.substr(e, k) == std::string(k, '`')) {
                    out += keep(t.substr(c, e - c));
                    i = e + k;
                    matched = true;
                    break;
                }
                ++e;
            }
        }
        if (!matched) out += t[i++];
    }
    return out;
}

// _HR: ^ {0,3}([-*_])( *\1){2,}\s*$
bool is_hr(std::string_view line) {
    std::size_t i = 0;
    while (i < 3 && i < line.size() && line[i] == ' ') ++i;
    if (i >= line.size()) return false;
    const char c = line[i];
    if (c != '-' && c != '*' && c != '_') return false;
    std::string_view rest = line.substr(i + 1);
    const std::size_t last = rest.rfind(c);
    if (last == std::string_view::npos) return false;
    std::size_t n = 0;
    for (std::size_t k = 0; k <= last; ++k) {
        if (rest[k] == c) ++n;
        else if (rest[k] != ' ') return false;
    }
    return n >= 2 && py_strip(rest.substr(last + 1)).empty();
}

std::string_view lstrip_spaces(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size() && s[i] == ' ') ++i;
    return s.substr(i);
}

std::string_view py_lstrip(std::string_view s) {
    const std::string_view stripped = py_strip(s);
    if (stripped.empty()) return stripped;
    return s.substr(static_cast<std::size_t>(stripped.data() - s.data()));
}

// int() of a run of decimal digits (ASCII or other Unicode decimals: a digit's value is its offset in its block of 10).
Result<std::int64_t> digits_value(const Patterns& p, std::string_view digits) {
    std::int64_t n = 0;
    for (std::size_t i = 0; i < digits.size();) {
        auto cp = text::decode_utf8(digits, i);
        const std::size_t len = cp ? cp->length : 1;
        int value = 0;
        if (digits[i] >= '0' && digits[i] <= '9') value = digits[i] - '0';
        else if (cp) {
            // count decimal code points before this one (blocks of ten start at value 0)
            char32_t v = cp->value;
            int back = 0;
            while (v > 0 && back < 100) {
                --v;
                auto hit = p.digit.fullmatch(text::encode_utf8(v));
                if (!hit) return std::unexpected(hit.error());
                if (!*hit) break;
                ++back;
            }
            value = back % 10;
        }
        n = n * 10 + value;
        i += len;
    }
    return n;
}

std::vector<std::string> cells(const Patterns& p, std::string_view line, Status& st) {
    std::string_view l = py_strip(line);
    if (l.starts_with("|")) l.remove_prefix(1);
    if (l.ends_with("|") && !l.ends_with("\\|")) l.remove_suffix(1);
    std::vector<std::string> out;
    auto parts = p.cell_split.split(l);
    if (!parts) {
        st = std::unexpected(parts.error());
        return out;
    }
    for (const auto& c : *parts) out.emplace_back(py_strip(c.value_or("")));
    return out;
}

}   // namespace

Result<std::string> share_inline(std::string_view input) {
    const auto& pr = patterns();
    if (!pr) return std::unexpected(pr.error());
    const Patterns& p = *pr;
    std::vector<std::string> codes;
    auto keep = [&codes](std::string fragment) {
        codes.push_back(std::move(fragment));
        return std::format("{}{}{}", '\0', codes.size() - 1, '\0');
    };
    std::string t;
    t.reserve(input.size());
    for (const char ch : input) {
        if (ch != '\0') t += ch;
    }
    t = code_spans(t, [&](std::string_view body) { return keep("<code>" + esc(py_strip(body)) + "</code>"); });
    std::string s = esc(t);
    Status st;
    auto linked = p.link.sub([&](const Match& m) -> std::string {
        const std::string label(m.group(2).value_or(""));
        if (!m.group(1).value_or("").empty()) return keep("<span class=\"img\">[image: " + label + "]</span>");
        auto h = href(p, m.group(3).value_or(""));
        if (!h) {
            st = std::unexpected(h.error());
            return label;
        }
        return *h ? keep("<a href=\"" + **h + "\" rel=\"noopener noreferrer\">" + label + "</a>") : label;
    }, s);
    if (!linked) return std::unexpected(linked.error());
    if (!st) return std::unexpected(st.error());
    auto autolinked = p.autolink.sub([&](const Match& m) -> std::string {
        const std::string url(m.group(1).value_or(""));
        auto h = href(p, url);
        if (!h) {
            st = std::unexpected(h.error());
            return url;
        }
        return *h ? keep("<a href=\"" + url + "\" rel=\"noopener noreferrer\">" + url + "</a>") : url;
    }, *linked);
    if (!autolinked) return std::unexpected(autolinked.error());
    if (!st) return std::unexpected(st.error());
    s = std::move(*autolinked);
    const std::pair<const Regex*, std::string_view> wraps[] = {
        {&p.bold1, "strong"}, {&p.bold2, "strong"}, {&p.em1, "em"}, {&p.em2, "em"}, {&p.del, "del"}};
    for (const auto& [rx, tag] : wraps) {
        auto r = rx->sub([tag](const Match& m) { return std::format("<{0}>{1}</{0}>", tag, m.group(1).value_or("")); }, s);
        if (!r) return std::unexpected(r.error());
        s = std::move(*r);
    }
    for (int round = 0; round < 3; ++round) {   // links may hold code spans and the other way round
        auto r = p.placeholder.sub([&codes](const Match& m) -> std::string {
            const std::string_view d = m.group(1).value_or("");
            auto n = text::parse_int<std::size_t>(d);
            if (!n || *n >= codes.size()) return std::string(m.group(0).value_or(""));   // Python: IndexError
            return codes[*n];
        }, s);
        if (!r) return std::unexpected(r.error());
        s = std::move(*r);
    }
    return s;
}

Result<std::string> share_markdown(std::string_view src, int depth) {
    const auto& pr = patterns();
    if (!pr) return std::unexpected(pr.error());
    const Patterns& p = *pr;
    const std::string normal = text::replace_all(text::replace_all(src, "\r\n", "\n"), "\r", "\n");
    const std::vector<std::string_view> lines = text::split(normal, '\n');
    std::vector<std::string> out;
    std::vector<std::string_view> para;
    std::size_t i = 0;
    Status st;

    auto flush = [&]() -> Status {
        if (para.empty()) return {};
        std::string html = "<p>";
        for (std::size_t k = 0; k < para.size(); ++k) {
            if (k != 0) html += "<br>\n";
            auto in = share_inline(para[k]);
            if (!in) return std::unexpected(in.error());
            html += *in;
        }
        html += "</p>";
        out.push_back(std::move(html));
        para.clear();
        return {};
    };
    auto rx_match = [&](const Regex& rx, std::string_view s) -> std::optional<Match> {
        auto m = rx.match(s);
        if (!m) {
            st = std::unexpected(m.error());
            return std::nullopt;
        }
        return *m;
    };

    while (i < lines.size()) {
        const std::string_view line = lines[i];
        if (auto m = rx_match(p.fence, line)) {
            if (auto f = flush(); !f) return std::unexpected(f.error());
            const std::string_view fence = m->group(1).value_or("");
            const std::string lang(cp_prefix(m->group(2).value_or(""), 30));
            const std::string closing(fence.size(), fence.front());
            std::vector<std::string_view> body;
            ++i;
            while (i < lines.size() && !py_strip(lines[i]).starts_with(closing)) body.push_back(lines[i++]);
            ++i;
            const std::string cls = lang.empty() ? std::string() : " class=\"lang-" + esc(lang) + "\"";
            const std::string label = lang.empty() ? std::string() : "<div class=\"lang\">" + esc(lang) + "</div>";
            out.push_back("<pre>" + label + "<code" + cls + ">" + esc(text::join(body, "\n")) + "</code></pre>");
            continue;
        }
        if (!st) return std::unexpected(st.error());
        if (py_strip(line).empty()) {
            if (auto f = flush(); !f) return std::unexpected(f.error());
            ++i;
            continue;
        }
        if (auto m = rx_match(p.head, line)) {
            if (auto f = flush(); !f) return std::unexpected(f.error());
            const std::size_t n = std::min<std::size_t>(m->group(1).value_or("").size() + 1, 6);   // the page title is the only h1
            auto in = share_inline(m->group(2).value_or(""));
            if (!in) return std::unexpected(in.error());
            out.push_back(std::format("<h{0}>{1}</h{0}>", n, *in));
            ++i;
            continue;
        }
        if (!st) return std::unexpected(st.error());
        if (is_hr(line)) {
            if (auto f = flush(); !f) return std::unexpected(f.error());
            out.emplace_back("<hr>");
            ++i;
            continue;
        }
        if (py_lstrip(line).starts_with(">")) {
            if (auto f = flush(); !f) return std::unexpected(f.error());
            std::vector<std::string> quoted;
            while (i < lines.size() && py_lstrip(lines[i]).starts_with(">")) {
                auto r = p.quote_prefix.sub("", lines[i], 1);
                if (!r) return std::unexpected(r.error());
                quoted.push_back(std::move(*r));
                ++i;
            }
            const std::string joined = text::join(quoted, "\n");
            std::string inner;
            if (depth < kShareMaxQuoteDepth) {
                auto md = share_markdown(joined, depth + 1);
                if (!md) return std::unexpected(md.error());
                inner = std::move(*md);
            } else {
                inner = esc(joined);
            }
            out.push_back("<blockquote>" + inner + "</blockquote>");
            continue;
        }
        if (line.find('|') != std::string_view::npos && i + 1 < lines.size()) {
            auto sep = p.tsep.match(lines[i + 1]);
            if (!sep) return std::unexpected(sep.error());
            if (*sep) {
                if (auto f = flush(); !f) return std::unexpected(f.error());
                const auto head = cells(p, line, st);
                i += 2;
                std::vector<std::vector<std::string>> rows;
                while (i < lines.size() && lines[i].find('|') != std::string_view::npos && !py_strip(lines[i]).empty())
                    rows.push_back(cells(p, lines[i++], st));
                if (!st) return std::unexpected(st.error());
                std::string t = "<table><thead><tr>";
                for (const auto& c : head) {
                    auto in = share_inline(c);
                    if (!in) return std::unexpected(in.error());
                    t += "<th>" + *in + "</th>";
                }
                t += "</tr></thead><tbody>";
                for (std::size_t r = 0; r < rows.size() && r < kShareMaxTableRows; ++r) {
                    t += "<tr>";
                    for (std::size_t k = 0; k < head.size(); ++k) {
                        auto in = share_inline(k < rows[r].size() ? std::string_view(rows[r][k]) : std::string_view());
                        if (!in) return std::unexpected(in.error());
                        t += "<td>" + *in + "</td>";
                    }
                    t += "</tr>";
                }
                t += "</tbody></table>";
                out.push_back(std::move(t));
                continue;
            }
        }
        auto lm0 = rx_match(p.list, line);
        if (!st) return std::unexpected(st.error());
        if (lm0) {
            const std::string_view marker = lm0->group(2).value_or("");
            const bool bullet = marker.front() == '-' || marker.front() == '*' || marker.front() == '+';
            if (para.empty() || bullet || marker.starts_with("1")) {
                if (auto f = flush(); !f) return std::unexpected(f.error());
                const std::size_t indent = lm0->group(1).value_or("").size();
                const bool ordered = !bullet;
                std::vector<std::vector<std::string>> items;
                bool prev_blank = false;
                while (i < lines.size()) {
                    const std::string_view cur = lines[i];
                    auto lm = rx_match(p.list, cur);
                    if (!st) return std::unexpected(st.error());
                    const std::size_t lead = cur.size() - lstrip_spaces(cur).size();
                    const auto is_ordered = [](const Match& m) {
                        const char f = m.group(2).value_or("-").front();
                        return f != '-' && f != '*' && f != '+';
                    };
                    if (lm && lead <= indent + 1 && is_ordered(*lm) == ordered) {
                        items.push_back({std::string(lm->group(3).value_or(""))});
                    } else if (py_strip(cur).empty()) {
                        const std::string_view nxt = i + 1 < lines.size() ? lines[i + 1] : std::string_view();
                        auto nm = rx_match(p.list, nxt);
                        if (!st) return std::unexpected(st.error());
                        const std::size_t nlead = nxt.size() - lstrip_spaces(nxt).size();
                        const bool cont = !py_strip(nxt).empty() &&
                                          (nlead >= indent + 2 || (nm && nm->group(1).value_or("").size() == indent && is_ordered(*nm) == ordered));
                        if (!cont) break;
                        items.back().emplace_back();
                    } else {
                        bool other_block = false;
                        if (!lm && !prev_blank) {
                            auto f = rx_match(p.fence, cur);
                            auto h = rx_match(p.head, cur);
                            if (!st) return std::unexpected(st.error());
                            other_block = f.has_value() || h.has_value();
                        }
                        if (lead >= indent + 2 || (!lm && !prev_blank && !other_block)) {
                            items.back().emplace_back(cur.substr(std::min(indent + 2, lead)));
                        } else {
                            break;
                        }
                    }
                    prev_blank = py_strip(cur).empty();
                    ++i;
                }
                std::string start;
                if (ordered) {
                    std::string_view digits = marker;
                    digits.remove_suffix(1);   // the '.' or ')'
                    auto n = digits_value(p, digits);
                    if (!n) return std::unexpected(n.error());
                    if (*n != 1) start = std::format(" start=\"{}\"", *n);
                }
                std::string lis;
                for (const auto& it : items) {
                    const std::string body = text::join(it, "\n");
                    const std::string_view stripped = py_strip(body);
                    std::string inner;
                    if (depth < kShareMaxQuoteDepth && stripped.find('\n') != std::string_view::npos) {
                        auto md = share_markdown(body, depth + 1);
                        if (!md) return std::unexpected(md.error());
                        inner = std::move(*md);
                    } else {
                        auto in = share_inline(stripped);
                        if (!in) return std::unexpected(in.error());
                        inner = std::move(*in);
                    }
                    const bool tight = std::ranges::find(it, std::string()) == it.end();
                    if (inner.starts_with("<p>") && tight) {
                        auto r = p.tight_p.sub("\\1", inner, 1);
                        if (!r) return std::unexpected(r.error());
                        inner = std::move(*r);
                    }
                    lis += "<li>" + inner + "</li>";
                }
                const std::string_view tag = ordered ? "ol" : "ul";
                out.push_back(std::format("<{0}{1}>{2}</{0}>", tag, start, lis));
                continue;
            }
        }
        para.push_back(py_strip(line));
        ++i;
    }
    if (auto f = flush(); !f) return std::unexpected(f.error());
    return text::join(out, "\n");
}

namespace {

// sharehtml._image: a small image inside the uploads folder as a data: URL, else "".
std::string image_html(const std::string& path, const std::filesystem::path& uploads) {
    if (uploads.empty()) return {};
    std::error_code ec;
    const auto root = std::filesystem::canonical(uploads, ec);
    if (ec) return {};
    const auto p = std::filesystem::canonical(std::filesystem::path(path), ec);   // resolves symlinks (Path.resolve)
    if (ec || p == root || !fs::is_within(root, p)) return {};
    auto raw = fs::read_file(p, kShareMaxImage);
    if (!raw) return {};
    const std::string_view b = *raw;
    std::string_view kind;
    if (b.starts_with("\x89PNG\r\n\x1a\n")) kind = "png";
    else if (b.starts_with("\xff\xd8\xff")) kind = "jpeg";
    else if (b.starts_with("GIF87a") || b.starts_with("GIF89a")) kind = "gif";
    else if (b.starts_with("RIFF") && b.size() >= 12 && b.substr(8, 4) == "WEBP") kind = "webp";
    if (kind.empty()) return {};
    return std::format("<img class=\"att\" alt=\"attached image\" src=\"data:image/{};base64,{}\">", kind, encoding::base64_encode(b));
}

// sharehtml._args.
std::string args_text(const Json& a) {
    if (a.is_string()) {
        auto parsed = Json::parse(a.str());
        if (!parsed) return a.str();
        return dumps_indent(*parsed, 2);
    }
    return dumps_indent(a, 2);
}

std::string content_text(const Json& content) {
    if (content.is_string()) return content.str();
    std::string out;
    if (content.is_array()) {
        bool first = true;
        for (const Json& part : content.items()) {
            if (!part.is_object()) continue;
            if (!first) out += '\n';
            first = false;
            const Json* t = part.find("text");
            out += t == nullptr ? std::string() : py_str(*t);
        }
    }
    return out;
}

using ToolMap = std::map<std::string, const Json*>;

ToolMap tool_results(const Json& msgs) {
    ToolMap out;
    for (const Json& m : msgs.items()) {
        if (m["role"].string_or("") == "tool") out[dumps(m["tool_call_id"])] = &m;   // later ones win, as a dict
    }
    return out;
}

struct Renderer {
    bool reasoning, tools;
    const std::filesystem::path& uploads;
    std::string_view agent;
    ToolMap results;
    std::vector<std::string> body;

    Status render(const Json& msgs, int depth) {
        const ToolMap local = tool_results(msgs);
        for (const Json& m : msgs.items()) {
            if (!m.is_object()) continue;
            const std::string_view role = m["role"].string_or("");
            const std::string content = content_text(m["content"]);
            if (role == "user") {
                std::string imgs;
                std::size_t n = 0;
                for (const Json& p : m["images"].items()) {
                    if (n++ >= 8) break;
                    if (p.is_string()) imgs += image_html(p.str(), uploads);
                }
                auto md = share_markdown(content);
                if (!md) return std::unexpected(md.error());
                body.push_back("<section class=\"msg user\"><div class=\"role\">You</div>" + *md + imgs + "</section>");
            } else if (role == "summary") {
                auto md = share_markdown(content);
                if (!md) return std::unexpected(md.error());
                body.push_back("<details class=\"msg\"><summary>Summary of the earlier conversation</summary>" + *md + "</details>");
            } else if (role == "notice") {
                body.push_back("<p class=\"msg notice\">" + esc(content) + "</p>");
            } else if (role == "assistant") {
                std::vector<std::string> parts;
                if (reasoning && truthy(m, "reasoning_content")) {
                    auto md = share_markdown(py_str(m["reasoning_content"]));
                    if (!md) return std::unexpected(md.error());
                    parts.push_back("<details><summary>Reasoning</summary>" + *md + "</details>");
                }
                if (!content.empty()) {
                    auto md = share_markdown(content);
                    if (!md) return std::unexpected(md.error());
                    parts.push_back(std::move(*md));
                }
                if (tools) {
                    for (const Json& c : m["tool_calls"].items()) {
                        if (!c.is_object()) continue;
                        const std::string key = dumps(c["id"]);
                        const Json* res = nullptr;
                        if (auto it = local.find(key); it != local.end()) res = it->second;
                        else if (auto it2 = results.find(key); it2 != results.end()) res = it2->second;
                        std::string inner = "<pre><code>" + esc(args_text(c["arguments"])) + "</code></pre>";
                        if (res != nullptr) {
                            const std::string err = truthy(*res, "is_error") ? " (error)" : "";
                            const std::string rc = truthy(*res, "content") ? py_str((*res)["content"]) : std::string();
                            inner += "<div class=\"role\">Result" + err + "</div><pre><code>" +
                                     esc(cp_prefix(rc, kShareMaxResultChars)) + "</code></pre>";
                        }
                        std::string sub;
                        if (truthy(c, "sub") && depth < kShareMaxSubDepth) {
                            const std::size_t mark = body.size();
                            if (auto st = render(c["sub"], depth + 1); !st) return st;
                            for (std::size_t k = mark; k < body.size(); ++k) sub += body[k];
                            body.resize(mark);
                        }
                        parts.push_back("<details><summary>Tool call: " + esc_json(c["name"]) + "</summary>" + inner + sub + "</details>");
                    }
                }
                const Json& s = m["stats"];
                if (s.is_object() && truthy(s, "output_tokens")) {
                    std::string bits = esc(py_str(s["output_tokens"])) + " tokens";
                    if (truthy(s, "tps")) bits += " · " + esc(py_str(s["tps"])) + " tok/s";
                    parts.push_back("<div class=\"stats\">" + bits + "</div>");
                }
                if (!parts.empty()) {
                    const Json& model = m["model"];
                    const std::string label = model.truthy() ? esc(py_str(model)) : esc(agent.empty() ? "Assistant" : agent);
                    std::string joined;
                    for (const auto& x : parts) joined += x;
                    body.push_back("<section class=\"msg assistant\"><div class=\"role\">" + label + "</div>" + joined + "</section>");
                }
            }
        }
        return {};
    }
};

}   // namespace

Result<std::string> render_chat(const Json& chat, bool reasoning, bool tools, const std::filesystem::path& uploads,
                                std::string_view app_name, double today) {
    const Json& t = chat["title"];
    std::string title(py_strip(t.truthy() ? py_str(t) : std::string("Chat")));
    if (title.empty()) title = "Chat";
    const Json zero(0);
    const Json& stamp = get_or(chat, "updated", get_or(chat, "created", zero));
    const std::string when = local_stamp(stamp.double_or(0.0));
    const std::string model = chat["model"].truthy() ? py_str(chat["model"]) : std::string("unknown model");
    const std::string agent = chat["agent_name"].truthy() ? py_str(chat["agent_name"]) : std::string();
    const Json& messages = chat["messages"];
    Renderer r{reasoning, tools, uploads, agent, tool_results(messages), {}};
    if (auto st = r.render(messages, 0); !st) return std::unexpected(st.error());
    std::string meta;
    for (const std::string* x : {&agent, &model, &when}) {
        if (x->empty()) continue;
        if (!meta.empty()) meta += " · ";
        meta += esc(*x);
    }
    std::string page = "<!doctype html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">";
    page += std::format("<meta http-equiv=\"Content-Security-Policy\" content=\"{}\">", assets::kShareMetaCsp);
    page += "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">";
    page += "<meta name=\"referrer\" content=\"no-referrer\">";
    page += std::format("<title>{}</title><style>{}</style></head><body><main>", esc(title), assets::kShareCss);
    page += std::format("<header class=\"top\"><h1>{}</h1><div class=\"meta\">{}</div></header>", esc(title), meta);
    page += text::join(r.body, "\n");
    page += std::format("<footer>Shared from {} on {}</footer></main></body></html>\n", esc(app_name), esc(local_stamp(today, false)));
    return page;
}

}   // namespace astrala::feat_chats
