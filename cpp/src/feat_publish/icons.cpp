// Python matched: astrala/icons.py (sniff, sanitize_svg with ElementTree's serialisation, raster_to_png, process,
// store, small_ref, resolve, delete, headers, media_type). The XML reader is our own (strict: no DOCTYPE, no entity
// declarations, no processing instructions, the five predefined entities and character references only, namespaces
// resolved, unbound prefixes and duplicate attributes refused), standing in for expat as ElementTree uses it.
#include "astrala/feat_publish/icons.hpp"

#if !ASTRALA_WINDOWS
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <format>
#include <map>

#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/media/image.hpp"
#include "astrala/media/sniff.hpp"
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"

namespace astrala::feat_publish::icons {

namespace {
// An executable program file (Windows: a regular file; there is no execute bit).
bool runnable(const std::filesystem::path& p) {
#if ASTRALA_WINDOWS
    std::error_code ec;
    return std::filesystem::is_regular_file(p, ec);
#else
    return ::access(p.c_str(), X_OK) == 0;
#endif
}
#if ASTRALA_WINDOWS
constexpr std::string_view kProbeName = "astrala-media-probe.exe";
#else
constexpr std::string_view kProbeName = "astrala-media-probe";
#endif
}   // namespace

namespace {

constexpr std::string_view kSvgNs = "http://www.w3.org/2000/svg";
constexpr std::string_view kXlinkNs = "http://www.w3.org/1999/xlink";
constexpr std::string_view kXmlNs = "http://www.w3.org/XML/1998/namespace";
constexpr std::chrono::milliseconds kProbeTimeout{60'000};
constexpr std::size_t kProbeMaxOutput = 64u * 1024 * 1024;
constexpr std::uint32_t kProbeSide = 1024;   // the child's thumbnail; the icon sizes are cut from it

Error icon_error(std::string message) { return Error{"icon", std::move(message), 400}; }

// ------------------------------------------------------------------------------------------------ XML reader

struct Attr {
    std::string ns, local, value;
};
struct Node {
    std::string ns, local;
    std::vector<Attr> attrs;
    std::optional<std::string> text;   // ElementTree .text
    std::optional<std::string> tail;   // ElementTree .tail
    std::vector<Node> children;
};

bool xml_char(char32_t c) noexcept {
    return c == 0x9 || c == 0xA || c == 0xD || (c >= 0x20 && c <= 0xD7FF) || (c >= 0xE000 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0x10FFFF);
}
bool name_start(unsigned char c) noexcept { return std::isalpha(c) || c == '_' || c == ':' || c >= 0x80; }
bool name_char(unsigned char c) noexcept { return name_start(c) || std::isdigit(c) || c == '-' || c == '.'; }
bool xml_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

class Reader {
public:
    explicit Reader(std::string_view s) : s_(s) {}

    Result<Node> document() {
        if (!skip_misc()) return bad();
        if (at_end() || s_[i_] != '<') return bad();
        std::vector<std::map<std::string, std::string, std::less<>>> scopes;
        auto root = element(scopes, 0);
        if (!root) return root;
        if (!skip_misc() || !at_end()) return bad();
        return root;
    }

private:
    static std::unexpected<Error> bad() { return std::unexpected(icon_error("That file is not a well-formed SVG.")); }
    bool at_end() const noexcept { return i_ >= s_.size(); }
    bool starts(std::string_view p) const noexcept { return s_.substr(i_).starts_with(p); }
    void skip_space() noexcept {
        while (!at_end() && xml_space(s_[i_])) ++i_;
    }
    // Whitespace and comments (outside the root element).
    bool skip_misc() {
        for (;;) {
            skip_space();
            if (starts("<!--")) {
                if (!comment()) return false;
                continue;
            }
            return true;
        }
    }
    bool comment() {
        const auto end = s_.find("-->", i_ + 4);
        if (end == std::string_view::npos) return false;
        const std::string_view body = s_.substr(i_ + 4, end - i_ - 4);
        if (body.find("--") != std::string_view::npos || (!body.empty() && body.back() == '-')) return false;
        if (!chars_ok(body)) return false;
        i_ = end + 3;
        return true;
    }
    static bool chars_ok(std::string_view t) {
        for (std::size_t p = 0; p < t.size();) {
            auto cp = text::decode_utf8(t, p);
            if (!cp || !xml_char(cp->value)) return false;
            p += cp->length;
        }
        return true;
    }
    std::optional<std::string> name() {
        if (at_end() || !name_start(static_cast<unsigned char>(s_[i_]))) return std::nullopt;
        const std::size_t b = i_;
        while (!at_end() && name_char(static_cast<unsigned char>(s_[i_]))) ++i_;
        return std::string(s_.substr(b, i_ - b));
    }
    // A reference after '&': appends the character(s). False when it is not one we accept.
    bool reference(std::string& out) {
        const auto semi = s_.find(';', i_);
        if (semi == std::string_view::npos || semi - i_ > 12) return false;
        const std::string_view ref = s_.substr(i_ + 1, semi - i_ - 1);
        i_ = semi + 1;
        if (ref == "lt") out += '<';
        else if (ref == "gt") out += '>';
        else if (ref == "amp") out += '&';
        else if (ref == "quot") out += '"';
        else if (ref == "apos") out += '\'';
        else if (ref.size() > 1 && ref[0] == '#') {
            const bool hex = ref[1] == 'x';
            const std::string_view digits = ref.substr(hex ? 2 : 1);
            if (digits.empty() || digits.size() > 7) return false;
            std::uint32_t v = 0;
            for (char c : digits) {
                int d;
                if (c >= '0' && c <= '9') d = c - '0';
                else if (hex && c >= 'a' && c <= 'f') d = c - 'a' + 10;
                else if (hex && c >= 'A' && c <= 'F') d = c - 'A' + 10;
                else return false;
                v = v * (hex ? 16u : 10u) + static_cast<std::uint32_t>(d);
            }
            if (!xml_char(static_cast<char32_t>(v))) return false;
            out += text::encode_utf8(static_cast<char32_t>(v));
        } else {
            return false;
        }
        return true;
    }
    std::optional<std::string> attr_value() {
        if (at_end() || (s_[i_] != '"' && s_[i_] != '\'')) return std::nullopt;
        const char q = s_[i_++];
        std::string out;
        while (!at_end() && s_[i_] != q) {
            const char c = s_[i_];
            if (c == '<') return std::nullopt;
            if (c == '&') {
                if (!reference(out)) return std::nullopt;
                continue;
            }
            auto cp = text::decode_utf8(s_, i_);
            if (!cp || !xml_char(cp->value)) return std::nullopt;
            if (c == '\t' || c == '\n' || c == '\r') out += ' ';
            else out.append(s_.substr(i_, cp->length));
            i_ += cp->length;
        }
        if (at_end()) return std::nullopt;
        ++i_;
        return out;
    }
    static std::optional<std::string> resolve(const std::vector<std::map<std::string, std::string, std::less<>>>& scopes,
                                              std::string_view prefix) {
        if (prefix == "xml") return std::string(kXmlNs);
        for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
            if (auto f = it->find(prefix); f != it->end()) return f->second;
        return std::nullopt;
    }

    Result<Node> element(std::vector<std::map<std::string, std::string, std::less<>>>& scopes, std::size_t depth) {
        if (depth > kParseDepthCeiling) return std::unexpected(icon_error("This SVG is too complex for an icon."));
        ++i_;   // '<'
        auto qname = name();
        if (!qname) return bad();
        std::vector<std::pair<std::string, std::string>> raw;
        std::map<std::string, std::string, std::less<>> scope;
        for (;;) {
            const std::size_t before = i_;
            skip_space();
            if (at_end()) return bad();
            if (s_[i_] == '>' || starts("/>")) break;
            if (i_ == before) return bad();   // attributes need whitespace before them
            auto an = name();
            if (!an) return bad();
            skip_space();
            if (at_end() || s_[i_] != '=') return bad();
            ++i_;
            skip_space();
            auto v = attr_value();
            if (!v) return bad();
            if (*an == "xmlns") {
                scope[""] = *v;
            } else if (an->starts_with("xmlns:")) {
                if (v->empty()) return bad();
                scope[an->substr(6)] = *v;
            } else {
                raw.emplace_back(std::move(*an), std::move(*v));
            }
        }
        scopes.push_back(std::move(scope));
        Node node;
        const auto split = [](std::string_view q) -> std::pair<std::string_view, std::string_view> {
            const auto c = q.find(':');
            return c == std::string_view::npos ? std::pair{std::string_view(), q} : std::pair{q.substr(0, c), q.substr(c + 1)};
        };
        {
            auto [prefix, local] = split(*qname);
            if (local.empty() || local.find(':') != std::string_view::npos) return bad();
            auto ns = resolve(scopes, prefix);
            if (!prefix.empty() && !ns) return bad();   // unbound prefix
            node.ns = ns.value_or("");
            node.local = std::string(local);
        }
        for (auto& [an, v] : raw) {
            auto [prefix, local] = split(an);
            if (local.empty() || local.find(':') != std::string_view::npos) return bad();
            std::string ns;
            if (!prefix.empty()) {
                auto r = resolve(scopes, prefix);
                if (!r) return bad();
                ns = *r;
            }
            if (std::ranges::any_of(node.attrs, [&](const Attr& a) { return a.ns == ns && a.local == local; })) return bad();
            node.attrs.push_back(Attr{std::move(ns), std::string(local), std::move(v)});
        }
        if (starts("/>")) {
            i_ += 2;
            scopes.pop_back();
            return node;
        }
        ++i_;   // '>'
        std::string pending;   // character data since the last element boundary
        bool have_child = false;
        const auto flush = [&]() {
            if (!have_child) {
                if (!pending.empty()) node.text = pending;
            } else if (!pending.empty()) {
                node.children.back().tail = pending;
            }
            pending.clear();
        };
        for (;;) {
            if (at_end()) return bad();
            const char c = s_[i_];
            if (c == '<') {
                if (starts("</")) {
                    i_ += 2;
                    auto end = name();
                    if (!end || *end != *qname) return bad();
                    skip_space();
                    if (at_end() || s_[i_] != '>') return bad();
                    ++i_;
                    flush();
                    scopes.pop_back();
                    return node;
                }
                if (starts("<!--")) {
                    if (!comment()) return bad();
                    continue;
                }
                if (starts("<![CDATA[")) {
                    const auto end = s_.find("]]>", i_ + 9);
                    if (end == std::string_view::npos) return bad();
                    const std::string_view body = s_.substr(i_ + 9, end - i_ - 9);
                    if (!chars_ok(body)) return bad();
                    pending.append(body);
                    i_ = end + 3;
                    continue;
                }
                if (starts("<!") || starts("<?")) return bad();
                flush();
                auto child = element(scopes, depth + 1);
                if (!child) return child;
                node.children.push_back(std::move(*child));
                have_child = true;
                continue;
            }
            if (c == '&') {
                if (!reference(pending)) return bad();
                continue;
            }
            if (starts("]]>")) return bad();
            auto cp = text::decode_utf8(s_, i_);
            if (!cp || !xml_char(cp->value)) return bad();
            pending.append(s_.substr(i_, cp->length));
            i_ += cp->length;
        }
    }

    std::string_view s_;
    std::size_t i_ = 0;
};

// ------------------------------------------------------------------------------------------------ the allow-list

constexpr std::array<std::string_view, 20> kElements = {"svg", "g", "path", "rect", "circle", "ellipse", "line", "polyline", "polygon", "defs",
                                                         "title", "desc", "linearGradient", "radialGradient", "stop", "clipPath", "mask",
                                                         "text", "tspan", "style"};
constexpr std::array<std::string_view, 80> kAttrs = {
    "id", "class", "d", "x", "y", "x1", "y1", "x2", "y2", "cx", "cy", "r", "rx", "ry", "fx", "fy", "fr", "dx", "dy",
    "width", "height", "viewBox", "preserveAspectRatio", "version", "points", "pathLength", "transform",
    "fill", "fill-opacity", "fill-rule", "clip-rule", "clip-path", "mask", "opacity", "color", "display", "visibility",
    "overflow", "stroke", "stroke-width", "stroke-linecap", "stroke-linejoin", "stroke-miterlimit", "stroke-dasharray",
    "stroke-dashoffset", "stroke-opacity", "vector-effect", "paint-order", "shape-rendering", "offset", "stop-color",
    "stop-opacity", "gradientUnits", "gradientTransform", "spreadMethod", "clipPathUnits", "maskUnits",
    "maskContentUnits", "font-family", "font-size", "font-weight", "font-style", "text-anchor", "dominant-baseline",
    "letter-spacing", "style", "role", "aria-label", "aria-hidden", "href"};

bool py_space_cp(char32_t c) noexcept {
    return (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x20) || c == 0x85 || c == 0xa0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}
// Python \w (Unicode word characters), approximated: ASCII alnum/_ and every non-ASCII letter byte sequence.
bool word_byte(unsigned char c) noexcept { return std::isalnum(c) || c == '_' || c >= 0x80; }
std::size_t skip_ws(std::string_view s, std::size_t p) {
    while (p < s.size()) {
        auto cp = text::decode_utf8(s, p);
        if (!cp || !py_space_cp(cp->value)) break;
        p += cp->length;
    }
    return p;
}
bool ieq_at(std::string_view s, std::size_t p, std::string_view lit) {
    return p + lit.size() <= s.size() && text::iequals(s.substr(p, lit.size()), lit);
}
// Length of a `url( 'id' )` internal reference at p (_URL_REF), or 0.
std::size_t url_ref_at(std::string_view s, std::size_t p) {
    if (!ieq_at(s, p, "url(")) return 0;
    std::size_t q = skip_ws(s, p + 4);
    char quote = 0;
    if (q < s.size() && (s[q] == '\'' || s[q] == '"')) {
        // try with the quote first, then without (regex backtracking); without, the next char must be '#'
        quote = s[q];
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::size_t r = q;
        const char qq = attempt == 0 ? quote : 0;
        if (attempt == 1 && quote == 0) break;
        if (qq != 0) ++r;
        if (r >= s.size() || s[r] != '#') continue;
        ++r;
        if (r >= s.size() || !(std::isalpha(static_cast<unsigned char>(s[r])) || s[r] == '_')) continue;
        ++r;
        while (r < s.size() && (word_byte(static_cast<unsigned char>(s[r])) || s[r] == '.' || s[r] == '-')) ++r;
        if (qq != 0) {
            if (r >= s.size() || s[r] != qq) continue;
            ++r;
        }
        r = skip_ws(s, r);
        if (r < s.size() && s[r] == ')') return r + 1 - p;
    }
    return 0;
}

bool value_ok(std::string_view value) {
    if (text::utf8_length(value) > kMaxValueChars) return false;
    for (char c : value)
        if (static_cast<unsigned char>(c) < 32 && c != '\t' && c != '\n' && c != '\r') return false;
    std::string v;
    for (std::size_t p = 0; p < value.size();) {
        if (const std::size_t n = url_ref_at(value, p); n > 0) {
            p += n;
            continue;
        }
        v.push_back(value[p++]);
    }
    for (std::size_t p = 0; p < v.size(); ++p) {
        for (std::string_view lit : {"javascript:", "vbscript:", "data:", "@import", "@font-face", "@namespace", "-moz-binding",
                                     "/*", "image-set", "http:", "https:", "//"})
            if (ieq_at(v, p, lit)) return false;
        const char c = v[p];
        if (c == '\\' || c == '<' || c == '&') return false;
        for (std::string_view fn : {"expression", "url", "src"}) {
            if (ieq_at(v, p, fn)) {
                const std::size_t q = skip_ws(v, p + fn.size());
                if (q < v.size() && v[q] == '(') return false;
            }
        }
        if (ieq_at(v, p, "behavior")) {
            const std::size_t q = skip_ws(v, p + 8);
            if (q < v.size() && v[q] == ':') return false;
        }
    }
    return true;
}

bool fragment_ok(std::string_view v) {
    if (v.size() < 2 || v[0] != '#' || !(std::isalpha(static_cast<unsigned char>(v[1])) || v[1] == '_' || static_cast<unsigned char>(v[1]) >= 0x80))
        return false;
    return std::ranges::all_of(v.substr(2), [](char c) { return word_byte(static_cast<unsigned char>(c)) || c == '.' || c == '-'; });
}

std::string_view strip_ws(std::string_view s) {
    std::size_t b = skip_ws(s, 0);
    std::size_t e = s.size();
    while (e > b) {
        std::size_t st = e - 1;
        while (st > b && (static_cast<unsigned char>(s[st]) & 0xC0) == 0x80) --st;
        auto cp = text::decode_utf8(s, st);
        if (!cp || !py_space_cp(cp->value)) break;
        e = st;
    }
    return s.substr(b, e - b);
}

void itertext(const Node& n, std::string& out) {
    if (n.text) out += *n.text;
    for (const Node& c : n.children) {
        itertext(c, out);
        if (c.tail) out += *c.tail;
    }
}

struct Cleaner {
    std::size_t count = 0;
    Result<std::optional<Node>> clean(const Node& src, std::size_t depth) {
        ++count;
        if (depth > kMaxSvgDepth || count > kMaxSvgElements) return std::unexpected(icon_error("This SVG is too complex for an icon."));
        if (src.ns != kSvgNs) return std::optional<Node>();
        const std::string& local = src.local;
        if (std::ranges::find(kElements, local) == kElements.end()) return std::optional<Node>();
        Node out;
        out.ns = std::string(kSvgNs);
        out.local = local;
        const auto set = [&out](std::string name, std::string value) {
            auto it = std::ranges::find_if(out.attrs, [&name](const Attr& a) { return a.local == name; });
            if (it != out.attrs.end()) it->value = std::move(value);
            else out.attrs.push_back(Attr{"", std::move(name), std::move(value)});
        };
        for (const Attr& a : src.attrs) {
            std::string name = a.local;
            if (!a.ns.empty()) {
                if (!(a.ns == kXlinkNs && a.local == "href")) continue;
                name = "href";
            }
            if (std::ranges::find(kAttrs, name) == kAttrs.end() || text::istarts_with(name, "on")) continue;
            if (name == "href") {
                const std::string_view v = strip_ws(a.value);
                if ((local != "linearGradient" && local != "radialGradient") || !fragment_ok(v)) continue;
                set("href", std::string(v));
                continue;
            }
            if (value_ok(a.value)) set(name, a.value);
        }
        if (local == "style") {
            std::string css;
            itertext(src, css);
            if (strip_ws(css).empty() || !value_ok(css) || css.find('{') == std::string::npos) return std::optional<Node>();
            out.text = std::move(css);
            return std::optional<Node>(std::move(out));
        }
        const bool texty = local == "text" || local == "tspan";
        if (texty || local == "title" || local == "desc") out.text = src.text;
        for (const Node& child : src.children) {
            auto kept = clean(child, depth + 1);
            if (!kept) return std::unexpected(kept.error());
            if (*kept) {
                if (texty) (*kept)->tail = child.tail;
                out.children.push_back(std::move(**kept));
            }
        }
        return std::optional<Node>(std::move(out));
    }
};

void escape(std::string& out, std::string_view s, bool attr) {
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += attr ? "&quot;" : "\""; break;
            case '\r': out += attr ? "&#13;" : "\r"; break;
            case '\n': out += attr ? "&#10;" : "\n"; break;
            case '\t': out += attr ? "&#09;" : "\t"; break;
            default: out.push_back(c);
        }
    }
}

void serialize(const Node& n, std::string& out, bool root) {
    out += '<';
    out += n.local;
    if (root) out += std::format(" xmlns=\"{}\"", kSvgNs);
    for (const Attr& a : n.attrs) {
        out += ' ';
        out += a.local;
        out += "=\"";
        escape(out, a.value, true);
        out += '"';
    }
    if ((!n.text || n.text->empty()) && n.children.empty()) {
        out += " />";
    } else {
        out += '>';
        if (n.text) escape(out, *n.text, false);
        for (const Node& c : n.children) serialize(c, out, false);
        out += "</" + n.local + ">";
    }
    if (n.tail && !n.tail->empty()) escape(out, *n.tail, false);
}

// The <?xml ...?> declaration at the very start (_DECL), and its encoding pseudo-attribute.
std::size_t decl_end(std::string_view t, std::string& encoding) {
    if (!t.starts_with("<?xml")) return 0;
    if (t.size() < 6 || !xml_space(t[5])) return 0;
    const auto end = t.find("?>");
    if (end == std::string_view::npos) return 0;
    const std::string_view d = t.substr(0, end + 2);
    if (d.find('>') != end + 1) return 0;   // [^>]*? before ?>
    if (auto p = d.find("encoding"); p != std::string_view::npos) {
        std::size_t q = p + 8;
        while (q < d.size() && std::isspace(static_cast<unsigned char>(d[q]))) ++q;
        if (q < d.size() && d[q] == '=') {
            ++q;
            while (q < d.size() && std::isspace(static_cast<unsigned char>(d[q]))) ++q;
            if (q < d.size() && (d[q] == '\'' || d[q] == '"')) {
                const auto close = d.find_first_of("'\"", q + 1);
                if (close != std::string_view::npos && close > q + 1) encoding = std::string(d.substr(q + 1, close - q - 1));
            }
        }
    }
    return end + 2;
}

// _ENTITY check: an '&' that does not start one of the accepted references.
bool stray_ampersand(std::string_view t) {
    for (std::size_t p = t.find('&'); p != std::string_view::npos; p = t.find('&', p + 1)) {
        const std::string_view rest = t.substr(p + 1);
        bool ok = false;
        for (std::string_view e : {"lt;", "gt;", "amp;", "quot;", "apos;"})
            if (rest.starts_with(e)) ok = true;
        if (!ok && rest.starts_with("#x")) {
            std::size_t n = 0;
            while (2 + n < rest.size() && n < 7 && std::isxdigit(static_cast<unsigned char>(rest[2 + n]))) ++n;
            ok = n >= 1 && n <= 6 && 2 + n < rest.size() && rest[2 + n] == ';';
        } else if (!ok && rest.starts_with("#")) {
            std::size_t n = 0;
            while (1 + n < rest.size() && n < 8 && std::isdigit(static_cast<unsigned char>(rest[1 + n]))) ++n;
            ok = n >= 1 && n <= 7 && 1 + n < rest.size() && rest[1 + n] == ';';
        }
        if (!ok) return true;
    }
    return false;
}

}   // namespace

