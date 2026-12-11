// HTML to text, ported from astrala/extract.py (Readable, _tidy, readable_html), astrala/tools.py (_TextExtractor,
// _decode_body, web_fetch's whitespace clean-up), astrala/knowledge.py (extract_text for HTML) and
// astrala/crawler.py (_charset).
#include "astrala/docs/html_text.hpp"

#if ASTRALA_MACOS
#include <CoreFoundation/CoreFoundation.h>
#else
#define U_SHOW_CPLUSPLUS_API 0
#include <unicode/ucnv.h>
#include <unicode/ustring.h>

#include <cstdint>
#include <memory>
#endif

#include <algorithm>
#include <array>
#include <format>

#include "text_util.hpp"

namespace astrala::docs {

namespace {

bool one_of(std::string_view tag, std::initializer_list<std::string_view> set) noexcept {
    return std::ranges::find(set, tag) != set.end();
}

bool is_heading(std::string_view tag) noexcept {
    return tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6';
}

std::string_view attr_of(std::span<const XmlAttr> attrs, std::string_view name) noexcept {
    std::string_view v;
    for (const auto& a : attrs)
        if (a.name == name) v = a.value;   // dict(attrs): the last one wins
    return v;
}

bool has_attr(std::span<const XmlAttr> attrs, std::string_view name) noexcept {
    return std::ranges::any_of(attrs, [&](const XmlAttr& a) { return a.name == name; });
}

// re.sub(r"[ \t\r\f\v]+", " ", s)
std::string squeeze_blanks(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool in = false;
    for (const char c : s) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
            if (!in) out.push_back(' ');
            in = true;
        } else {
            out.push_back(c);
            in = false;
        }
    }
    return out;
}

// re.sub(r"\n\s*\n\s*", "\n\n", s) with Python's Unicode \s.
std::string blank_lines(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '\n') {
            const std::size_t at = i;
            (void)text::next_code_point(s, i);
            out.append(s.substr(at, i - at));
            continue;
        }
        std::size_t j = i;
        std::size_t newlines = 0;
        while (j < s.size()) {
            std::size_t k = j;
            const char32_t cp = text::next_code_point(s, k);
            if (!text::py_space(cp)) break;
            if (cp == U'\n') ++newlines;
            j = k;
        }
        if (newlines >= 2) out += "\n\n";
        else out.append(s.substr(i, j - i));
        i = j;
    }
    return out;
}

// astrala/extract.py _tidy.
std::string tidy(std::string_view in) {
    const std::string a = squeeze_blanks(in);
    // ' *\n *' -> '\n'
    std::string b;
    b.reserve(a.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i] == '\n') {
            while (!b.empty() && b.back() == ' ') b.pop_back();
            b.push_back('\n');
            while (i + 1 < a.size() && a[i + 1] == ' ') ++i;
        } else {
            b.push_back(a[i]);
        }
    }
    // '\n{3,}' -> '\n\n'
    std::string c;
    c.reserve(b.size());
    for (std::size_t i = 0; i < b.size();) {
        if (b[i] == '\n') {
            std::size_t j = i;
            while (j < b.size() && b[j] == '\n') ++j;
            c.append(std::min<std::size_t>(j - i, 2), '\n');
            i = j;
        } else {
            c.push_back(b[i++]);
        }
    }
    // '^(#{1,6}) *\n+' (multi-line) -> '\1 '
    std::string d;
    d.reserve(c.size());
    std::size_t i = 0;
    while (i < c.size()) {
        const bool line_start = i == 0 || c[i - 1] == '\n';
        if (line_start && c[i] == '#') {
            std::size_t j = i;
            while (j < c.size() && c[j] == '#') ++j;
            const std::size_t hashes = j - i;
            std::size_t k = j;
            while (k < c.size() && c[k] == ' ') ++k;
            if (hashes <= 6 && k < c.size() && c[k] == '\n') {
                while (k < c.size() && c[k] == '\n') ++k;
                d.append(hashes, '#');
                d.push_back(' ');
                i = k;
                continue;
            }
        }
        d.push_back(c[i++]);
    }
    return std::string(text::py_strip(d));
}

