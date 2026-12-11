// Astrala's metasearch (see websearch.hpp). New in the C++ core (2026-12-10); the Python app searched DuckDuckGo only
// (through the ddgs package).
#include "astrala/feat_agent/websearch.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <format>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <utility>

#include "astrala/base/encoding.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/text.hpp"
#include "astrala/docs/xml.hpp"

namespace astrala::feat_agent::websearch {

namespace {

// ------------------------------------------------------------------------------------------------ an HTML tree
// The libxml2 events of docs::parse_html as a small tree (no recursion anywhere: every walk keeps its own stack).
struct Node {
    std::string tag;                       // empty: a text node
    std::vector<docs::XmlAttr> attrs;
    std::string text;
    std::vector<std::size_t> kids;
    std::size_t parent = 0;
};

constexpr std::array<std::string_view, 14> kVoid{"area", "base", "br", "col", "embed", "hr", "img",
                                                  "input", "link", "meta", "param", "source", "track", "wbr"};

class TreeBuilder final : public docs::HtmlHandler {
public:
    std::vector<Node> nodes{Node{"#root", {}, {}, {}, 0}};
    void start(std::string_view tag, std::span<const docs::XmlAttr> attrs) override {
        const std::size_t id = nodes.size();
        nodes.push_back(Node{std::string(tag), {attrs.begin(), attrs.end()}, {}, {}, stack_.back()});
        nodes[stack_.back()].kids.push_back(id);
        if (std::ranges::find(kVoid, tag) == kVoid.end()) stack_.push_back(id);
    }
    void end(std::string_view tag) override {
        for (std::size_t i = stack_.size(); i > 1; --i) {
            if (nodes[stack_[i - 1]].tag == tag) {
                stack_.resize(i - 1);
                return;
            }
        }
    }
    void text(std::string_view data) override {
        const std::size_t id = nodes.size();
        nodes.push_back(Node{{}, {}, std::string(data), {}, stack_.back()});
        nodes[stack_.back()].kids.push_back(id);
    }

private:
    std::vector<std::size_t> stack_{0};
};

struct Tree {
    std::vector<Node> nodes;

    std::string_view attr(std::size_t n, std::string_view name) const {
        for (const auto& a : nodes[n].attrs)
            if (a.name == name) return a.value;
        return {};
    }
    bool has_class(std::size_t n, std::string_view cls) const {
        for (auto w : text::split(attr(n, "class"), " "))
            if (w == cls) return true;
        return false;
    }
    bool class_starts(std::size_t n, std::string_view prefix) const {
        for (auto w : text::split(attr(n, "class"), " "))
            if (w.starts_with(prefix)) return true;
        return false;
    }
    template <class Pred>
    std::vector<std::size_t> find_all(std::size_t from, Pred pred) const {
        std::vector<std::size_t> out, stack(nodes[from].kids.rbegin(), nodes[from].kids.rend());
        while (!stack.empty()) {
            const std::size_t n = stack.back();
            stack.pop_back();
            if (!nodes[n].tag.empty() && pred(n)) out.push_back(n);
            for (auto it = nodes[n].kids.rbegin(); it != nodes[n].kids.rend(); ++it) stack.push_back(*it);
        }
        return out;
    }
    template <class Pred>
    std::optional<std::size_t> first(std::size_t from, Pred pred) const {
        auto all = find_all(from, pred);
        if (all.empty()) return std::nullopt;
        return all.front();
    }
    template <class Pred>
    bool has_ancestor(std::size_t n, Pred pred) const {
        while (n != 0) {
            n = nodes[n].parent;
            if (n != 0 && pred(n)) return true;
        }
        return false;
    }
    // The text inside n, whitespace collapsed; scripts and styles left out.
    std::string text_of(std::size_t from) const {
        std::string raw;
        std::vector<std::size_t> stack{from};
        while (!stack.empty()) {
            const std::size_t n = stack.back();
            stack.pop_back();
            const Node& node = nodes[n];
            if (node.tag.empty()) {
                raw += node.text;
                continue;
            }
            if (node.tag == "script" || node.tag == "style") continue;
            for (auto it = node.kids.rbegin(); it != node.kids.rend(); ++it) stack.push_back(*it);
        }
        return collapse(raw);
    }