std::optional<std::string_view> sniff(std::string_view data) noexcept {
    return media::sniff_icon(media::Bytes(reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));   // byte view
}

Result<std::string> sanitize_svg(std::string_view data) {
    if (data.size() > kMaxSvgBytes) return std::unexpected(icon_error(std::format("SVG icons may be up to {} KB.", kMaxSvgBytes / 1024)));
    if (data.starts_with("\xff\xfe") || data.starts_with("\xfe\xff") || data.find('\0') != std::string_view::npos)
        return std::unexpected(icon_error("SVG icons must be UTF-8 text."));
    if (!text::is_valid_utf8(data)) return std::unexpected(icon_error("SVG icons must be UTF-8 text."));
    std::string_view t = data;
    if (t.starts_with("\xef\xbb\xbf")) t.remove_prefix(3);
    std::string encoding;
    if (const std::size_t d = decl_end(t, encoding); d > 0) {
        const std::string enc = text::to_lower_ascii(text::trim(encoding));
        if (!encoding.empty() && enc != "utf-8" && enc != "utf8") return std::unexpected(icon_error("SVG icons must be UTF-8 text."));
        t.remove_prefix(d);
    }
    const std::string lowered = text::to_lower_ascii(t);
    if (lowered.find("<!doctype") != std::string::npos || lowered.find("<!entity") != std::string::npos || t.find("<?") != std::string_view::npos)
        return std::unexpected(icon_error("This SVG contains a DOCTYPE, entities or processing instructions, which are not allowed."));
    if (stray_ampersand(t)) return std::unexpected(icon_error("This SVG uses entities, which are not allowed."));
    std::string normalized;   // XML end-of-line handling
    normalized.reserve(t.size());
    for (std::size_t p = 0; p < t.size(); ++p) {
        if (t[p] == '\r') {
            normalized.push_back('\n');
            if (p + 1 < t.size() && t[p + 1] == '\n') ++p;
        } else {
            normalized.push_back(t[p]);
        }
    }
    auto root = Reader(normalized).document();
    if (!root) return std::unexpected(root.error());
    if (root->ns != kSvgNs || root->local != "svg") return std::unexpected(icon_error("That file is not an SVG image."));
    Cleaner cleaner;
    auto cleaned = cleaner.clean(*root, 0);
    if (!cleaned) return std::unexpected(cleaned.error());
    if (!*cleaned || (*cleaned)->children.empty())
        return std::unexpected(icon_error("Nothing drawable is left in this SVG after removing unsafe content."));
    Node& out = **cleaned;
    const auto has = [&out](std::string_view n) { return std::ranges::any_of(out.attrs, [n](const Attr& a) { return a.local == n; }); };
    if (!has("viewBox") && !(has("width") && has("height"))) out.attrs.push_back(Attr{"", "viewBox", "0 0 24 24"});
    out.tail.reset();
    std::string body;
    serialize(out, body, true);
    return body;
}