constexpr std::initializer_list<std::string_view> kReadSkip = {
    "script", "style", "noscript", "template", "svg", "iframe", "object", "embed", "canvas", "head",
    "nav", "footer", "header", "aside", "form", "button", "select", "textarea", "math"};
constexpr std::initializer_list<std::string_view> kReadBlock = {
    "p", "div", "section", "article", "main", "li", "tr", "br", "hr", "pre", "blockquote", "table", "ul", "ol",
    "dl", "dt", "dd", "figure", "figcaption", "h1", "h2", "h3", "h4", "h5", "h6"};
constexpr std::initializer_list<std::string_view> kReadVoid = {
    "br", "hr", "img", "input", "meta", "link", "area", "base", "col", "source", "track", "wbr", "param"};

// astrala/extract.py Readable.
class Readable final : public HtmlHandler {
public:
    std::string parts, main_parts, title, canonical, robots;
    std::vector<std::string> links;

    void start(std::string_view tag, std::span<const XmlAttr> attrs) override {
        if (tag == "title") {
            in_title_ = true;
        } else if (tag == "a" && !attr_of(attrs, "href").empty() && links.size() < kHtmlMaxLinks) {
            links.emplace_back(text::py_strip(attr_of(attrs, "href")));
        } else if (tag == "link" && has_rel_canonical(attr_of(attrs, "rel"))) {
            canonical = std::string(text::py_strip(attr_of(attrs, "href")));
        } else if (tag == "meta" && text::ascii_lower(attr_of(attrs, "name")) == "robots") {
            robots = text::ascii_lower(attr_of(attrs, "content"));
        }
        if (one_of(tag, kReadVoid)) {
            if (tag == "br" || tag == "hr") emit("\n");
            return;
        }
        if (one_of(tag, kReadSkip)) ++skip_;
        if (tag == "main" || tag == "article") ++main_depth_;
        if (one_of(tag, kReadBlock)) {
            emit("\n\n");
            if (is_heading(tag)) emit(std::string(static_cast<std::size_t>(tag[1] - '0'), '#') + " ");
        }
    }
    void end(std::string_view tag) override {
        if (tag == "title") in_title_ = false;
        if (one_of(tag, kReadSkip) && skip_ > 0) --skip_;
        if ((tag == "main" || tag == "article") && main_depth_ > 0) --main_depth_;
        if (one_of(tag, kReadBlock)) emit("\n\n");
    }
    void text(std::string_view data) override {
        if (in_title_) {
            title += data;
            return;
        }
        emit(data);
    }

private:
    static bool has_rel_canonical(std::string_view rel) {
        const std::string low = text::ascii_lower(rel);
        std::size_t i = 0;
        while (i < low.size()) {
            while (i < low.size() && (low[i] == ' ' || low[i] == '\t' || low[i] == '\n' || low[i] == '\r' || low[i] == '\f')) ++i;
            std::size_t j = i;
            while (j < low.size() && !(low[j] == ' ' || low[j] == '\t' || low[j] == '\n' || low[j] == '\r' || low[j] == '\f')) ++j;
            if (std::string_view(low).substr(i, j - i) == "canonical") return true;
            i = j;
        }
        return false;
    }
    void emit(std::string_view t) {
        if (skip_ > 0 || parts.size() > kHtmlMaxEmitBytes) return;
        parts += t;
        if (main_depth_ > 0) main_parts += t;
    }
    bool in_title_ = false;
    std::size_t skip_ = 0;
    std::size_t main_depth_ = 0;
};