    static std::string collapse(std::string_view s) {
        std::string out;
        bool space = false;
        for (char c : s) {
            if (c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
                space = true;
                continue;
            }
            if (space && !out.empty()) out.push_back(' ');
            space = false;
            out.push_back(c);
        }
        return out;
    }
};

std::optional<Tree> parse_tree(std::string_view html) {
    TreeBuilder b;
    docs::HtmlLimits lim;
    lim.max_input_bytes = 8u << 20;
    lim.max_nodes = 400'000;
    if (!docs::parse_html(text::repair_utf8(html), b, lim)) return std::nullopt;
    return Tree{std::move(b.nodes)};
}

// Text of an HTML fragment (snippets with <b>/<strong>/<span class="searchmatch">, entities).
std::string fragment_text(std::string_view html) {
    if (html.find('<') == std::string_view::npos && html.find('&') == std::string_view::npos) return Tree::collapse(html);
    auto t = parse_tree(std::string("<div>") + std::string(html) + "</div>");
    return t ? t->text_of(0) : Tree::collapse(html);
}

std::string clip_chars(std::string s, std::size_t limit) {
    std::size_t n = 0, i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        const std::size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4;
        if (n == limit) {
            s.resize(i);
            s += "…";
            return s;
        }
        i += len;
        ++n;
    }
    return s;
}

bool http_url(std::string_view u) { return u.starts_with("https://") || u.starts_with("http://"); }

// SearXNG's tracker_url_remover: tracking parameters are dropped from every result link.
bool tracking_param(std::string_view name) {
    if (name.starts_with("utm_") || name.starts_with("_hs") || name.starts_with("mc_") || name.starts_with("pk_")) return true;
    for (std::string_view t : {"fbclid", "gclid", "gclsrc", "dclid", "msclkid", "yclid", "igshid", "mkt_tok", "oly_anon_id",
                               "oly_enc_id", "vero_id", "wickedid", "_openstat", "ref_src", "ref_url", "si", "srsltid"})
        if (name == t) return true;
    return false;
}

std::string strip_trackers(std::string url) {
    const auto q = url.find('?');
    if (q == std::string::npos) return url;
    const auto h = url.find('#', q);
    const std::string frag = h == std::string::npos ? std::string() : url.substr(h);
    const std::string query = url.substr(q + 1, (h == std::string::npos ? url.size() : h) - q - 1);
    std::string kept;
    for (auto part : text::split(query, "&")) {
        const auto name = part.substr(0, part.find('='));
        if (part.empty() || tracking_param(name)) continue;
        if (!kept.empty()) kept += '&';
        kept += part;
    }
    return url.substr(0, q) + (kept.empty() ? "" : "?" + kept) + frag;
}

void add_hit(std::vector<Hit>& out, std::string title, std::string url, std::string snippet) {
    if (out.size() >= kMaxHitsPerEngine || !http_url(url)) return;
    url = strip_trackers(std::move(url));
    if (title.empty()) title = url;
    out.push_back(Hit{clip_chars(std::move(title), 200), std::move(url), clip_chars(std::move(snippet), kMaxSnippetChars), {}, 0});
}

// The value of query parameter `name` in a URL (percent-decoded), or "".
std::string query_param(std::string_view url, std::string_view name) {
    const auto q = url.find('?');
    if (q == std::string_view::npos) return {};
    for (auto part : text::split(url.substr(q + 1), "&")) {
        const auto eq = part.find('=');
        if (eq != std::string_view::npos && part.substr(0, eq) == name) return encoding::percent_decode_text(part.substr(eq + 1));
    }
    return {};
}

// ------------------------------------------------------------------------------------------------ Brave's data
// The results of a Brave page live in a JavaScript object literal (unquoted keys, "..." strings with \uXXXX escapes,
// void 0). This reader turns one such value into Json; anything else ends the read (nullopt).
class JsReader {
public:
    explicit JsReader(std::string_view s, std::size_t pos) : s_(s), i_(pos) {}
    std::optional<Json> value(int depth = 0) {
        if (depth > 48 || ++steps_ > 2'000'000) return std::nullopt;
        ws();
        if (i_ >= s_.size()) return std::nullopt;
        const char c = s_[i_];
        if (c == '{') return object(depth);
        if (c == '[') return array(depth);
        if (c == '"' || c == '\'') {
            auto st = string();
            if (!st) return std::nullopt;
            return Json(std::move(*st));
        }
        if (s_.substr(i_).starts_with("void 0")) {
            i_ += 6;
            return Json();
        }
        // numbers, true, false, null, identifiers: read as a bare word
        const std::size_t b = i_;
        while (i_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[i_])) || s_[i_] == '.' || s_[i_] == '-' ||
                                  s_[i_] == '+' || s_[i_] == '_' || s_[i_] == '$'))
            ++i_;
        if (i_ == b) return std::nullopt;
        const std::string_view w = s_.substr(b, i_ - b);
        if (w == "true") return Json(true);
        if (w == "false") return Json(false);
        if (auto n = text::parse_int<std::int64_t>(w)) return Json(*n);
        return Json();   // a float, null or a reference: kept as null
    }