Result<std::pair<std::string, std::string>> raster_to_png(std::string_view data, std::string_view kind, const std::filesystem::path& work) {
    const auto invalid = [] { return std::unexpected(icon_error("That file is not a valid PNG, JPEG or WebP image.")); };
    const media::Bytes bytes(reinterpret_cast<const std::uint8_t*>(data.data()), data.size());   // byte view
    media::ImageLimits relaxed;
    relaxed.max_side = 0xFFFFFFFFu;
    relaxed.max_pixels = ~std::uint64_t{0};
    relaxed.max_bytes = kMaxUploadBytes;
    relaxed.min_side = 0;
    auto info = media::probe_image(bytes, relaxed);
    if (!info) return invalid();
    const std::string_view probed = media::kind_name(info->kind);
    if (!text::iequals(probed, kind) && !(kind == "JPEG" && text::iequals(probed, "jpg"))) return invalid();
    const std::uint64_t w = info->width, h = info->height;
    if (w < 1 || h < 1 || w > kMaxSide || h > kMaxSide || w * h > kMaxPixels)
        return std::unexpected(icon_error(std::format("The image is too large ({} x {}). Use one up to {} px per side.", w, h, kMaxSide)));
    // Decode in the sandboxed probe child (ImageIO never sees the upload inside the server).
    std::filesystem::path exe;
    if (const char* p = std::getenv("ASTRALA_MEDIA_PROBE"); p != nullptr && *p != '\0') {
        exe = p;
    } else if (auto self = proc::current_executable()) {
        const std::filesystem::path dir = self->parent_path();
        for (const std::filesystem::path& c : {dir / kProbeName, dir.parent_path() / "media" / kProbeName})
            if (runnable(c)) {
                exe = c;
                break;
            }
    }
    if (exe.empty() || !runnable(exe)) return std::unexpected(Error{"unavailable", "Icon images cannot be processed in this build.", 503});
    if (auto st = fs::create_directories(work, 0700); !st) return std::unexpected(st.error());
    proc::SpawnOptions o;
    o.argv = {exe.string(), "image-png", std::to_string(kProbeSide)};
    o.env.set("PATH", "/usr/bin:/bin");
    const std::filesystem::path profile = work / std::format("icon-{}.sb", ids::token_hex(8));
    // Everything readable, nothing writable (but /dev/null), no network.
    proc::SandboxPolicy policy;
    policy.files = proc::SandboxPolicy::Files::read_all;
    policy.network = proc::SandboxPolicy::Network::none;
    policy.seatbelt = "(version 1)\n(allow default)\n(deny network*)\n(deny file-write*)\n"
                      "(allow file-write* (literal \"/dev/null\"))\n";
#if ASTRALA_WINDOWS
    policy.read.push_back(exe.parent_path());   // AppContainer: the program and its DLLs (the image comes on stdin)
#endif
    auto wrapped = proc::wrap_in_sandbox(std::move(o), policy, profile);
    std::error_code ec;
    if (!wrapped) {
        std::filesystem::remove(profile, ec);
        return std::unexpected(wrapped.error());
    }
    proc::CaptureLimits lim;
    lim.timeout = kProbeTimeout;
    lim.head_bytes = kProbeMaxOutput;
    lim.tail_bytes = 4096;
    lim.stdin_data.assign(data);
    auto r = proc::run_capture(std::move(*wrapped), lim);
    std::filesystem::remove(profile, ec);
    if (!r) return std::unexpected(r.error());
    if (r->timed_out || r->status.returncode() != 0 || r->omitted_bytes > 0 || !r->tail.empty()) return invalid();
    const std::string& png = r->head;
    auto img = media::decode_image(media::Bytes(reinterpret_cast<const std::uint8_t*>(png.data()), png.size()));   // byte view
    if (!img) return invalid();
    auto square = media::center_square(*img);
    if (!square) return invalid();
    std::array<std::string, 2> out;
    for (std::size_t i = 0; i < 2; ++i) {
        const std::uint32_t size = i == 0 ? 256 : 64;
        auto small = media::resize(*square, size, size);
        if (!small) return invalid();
        auto enc = media::encode_png(*small);
        if (!enc) return invalid();
        out.at(i).assign(enc->begin(), enc->end());
    }
    return std::pair<std::string, std::string>(std::move(out[0]), std::move(out[1]));
}