constexpr std::initializer_list<std::string_view> kFetchSkip = {"script", "style", "noscript", "svg", "head", "template", "iframe"};
constexpr std::initializer_list<std::string_view> kFetchBlock = {"p", "div", "br", "li", "tr", "h1", "h2", "h3", "h4",
                                                                  "h5", "h6", "section", "article", "pre", "blockquote"};

// astrala/tools.py _TextExtractor.
class FetchExtractor final : public HtmlHandler {
public:
    std::string parts, title;

    void start(std::string_view tag, std::span<const XmlAttr> attrs) override {
        if (tag == "title") in_title_ = true;
        if (one_of(tag, kFetchSkip)) ++skip_;
        else if (one_of(tag, kFetchBlock)) parts += "\n";
        if (tag == "h1" || tag == "h2" || tag == "h3") parts += std::string(static_cast<std::size_t>(tag[1] - '0'), '#') + " ";
        if (tag == "a") href_ = has_attr(attrs, "href") ? std::optional<std::string>(attr_of(attrs, "href")) : std::nullopt;
    }
    void end(std::string_view tag) override {
        if (tag == "title") in_title_ = false;
        if (one_of(tag, kFetchSkip)) skip_ = skip_ > 0 ? skip_ - 1 : 0;
        else if (one_of(tag, kFetchBlock)) parts += "\n";
        if (tag == "a" && href_ && !href_->empty() && href_->starts_with("http") && skip_ == 0) {
            parts += std::format(" ({})", *href_);
            href_.reset();
        }
    }
    void text(std::string_view data) override {
        if (in_title_) title += data;
        else if (skip_ == 0 && parts.size() <= kHtmlMaxEmitBytes) parts += data;
    }

private:
    bool in_title_ = false;
    std::size_t skip_ = 0;
    std::optional<std::string> href_;
};