private:
    void ws() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\n' || s_[i_] == '\t' || s_[i_] == '\r')) ++i_;
    }
    std::optional<std::string> string() {
        const char q = s_[i_++];
        std::string out;
        while (i_ < s_.size()) {
            const char c = s_[i_++];
            if (c == q) return out;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (i_ >= s_.size()) return std::nullopt;
            const char e = s_[i_++];
            switch (e) {
            case 'n': out.push_back('\n'); break;
            case 't': out.push_back('\t'); break;
            case 'r': break;
            case 'u': {
                if (i_ + 4 > s_.size()) return std::nullopt;
                unsigned cp = 0;
                for (int k = 0; k < 4; ++k) {
                    const char h = s_[i_++];
                    cp = cp * 16 + static_cast<unsigned>(h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 :
                                                          h >= 'A' && h <= 'F' ? h - 'A' + 10 : 0);
                }
                if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;   // surrogate halves: not worth pairing for snippets
                if (cp < 0x80) out.push_back(static_cast<char>(cp));
                else if (cp < 0x800) {
                    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else {
                    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
                break;
            }
            default: out.push_back(e); break;
            }
        }
        return std::nullopt;
    }
    std::optional<Json> object(int depth) {
        ++i_;
        Json o = Json::object();
        for (;;) {
            ws();
            if (i_ >= s_.size()) return std::nullopt;
            if (s_[i_] == '}') {
                ++i_;
                return o;
            }
            std::string key;
            if (s_[i_] == '"' || s_[i_] == '\'') {
                auto k = string();
                if (!k) return std::nullopt;
                key = std::move(*k);
            } else {
                const std::size_t b = i_;
                while (i_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[i_])) || s_[i_] == '_' || s_[i_] == '$')) ++i_;
                if (i_ == b) return std::nullopt;
                key = std::string(s_.substr(b, i_ - b));
            }
            ws();
            if (i_ >= s_.size() || s_[i_] != ':') return std::nullopt;
            ++i_;
            auto v = value(depth + 1);
            if (!v) return std::nullopt;
            o.set(key, std::move(*v));
            ws();
            if (i_ < s_.size() && s_[i_] == ',') ++i_;
        }
    }
    std::optional<Json> array(int depth) {
        ++i_;
        Json a = Json::array();
        for (;;) {
            ws();
            if (i_ >= s_.size()) return std::nullopt;
            if (s_[i_] == ']') {
                ++i_;
                return a;
            }
            auto v = value(depth + 1);
            if (!v) return std::nullopt;
            a.push_back(std::move(*v));
            ws();
            if (i_ < s_.size() && s_[i_] == ',') ++i_;
        }
    }

    std::string_view s_;
    std::size_t i_;
    std::size_t steps_ = 0;
};

// ------------------------------------------------------------------------------------------------ suspensions
std::mutex g_mu;
std::unordered_map<std::string, std::chrono::steady_clock::time_point> g_suspended;

bool suspended_now(const std::string& engine) {
    std::lock_guard lock(g_mu);
    auto it = g_suspended.find(engine);
    if (it == g_suspended.end()) return false;
    if (std::chrono::steady_clock::now() >= it->second) {
        g_suspended.erase(it);
        return false;
    }
    return true;
}