Result<std::vector<std::pair<std::string, std::string>>> process(std::string_view data, std::optional<std::string_view> content_type,
                                                                 const std::filesystem::path& work) {
    if (data.empty()) return std::unexpected(icon_error("The upload is empty."));
    if (data.size() > kMaxUploadBytes)
        return std::unexpected(icon_error(std::format("Icons may be up to {} MB.", kMaxUploadBytes / (1024 * 1024))));
    const auto kind = sniff(data);
    if (!kind) return std::unexpected(icon_error("Icons must be PNG, JPEG, WebP or SVG images."));
    const std::string ct = text::to_lower_ascii(content_type.value_or(""));
    const std::string base(text::trim(text::partition(ct, ";").before));
    std::optional<std::string_view> declared;
    if (base == "image/png") declared = "PNG";
    else if (base == "image/jpeg" || base == "image/jpg") declared = "JPEG";
    else if (base == "image/webp") declared = "WEBP";
    else if (base == "image/svg+xml") declared = "SVG";
    if (ct.starts_with("image/") && declared != kind) return std::unexpected(icon_error("The file's content does not match its type."));
    const std::string stem = ids::token_hex(16);
    if (*kind == "SVG") {
        auto svg = sanitize_svg(data);
        if (!svg) return std::unexpected(svg.error());
        return std::vector<std::pair<std::string, std::string>>{{stem + ".svg", std::move(*svg)}};
    }
    auto pngs = raster_to_png(data, *kind, work);
    if (!pngs) return std::unexpected(pngs.error());
    return std::vector<std::pair<std::string, std::string>>{{stem + ".png", std::move(pngs->first)}, {stem + "-64.png", std::move(pngs->second)}};
}