bool word_or_dash(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

std::size_t ifind(std::string_view hay, std::string_view needle, std::size_t from) {
    if (needle.size() > hay.size()) return std::string_view::npos;
    for (std::size_t i = from; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (std::size_t k = 0; k < needle.size() && ok; ++k) {
            char c = hay[i + k];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
            ok = c == needle[k];
        }
        if (ok) return i;
    }
    return std::string_view::npos;
}

#if ASTRALA_MACOS
// Owns a CoreFoundation object.
class CFOwned {
public:
    explicit CFOwned(CFTypeRef r) noexcept : r_(r) {}
    CFOwned(const CFOwned&) = delete;
    CFOwned& operator=(const CFOwned&) = delete;
    ~CFOwned() {
        if (r_ != nullptr) CFRelease(r_);
    }
    [[nodiscard]] CFTypeRef get() const noexcept { return r_; }

private:
    CFTypeRef r_;
};

std::optional<std::string> cf_decode(std::span<const std::byte> data, std::string_view label) {
    CFOwned name(CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(label.data()),
                                         static_cast<CFIndex>(label.size()), kCFStringEncodingASCII, false));
    if (name.get() == nullptr) return std::nullopt;
    const CFStringEncoding enc = CFStringConvertIANACharSetNameToEncoding(static_cast<CFStringRef>(name.get()));
    if (enc == kCFStringEncodingInvalidId || !CFStringIsEncodingAvailable(enc)) return std::nullopt;
    if (!std::in_range<CFIndex>(data.size())) return std::nullopt;
    // CF's C interface takes UInt8 pointers (documented boundary).
    CFOwned s(CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(data.data()),
                                      static_cast<CFIndex>(data.size()), enc, false));
    const std::string_view raw(reinterpret_cast<const char*>(data.data()), data.size());
    if (s.get() == nullptr) return text::utf8_replace(raw);
    const auto str = static_cast<CFStringRef>(s.get());
    const CFIndex len = CFStringGetLength(str);
    CFIndex need = 0;
    CFStringGetBytes(str, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false, nullptr, 0, &need);
    if (need < 0) return text::utf8_replace(raw);
    std::string out(static_cast<std::size_t>(need), '\0');
    CFIndex got = 0;
    CFStringGetBytes(str, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false, reinterpret_cast<UInt8*>(out.data()), need, &got);
    out.resize(static_cast<std::size_t>(std::max<CFIndex>(got, 0)));
    return out;
}
#else
// ICU converters stand in for CoreFoundation's: the label is looked up by its IANA name (or an ICU alias of it), and
// data that does not convert cleanly falls back to UTF-8 with replacement, as when CF rejects the bytes.
std::optional<std::string> cf_decode(std::span<const std::byte> data, std::string_view label) {
    const std::string name(label);
    UErrorCode st = U_ZERO_ERROR;
    const char* canonical = ucnv_getCanonicalName(name.c_str(), "IANA", &st);
    if (U_FAILURE(st) || canonical == nullptr) return std::nullopt;
    st = U_ZERO_ERROR;
    UConverter* conv = ucnv_open(canonical, &st);
    if (U_FAILURE(st) || conv == nullptr) return std::nullopt;
    const std::unique_ptr<UConverter, decltype(&ucnv_close)> owned(conv, &ucnv_close);
    const std::string_view raw(reinterpret_cast<const char*>(data.data()), data.size());
    if (!std::in_range<std::int32_t>(data.size())) return text::utf8_replace(raw);
    st = U_ZERO_ERROR;
    ucnv_setToUCallBack(conv, UCNV_TO_U_CALLBACK_STOP, nullptr, nullptr, nullptr, &st);
    if (U_FAILURE(st)) return std::nullopt;
    st = U_ZERO_ERROR;   // first pass: the UTF-16 length (and whether the bytes convert at all)
    const std::int32_t need = ucnv_toUChars(conv, nullptr, 0, raw.data(), static_cast<std::int32_t>(raw.size()), &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return text::utf8_replace(raw);
    ucnv_resetToUnicode(conv);
    std::u16string u16(static_cast<std::size_t>(need) + 1, u'\0');
    st = U_ZERO_ERROR;
    const std::int32_t n16 = ucnv_toUChars(conv, u16.data(), static_cast<std::int32_t>(u16.size()), raw.data(),
                                           static_cast<std::int32_t>(raw.size()), &st);
    if (U_FAILURE(st)) return text::utf8_replace(raw);
    std::int32_t n8 = 0;
    st = U_ZERO_ERROR;
    u_strToUTF8(nullptr, 0, &n8, u16.data(), n16, &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return text::utf8_replace(raw);
    std::string out(static_cast<std::size_t>(n8), '\0');
    st = U_ZERO_ERROR;
    u_strToUTF8(out.data(), n8, nullptr, u16.data(), n16, &st);
    if (U_FAILURE(st)) return text::utf8_replace(raw);
    return out;
}
#endif

}   // namespace

Result<ReadableHtml> readable_html(std::string_view utf8, const HtmlLimits& limits) {
    Readable r;
    if (auto st = parse_html(utf8, r, limits); !st && st.error().code == "limit") return std::unexpected(st.error());
    ReadableHtml out;
    const std::string main = tidy(r.main_parts);
    const std::string whole = tidy(r.parts);
    const std::size_t main_n = text::code_points(main);
    const std::size_t whole_n = text::code_points(whole);
    out.text = (main_n > 200 || (main_n > 0 && static_cast<double>(main_n) > static_cast<double>(whole_n) * 0.3)) ? main : whole;
    const std::string title = std::string(text::py_strip(text::collapse_space(r.title)));
    out.title = title.substr(0, text::prefix_bytes(title, kHtmlMaxTitleChars));
    out.links = std::move(r.links);
    out.canonical = std::move(r.canonical);
    out.robots = std::move(r.robots);
    return out;
}

Result<FetchedHtmlText> fetch_html_text(std::string_view utf8, const HtmlLimits& limits) {
    FetchExtractor f;
    if (auto st = parse_html(utf8, f, limits); !st && st.error().code == "limit") return std::unexpected(st.error());
    FetchedHtmlText out;
    out.text = std::string(text::py_strip(blank_lines(squeeze_blanks(f.parts))));
    out.title = std::string(text::py_strip(f.title));
    return out;
}

std::optional<std::string> charset_from_content_type(std::string_view ct) {
    // re.search(r"charset=\"?([\w.:-]+)", ctype, re.I)
    std::size_t at = 0;
    while ((at = ifind(ct, "charset=", at)) != std::string_view::npos) {
        std::size_t i = at + 8;
        if (i < ct.size() && ct[i] == '"') ++i;
        std::size_t j = i;
        while (j < ct.size() && (word_or_dash(ct[j]) || ct[j] == '.' || ct[j] == ':')) ++j;
        if (j > i) return std::string(ct.substr(i, j - i));
        at += 8;
    }
    return std::nullopt;
}

std::optional<std::string> charset_from_meta(std::span<const std::byte> body) {
    // re.search(rb'<meta[^>]+charset=["\']?([\w-]+)', body[:4096], re.I)
    const std::string_view head(reinterpret_cast<const char*>(body.data()), std::min(body.size(), kHtmlMetaCharsetWindow));
    std::size_t at = 0;
    while ((at = ifind(head, "<meta", at)) != std::string_view::npos) {
        const std::size_t close = head.find('>', at + 5);
        const std::string_view tag = head.substr(at + 5, close == std::string_view::npos ? std::string_view::npos : close - at - 5);
        // Greedy [^>]+ : the last charset= in the tag that is followed by a name wins; at least one character first.
        std::vector<std::size_t> hits;
        for (std::size_t p = 1; p + 8 <= tag.size(); ++p)
            if (ifind(tag.substr(p, 8), "charset=", 0) == 0) hits.push_back(p);
        for (auto it = hits.rbegin(); it != hits.rend(); ++it) {
            const std::size_t i = *it + 8;
            if (i < tag.size() && (tag[i] == '"' || tag[i] == '\'')) {
                std::size_t j = i + 1;
                while (j < tag.size() && word_or_dash(tag[j])) ++j;
                if (j > i + 1) return std::string(tag.substr(i + 1, j - i - 1));
            }
            std::size_t j = i;
            while (j < tag.size() && word_or_dash(tag[j])) ++j;
            if (j > i) return std::string(tag.substr(i, j - i));
        }
        at += 5;
    }
    return std::nullopt;
}

std::optional<std::string> decode_charset(std::span<const std::byte> data, std::string_view charset) {
    std::string label = text::ascii_lower(text::py_strip(charset));
    std::ranges::replace(label, '_', '-');
    const std::string_view raw(reinterpret_cast<const char*>(data.data()), data.size());
    if (label == "utf-8" || label == "utf8" || label == "u8" || label == "utf") return text::utf8_replace(raw);
    if (label == "latin-1" || label == "latin1" || label == "iso-8859-1" || label == "iso8859-1" || label == "l1" ||
        label == "8859" || label == "cp819")
        return text::latin1_to_utf8(raw);
    if (label == "cp1252" || label == "windows-1252") return text::cp1252_to_utf8(raw);
    if (label == "ascii" || label == "us-ascii" || label == "646") {
        std::string out;
        for (const char c : raw) {
            if (static_cast<unsigned char>(c) < 0x80) out.push_back(c);
            else text::append_utf8(out, text::kReplacement);
        }
        return out;
    }
    if (label == "utf-16" || label == "utf16") {
        if (raw.size() >= 2 && ((raw[0] == '\xff' && raw[1] == '\xfe') || (raw[0] == '\xfe' && raw[1] == '\xff')))
            return text::utf16_bom_to_utf8(raw);
        return text::utf16_bom_to_utf8(std::string("\xff\xfe") + std::string(raw));   // no mark: little-endian
    }
    if (label.empty()) return std::nullopt;
    return cf_decode(data, label);
}

}   // namespace astrala::docs