void suspend(const std::string& engine, std::chrono::seconds for_how_long) {
    std::lock_guard lock(g_mu);
    g_suspended[engine] = std::chrono::steady_clock::now() + for_how_long;
}

// ------------------------------------------------------------------------------------------------ the engines
struct Engine {
    std::string_view name;
    std::string_view endpoint;   // default address
    double weight;
    netclient::Request (*request)(std::string_view endpoint, std::string_view query);
    std::vector<Hit> (*parse)(std::string_view body);
};

netclient::Request get(std::string url) {
    netclient::Request r;
    r.url = std::move(url);
    r.headers = {{"Accept", "text/html,application/json;q=0.9"}, {"Accept-Language", "en-US,en;q=0.8"}};
    return r;
}

std::string with_query(std::string_view endpoint, const encoding::Pairs& pairs) {
    return std::string(endpoint) + (endpoint.find('?') == std::string_view::npos ? "?" : "&") + encoding::build_query(pairs);
}

const std::vector<Engine>& engines() {
    static const std::vector<Engine> all{
        {"duckduckgo", "https://html.duckduckgo.com/html/", 1.0,
         [](std::string_view ep, std::string_view q) {
             netclient::Request r = get(std::string(ep));
             r.method = "POST";
             r.headers.push_back({"Content-Type", "application/x-www-form-urlencoded"});
             r.body = encoding::build_query({{"q", std::string(q)}});
             return r;
         },
         &parse_duckduckgo},
        {"bing", "https://www.bing.com/search", 1.0,
         [](std::string_view ep, std::string_view q) { return get(with_query(ep, {{"q", std::string(q)}, {"setlang", "en"}})); },
         &parse_bing},
        {"brave", "https://search.brave.com/search", 1.0,
         [](std::string_view ep, std::string_view q) { return get(with_query(ep, {{"q", std::string(q)}, {"source", "web"}})); },
         &parse_brave},
        {"mwmbl", "https://api.mwmbl.org/search", 0.7,
         [](std::string_view ep, std::string_view q) { return get(with_query(ep, {{"s", std::string(q)}})); },
         &parse_mwmbl},
        {"wikipedia", "https://en.wikipedia.org/w/api.php", 0.8,
         [](std::string_view ep, std::string_view q) {
             return get(with_query(ep, {{"action", "query"}, {"list", "search"}, {"srsearch", std::string(q)},
                                        {"format", "json"}, {"srlimit", "5"}, {"utf8", "1"}}));
         },
         &parse_wikipedia},
        {"google", "https://www.google.com/search", 1.0,
         [](std::string_view ep, std::string_view q) {
             return get(with_query(ep, {{"q", std::string(q)}, {"hl", "en"}, {"ie", "utf8"}, {"oe", "utf8"}, {"filter", "0"}}));
         },
         &parse_google},
        {"startpage", "https://www.startpage.com/sp/search", 1.0,
         [](std::string_view ep, std::string_view q) { return get(with_query(ep, {{"query", std::string(q)}, {"cat", "web"}})); },
         &parse_startpage},
        {"mojeek", "https://www.mojeek.com/search", 1.0,
         [](std::string_view ep, std::string_view q) { return get(with_query(ep, {{"q", std::string(q)}})); },
         &parse_mojeek},
        {"qwant", "https://api.qwant.com/v3/search/web", 1.0,
         [](std::string_view ep, std::string_view q) {
             return get(with_query(ep, {{"q", std::string(q)}, {"count", "10"}, {"offset", "0"}, {"locale", "en_US"},
                                        {"device", "desktop"}, {"safesearch", "1"}}));
         },
         &parse_qwant},
        {"yahoo", "https://search.yahoo.com/search", 1.0,
         [](std::string_view ep, std::string_view q) { return get(with_query(ep, {{"p", std::string(q)}})); },
         &parse_yahoo},
    };
    return all;
}

}   // namespace

// ------------------------------------------------------------------------------------------------ parsers