bool name_ok(std::string_view name) noexcept {
    if (name.size() < 36) return false;
    const std::string_view stem = name.substr(0, 32);
    if (!std::ranges::all_of(stem, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) return false;
    std::string_view rest = name.substr(32);
    if (rest.starts_with("-64")) rest.remove_prefix(3);
    return rest == ".png" || rest == ".svg";
}

bool ref_ok(std::string_view ref) noexcept {
    if (!ref.starts_with("/icons/")) return false;
    const std::string_view name = ref.substr(7);
    return name.size() == 36 && name_ok(name);
}

std::optional<std::string> small_ref(std::string_view ref) {
    if (!ref_ok(ref)) return std::nullopt;
    if (ref.ends_with(".png")) return std::format("/icons/{}-64.png", ref.substr(7, 32));
    return std::string(ref);
}

Result<std::string> store(const std::vector<std::pair<std::string, std::string>>& files, const std::filesystem::path& folder) {
    if (files.empty()) return std::unexpected(icon_error("Bad icon name."));
    if (auto st = fs::create_directories(folder, 0700); !st) return std::unexpected(st.error());
    for (const auto& [name, content] : files) {
        if (!name_ok(name)) return std::unexpected(icon_error("Bad icon name."));
        if (auto st = fs::write_file_atomic(folder / name, content, 0600); !st) return std::unexpected(st.error());
    }
    return "/icons/" + files.front().first;
}

std::optional<std::filesystem::path> resolve(std::string_view name, const std::filesystem::path& folder) {
    if (!name_ok(name)) return std::nullopt;
    const std::filesystem::path p = folder / std::string(name);
#if ASTRALA_WINDOWS
    std::error_code ec;   // the entry itself: a symlink is not a regular file here (lstat + S_ISREG)
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(p, ec))) return std::nullopt;
#else
    struct stat st{};
    if (::lstat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return std::nullopt;
#endif
    return p;
}

int remove(std::string_view ref, const std::filesystem::path& folder) noexcept {
    if (!ref_ok(ref)) return 0;
    int n = 0;
    try {
        const std::string stem(ref.substr(7, 32));
        for (const std::string& name : {stem + ".png", stem + "-64.png", stem + ".svg"})
{
#if ASTRALA_WINDOWS
                std::error_code ec;
                if (std::filesystem::remove(folder / name, ec)) ++n;
#else
                if (::unlink((folder / name).c_str()) == 0) ++n;
#endif
            }
    } catch (...) {
    }
    return n;
}

std::vector<std::pair<std::string, std::string>> headers(std::string_view name) {
    return {{"Content-Security-Policy", std::string(kServeCsp)},
            {"X-Content-Type-Options", "nosniff"},
            {"Content-Disposition", std::format("inline; filename=\"{}\"", name)},
            {"Cache-Control", "public, max-age=31536000, immutable"},
            {"Cross-Origin-Resource-Policy", "cross-origin"}};
}

std::string_view media_type(std::string_view name) noexcept { return name.ends_with(".svg") ? "image/svg+xml" : "image/png"; }

}   // namespace astrala::feat_publish::icons