std::vector<Hit> parse_duckduckgo(std::string_view html) {
    std::vector<Hit> out;
    auto t = parse_tree(html);
    if (!t) return out;
    for (auto a : t->find_all(0, [&](std::size_t n) { return t->nodes[n].tag == "a" && t->has_class(n, "result__a"); })) {
        // Ads carry result--ad on their container.
        if (t->has_ancestor(a, [&](std::size_t n) { return t->has_class(n, "result--ad"); })) continue;
        std::string href(t->attr(a, "href"));
        if (auto u = query_param(href, "uddg"); !u.empty()) href = u;
        if (href.starts_with("//")) href = "https:" + href;
        std::string snippet;
        std::size_t box = a;
        while (box != 0 && !t->has_class(box, "result")) box = t->nodes[box].parent;
        if (box != 0)
            if (auto s = t->first(box, [&](std::size_t n) { return t->has_class(n, "result__snippet"); })) snippet = t->text_of(*s);
        add_hit(out, t->text_of(a), std::move(href), std::move(snippet));
    }
    return out;
}

std::vector<Hit> parse_bing(std::string_view html) {
    std::vector<Hit> out;
    auto t = parse_tree(html);
    if (!t) return out;
    for (auto li : t->find_all(0, [&](std::size_t n) { return t->nodes[n].tag == "li" && t->has_class(n, "b_algo"); })) {
        auto h2 = t->first(li, [&](std::size_t n) { return t->nodes[n].tag == "h2"; });
        if (!h2) continue;
        auto a = t->first(*h2, [&](std::size_t n) { return t->nodes[n].tag == "a"; });
        if (!a) continue;
        std::string href(t->attr(*a, "href"));
        // Bing's click-through links: /ck/a?...&u=a1<base64url of the target>
        if (href.find("bing.com/ck/a") != std::string::npos || href.starts_with("/ck/a")) {
            const std::string u = query_param(href, "u");
            if (!u.starts_with("a1")) continue;
            auto dec = encoding::base64url_decode(std::string_view(u).substr(2), encoding::Padding::optional);
            if (!dec) continue;
            href = *dec;
        }
        std::string snippet;
        auto p = t->first(li, [&](std::size_t n) { return t->nodes[n].tag == "p" && t->class_starts(n, "b_lineclamp"); });
        if (!p) p = t->first(li, [&](std::size_t n) { return t->nodes[n].tag == "p"; });
        if (p) snippet = t->text_of(*p);
        add_hit(out, t->text_of(*a), std::move(href), std::move(snippet));
    }
    return out;
}

std::vector<Hit> parse_brave(std::string_view html) {
    std::vector<Hit> out;
    // The web results: `web:{type:"search",results:[{title:"...",url:"...",...,description:"..."},...]`
    std::size_t at = html.find("web:{type:\"search\"");
    if (at == std::string_view::npos) return out;
    at = html.find("results:[", at);   // other fields (choice:void 0, ...) may come first
    if (at == std::string_view::npos || at - html.find("web:{type:\"search\"") > 2000) return out;
    at = html.find('[', at);
    JsReader r(html, at);
    auto arr = r.value();
    if (!arr || !arr->is_array()) return out;
    for (const auto& item : arr->items()) {
        const std::string url = item["url"].str();
        // Brave's own /go/ redirect links: the real address is not on the page, and following them would tell Brave
        // which result was opened, so they are left out (anonymity).
        if (url.starts_with("/")) continue;
        add_hit(out, fragment_text(item["title"].str()), url, fragment_text(item["description"].str()));
    }
    return out;
}

std::vector<Hit> parse_mwmbl(std::string_view json) {
    std::vector<Hit> out;
    auto j = Json::parse(json);
    if (!j || !j->is_array()) return out;
    const auto joined = [](const Json& parts) {
        if (parts.is_string()) return parts.str();
        std::string s;
        for (const auto& p : parts.items()) s += p["value"].str();
        return s;
    };
    for (const auto& item : j->items()) add_hit(out, Tree::collapse(joined(item["title"])), item["url"].str(), Tree::collapse(joined(item["extract"])));
    return out;
}

std::vector<Hit> parse_wikipedia(std::string_view json) {
    std::vector<Hit> out;
    auto j = Json::parse(json);
    if (!j || !j->is_object()) return out;
    for (const auto& item : (*j)["query"]["search"].items()) {
        const std::string title = item["title"].str();
        if (title.empty()) continue;
        std::string path = title;
        std::ranges::replace(path, ' ', '_');
        add_hit(out, title, "https://en.wikipedia.org/wiki/" + encoding::percent_encode(path, "/:()_,'"), fragment_text(item["snippet"].str()));
    }
    return out;
}

// SearXNG google.py: result containers div[@jscontroller="SC7lYd"] (also the older div.g), title a/h3, URL the <a>
// around the h3 (the basic page wraps it as /url?q=<url>), text div[@data-sncf*="1"].
std::vector<Hit> parse_google(std::string_view html) {
    std::vector<Hit> out;
    auto t = parse_tree(html);
    if (!t) return out;
    for (auto h3 : t->find_all(0, [&](std::size_t n) { return t->nodes[n].tag == "h3"; })) {
        std::size_t a = t->nodes[h3].parent;
        while (a != 0 && t->nodes[a].tag != "a") a = t->nodes[a].parent;
        if (a == 0) continue;
        std::string href(t->attr(a, "href"));
        if (href.starts_with("/url?")) href = query_param(href, "q").empty() ? query_param(href, "url") : query_param(href, "q");
        std::size_t box = a;
        while (box != 0 && t->attr(box, "jscontroller") != "SC7lYd" && !t->has_class(box, "g")) box = t->nodes[box].parent;
        std::string snippet;
        if (box != 0)
            if (auto s = t->first(box, [&](std::size_t n) { return t->attr(n, "data-sncf").find('1') != std::string_view::npos; }))
                snippet = t->text_of(*s);
        add_hit(out, t->text_of(h3), std::move(href), std::move(snippet));
    }
    return out;
}

// SearXNG startpage.py (HTML results): div.w-gl__result / div.result, title a.w-gl__result-title / a.result-title,
// text p.w-gl__description / p.description.
std::vector<Hit> parse_startpage(std::string_view html) {
    std::vector<Hit> out;
    auto t = parse_tree(html);
    if (!t) return out;
    for (auto box : t->find_all(0, [&](std::size_t n) {
             return t->nodes[n].tag == "div" && (t->has_class(n, "w-gl__result") || t->has_class(n, "result"));
         })) {
        auto a = t->first(box, [&](std::size_t n) {
            return t->nodes[n].tag == "a" && (t->has_class(n, "w-gl__result-title") || t->has_class(n, "result-title"));
        });
        if (!a) continue;
        std::string snippet;
        if (auto p = t->first(box, [&](std::size_t n) { return t->has_class(n, "w-gl__description") || t->has_class(n, "description"); }))
            snippet = t->text_of(*p);
        add_hit(out, t->text_of(*a), std::string(t->attr(*a, "href")), std::move(snippet));
    }
    return out;
}

// SearXNG mojeek.py: ul.results-standard > li > a.ob (URL), the li's h2 > a (title) and p.s (text).
std::vector<Hit> parse_mojeek(std::string_view html) {
    std::vector<Hit> out;
    auto t = parse_tree(html);
    if (!t) return out;
    for (auto ul : t->find_all(0, [&](std::size_t n) { return t->nodes[n].tag == "ul" && t->has_class(n, "results-standard"); })) {
        for (auto li : t->nodes[ul].kids) {
            if (t->nodes[li].tag != "li") continue;
            auto a = t->first(li, [&](std::size_t n) { return t->nodes[n].tag == "a" && t->has_class(n, "ob"); });
            if (!a) continue;
            std::string title;
            if (auto h2 = t->first(li, [&](std::size_t n) { return t->nodes[n].tag == "h2"; })) title = t->text_of(*h2);
            std::string snippet;
            if (auto p = t->first(li, [&](std::size_t n) { return t->nodes[n].tag == "p" && t->has_class(n, "s"); })) snippet = t->text_of(*p);
            add_hit(out, std::move(title), std::string(t->attr(*a, "href")), std::move(snippet));
        }
    }
    return out;
}

// SearXNG qwant.py (API): data.result.items.mainline[type=web].items[] {title, url, desc}.
std::vector<Hit> parse_qwant(std::string_view json) {
    std::vector<Hit> out;
    auto j = Json::parse(json);
    if (!j || !j->is_object() || (*j)["status"].str() != "success") return out;
    for (const auto& row : (*j)["data"]["result"]["items"]["mainline"].items()) {
        if (row["type"].str() != "web") continue;
        for (const auto& item : row["items"].items())
            add_hit(out, Tree::collapse(item["title"].str()), item["url"].str(), Tree::collapse(item["desc"].str()));
    }
    return out;
}

// SearXNG yahoo.py: div.algo-sr, title and URL from its h3 > a (the URL wrapped as .../RU=<encoded url>/RK=...),
// text div.compText.
std::vector<Hit> parse_yahoo(std::string_view html) {
    std::vector<Hit> out;
    auto t = parse_tree(html);
    if (!t) return out;
    for (auto box : t->find_all(0, [&](std::size_t n) { return t->nodes[n].tag == "div" && t->class_starts(n, "algo-sr"); })) {
        auto h3 = t->first(box, [&](std::size_t n) { return t->nodes[n].tag == "h3"; });
        if (!h3) continue;
        auto a = t->first(*h3, [&](std::size_t n) { return t->nodes[n].tag == "a"; });
        if (!a) continue;
        std::string href(t->attr(*a, "href"));
        if (const auto ru = href.find("/RU="); ru != std::string::npos) {
            std::string_view rest = std::string_view(href).substr(ru + 4);
            rest = rest.substr(0, std::min(rest.find("/RK="), rest.find("/RS=")));
            href = encoding::percent_decode_text(rest);
        }
        std::string snippet;
        if (auto c = t->first(box, [&](std::size_t n) { return t->class_starts(n, "compText"); })) snippet = t->text_of(*c);
        // The h3 also holds the site's name in a <span>: the title is the <a>'s own text without it.
        std::string title = t->text_of(*a);
        if (auto sp = t->first(*a, [&](std::size_t n) { return t->nodes[n].tag == "span"; }); sp && t->nodes[*a].kids.size() > 1) {
            const std::string site = t->text_of(*sp);
            if (title.starts_with(site) && title.size() > site.size()) title = Tree::collapse(title.substr(site.size()));
        }
        add_hit(out, std::move(title), std::move(href), std::move(snippet));
    }
    return out;
}

bool looks_blocked(int status, std::string_view body, std::size_t hits) {
    if (status == 403 || status == 429 || status == 202) return true;
    if (hits > 0) return false;
    const std::string low = text::to_lower_ascii(body.substr(0, std::min<std::size_t>(body.size(), 400'000)));
    for (std::string_view m : {"captcha", "anomaly-modal", "unusual traffic", "are you a robot", "verify you are human",
                               "too many requests", "enablejs", "/sorry/index", "challenge"})
        if (low.find(m) != std::string::npos) return true;
    return false;
}

std::string url_key(std::string_view url) {
    std::string_view u = url;
    if (auto p = u.find("://"); p != std::string_view::npos) u = u.substr(p + 3);
    if (auto h = u.find('#'); h != std::string_view::npos) u = u.substr(0, h);
    const auto slash = u.find('/');
    std::string host = text::to_lower_ascii(u.substr(0, slash));
    if (host.starts_with("www.")) host.erase(0, 4);
    std::string rest = slash == std::string_view::npos ? std::string() : std::string(u.substr(slash));
    while (!rest.empty() && rest.back() == '/') rest.pop_back();
    return host + rest;
}

double engine_weight(std::string_view engine) noexcept {
    for (const auto& e : engines())
        if (e.name == engine) return e.weight;
    return 1.0;
}

const std::vector<std::string>& engine_names() {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> v;
        for (const auto& e : engines()) v.emplace_back(e.name);
        return v;
    }();
    return names;
}

std::vector<Hit> merge(const std::vector<EngineAnswer>& answers, std::size_t limit) {
    struct Acc {
        Hit hit;
        double sum = 0;
        std::size_t first_seen = 0;
    };
    std::vector<Acc> acc;
    std::unordered_map<std::string, std::size_t> index;
    std::size_t order = 0;
    for (const auto& a : answers) {
        const double w = engine_weight(a.engine);
        for (std::size_t pos = 0; pos < a.hits.size(); ++pos) {
            const Hit& h = a.hits[pos];
            const std::string key = url_key(h.url);
            auto it = index.find(key);
            if (it == index.end()) {
                index.emplace(key, acc.size());
                acc.push_back(Acc{h, 0, order++});
                acc.back().hit.engines.clear();
                it = index.find(key);
            }
            Acc& x = acc[it->second];
            if (std::ranges::find(x.hit.engines, a.engine) != x.hit.engines.end()) continue;   // same engine twice
            x.hit.engines.push_back(a.engine);
            x.sum += w / static_cast<double>(pos + 1);
            if (x.hit.snippet.size() < h.snippet.size()) x.hit.snippet = h.snippet;   // the fuller snippet
        }
    }
    for (auto& x : acc) x.hit.score = x.sum * static_cast<double>(x.hit.engines.size());
    std::ranges::stable_sort(acc, [](const Acc& l, const Acc& r) {
        if (l.hit.score != r.hit.score) return l.hit.score > r.hit.score;
        return l.first_seen < r.first_seen;
    });
    std::vector<Hit> out;
    for (auto& x : acc) {
        if (out.size() >= limit) break;
        out.push_back(std::move(x.hit));
    }
    return out;
}

SearchResult search(std::string_view query, std::size_t limit, const SearchOptions& options) {
    SearchResult result;
    const auto& all = engines();
    result.answers.resize(all.size());
    std::vector<std::jthread> workers;
    for (std::size_t i = 0; i < all.size(); ++i) {
        const Engine& e = all[i];
        EngineAnswer& ans = result.answers[i];
        ans.engine = std::string(e.name);
        std::string endpoint(e.endpoint);
        if (!options.endpoints.empty()) {
            auto it = options.endpoints.find(e.name);
            if (it == options.endpoints.end()) {
                ans.skipped = true;
                ans.error = "not used";
                continue;
            }
            endpoint = it->second;
        }
        if (suspended_now(ans.engine)) {
            ans.skipped = true;
            ans.error = "paused after it refused automated searches";
            continue;
        }
        workers.emplace_back([&ans, &e, &options, endpoint, q = std::string(query)] {
            netclient::Limits lim;
            lim.max_body = 6u << 20;
            lim.total_timeout = options.timeout;
            lim.connect_timeout = std::min(options.timeout, std::chrono::milliseconds(5000));
            // A fixed public search host: always through the public-only guard.
            netclient::Client client(netclient::Policy::public_only(), options.client);
            auto r = client.fetch(e.request(endpoint, q), lim, options.stop);
            if (!r) {
                ans.error = r.error().message;
                return;
            }
            if (r->status >= 200 && r->status < 300 && r->status != 202) ans.hits = e.parse(r->body);
            // A results page whose links were all left out (Brave's /go/ redirects) is an answer, not a bot check.
            const bool results_page = e.name == "brave" && r->body.find("web:{type:\"search\"") != std::string::npos;
            if (!results_page && looks_blocked(r->status, r->body, ans.hits.size())) {
                ans.blocked = true;
                ans.hits.clear();
                ans.error = r->status == 429 ? "too many requests (HTTP 429)" :
                            r->status == 403 ? "refused (HTTP 403)" : "answered with a bot check";
                suspend(ans.engine, r->status == 429 ? std::chrono::seconds(kTooManySuspension) :
                                    r->status == 403 ? std::chrono::seconds(kDeniedSuspension) :
                                                       std::chrono::seconds(kCaptchaSuspension));
                return;
            }
            if (r->status >= 300) ans.error = std::format("HTTP {}", r->status);
        });
    }
    workers.clear();   // joins
    result.cancelled = options.stop.stop_requested();
    result.hits = merge(result.answers, limit);
    return result;
}

void clear_suspensions() {
    std::lock_guard lock(g_mu);
    g_suspended.clear();
}

std::optional<std::chrono::steady_clock::time_point> suspended_until(std::string_view engine) {
    std::lock_guard lock(g_mu);
    auto it = g_suspended.find(std::string(engine));
    if (it == g_suspended.end()) return std::nullopt;
    return it->second;
}

}   // namespace astrala::feat_agent::websearch
