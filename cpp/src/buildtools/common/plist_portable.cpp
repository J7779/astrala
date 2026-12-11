// XML property lists without CoreFoundation (Linux, Windows): the subset the build tools read and write
// (make_info_plist, plist_string, plist_bool). The macOS build uses CoreFoundation (plist.cpp).
//
// Reader: an XML plist (optional <?xml?> declaration, <!DOCTYPE>, comments) whose <plist> element holds one value of
// <dict>, <array>, <string>, <key>, <integer>, <real>, <true/>, <false/>, <date>, <data>. The five predefined XML
// entities and numeric character references are decoded; CDATA, other entities and nesting deeper than kMaxDepth
// are refused. Writer: the layout of CFPropertyListCreateData(kCFPropertyListXMLFormat_v1_0) - the Apple DOCTYPE,
// one tab per level, dictionary keys sorted, &, < and > escaped in text, <dict/> / <array/> when empty.
#include "plist.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

namespace astrala::buildtools {
namespace {

constexpr int kMaxDepth = 64;
constexpr std::size_t kMaxPlistBytes = 4 * 1024 * 1024;

struct Value;
using Dict = std::vector<std::pair<std::string, Value>>;
using Array = std::vector<Value>;

// A scalar keeps its element name and decoded text (string, integer, real, date, data); true/false are bools.
struct Scalar {
    std::string tag;
    std::string text;
};

struct Value {
    std::variant<Scalar, bool, Array, Dict> v;
};

class Parser {
public:
    explicit Parser(std::string_view s) noexcept : s_(s) {}

    std::optional<Value> document() {
        skip_misc();
        if (!starts("<plist")) return std::nullopt;
        auto open = tag_open();
        if (!open) return std::nullopt;
        if (open->self_closing) return std::nullopt;   // an empty plist has no value
        skip_misc();
        auto v = value(0);
        if (!v) return std::nullopt;
        skip_misc();
        if (!close("plist")) return std::nullopt;
        skip_misc();
        if (pos_ != s_.size()) return std::nullopt;
        return v;
    }

private:
    struct Open {
        std::string name;
        bool self_closing = false;
    };

    bool starts(std::string_view p) const noexcept { return s_.substr(pos_).starts_with(p); }

    void skip_ws() noexcept {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' || s_[pos_] == '\r')) ++pos_;
    }

    // Whitespace, comments, the XML declaration and the DOCTYPE (no internal subset).
    void skip_misc() noexcept {
        for (;;) {
            skip_ws();
            std::string_view end;
            if (starts("<?")) end = "?>";
            else if (starts("<!--")) end = "-->";
            else if (starts("<!DOCTYPE")) end = ">";
            else return;
            const auto e = s_.find(end, pos_);
            if (e == std::string_view::npos) {
                pos_ = s_.size();
                bad_ = true;
                return;
            }
            if (end == ">" && s_.substr(pos_, e - pos_).find('[') != std::string_view::npos) bad_ = true;
            pos_ = e + end.size();
        }
    }

    // "<name attr="..." ...>" or ".../>"; attributes are skipped.
    std::optional<Open> tag_open() {
        if (pos_ >= s_.size() || s_[pos_] != '<') return std::nullopt;
        ++pos_;
        const std::size_t start = pos_;
        while (pos_ < s_.size() && ((s_[pos_] >= 'a' && s_[pos_] <= 'z') || (s_[pos_] >= 'A' && s_[pos_] <= 'Z'))) ++pos_;
        Open o{std::string(s_.substr(start, pos_ - start)), false};
        if (o.name.empty()) return std::nullopt;
        char quote = 0;
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (quote != 0) {
                if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '<') {
                return std::nullopt;
            } else if (c == '>') {
                o.self_closing = pos_ > start && s_[pos_ - 1] == '/';
                ++pos_;
                return o;
            }
            ++pos_;
        }
        return std::nullopt;
    }

    bool close(std::string_view name) noexcept {
        skip_ws();
        const std::string want = "</" + std::string(name);
        if (!starts(want)) return false;
        pos_ += want.size();
        skip_ws();
        if (pos_ >= s_.size() || s_[pos_] != '>') return false;
        ++pos_;
        return true;
    }

    static void put_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    // Character data up to the next '<', with entities decoded.
    std::optional<std::string> text() {
        std::string out;
        while (pos_ < s_.size() && s_[pos_] != '<') {
            const char c = s_[pos_];
            if (c != '&') {
                out.push_back(c);
                ++pos_;
                continue;
            }
            const auto semi = s_.find(';', pos_);
            if (semi == std::string_view::npos || semi - pos_ > 12) return std::nullopt;
            const std::string_view ent = s_.substr(pos_ + 1, semi - pos_ - 1);
            pos_ = semi + 1;
            if (ent == "amp") out.push_back('&');
            else if (ent == "lt") out.push_back('<');
            else if (ent == "gt") out.push_back('>');
            else if (ent == "quot") out.push_back('"');
            else if (ent == "apos") out.push_back('\'');
            else if (ent.size() > 1 && ent[0] == '#') {
                std::uint32_t cp = 0;
                const bool hex = ent[1] == 'x' || ent[1] == 'X';
                const std::string_view digits = ent.substr(hex ? 2 : 1);
                const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), cp, hex ? 16 : 10);
                if (digits.empty() || r.ec != std::errc{} || r.ptr != digits.data() + digits.size() || cp == 0 ||
                    cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                    return std::nullopt;
                put_utf8(out, cp);
            } else {
                return std::nullopt;
            }
        }
        return out;
    }

    std::optional<Value> value(int depth) {
        if (depth > kMaxDepth || bad_) return std::nullopt;
        skip_misc();
        auto open = tag_open();
        if (!open) return std::nullopt;
        const std::string& n = open->name;
        if (n == "true" || n == "false") {
            if (!open->self_closing && !close(n)) return std::nullopt;
            return Value{n == "true"};
        }
        if (n == "dict") {
            Dict d;
            if (open->self_closing) return Value{std::move(d)};
            for (;;) {
                skip_misc();
                if (starts("</")) break;
                auto k = tag_open();
                if (!k || k->name != "key") return std::nullopt;
                std::string key;
                if (!k->self_closing) {
                    auto t = text();
                    if (!t || !close("key")) return std::nullopt;
                    key = std::move(*t);
                }
                auto v = value(depth + 1);
                if (!v) return std::nullopt;
                auto same = std::ranges::find_if(d, [&](const auto& kv) { return kv.first == key; });
                if (same != d.end()) same->second = std::move(*v);   // a repeated key: the last one wins
                else d.emplace_back(std::move(key), std::move(*v));
            }
            if (!close("dict")) return std::nullopt;
            return Value{std::move(d)};
        }
        if (n == "array") {
            Array a;
            if (open->self_closing) return Value{std::move(a)};
            for (;;) {
                skip_misc();
                if (starts("</")) break;
                auto v = value(depth + 1);
                if (!v) return std::nullopt;
                a.push_back(std::move(*v));
            }
            if (!close("array")) return std::nullopt;
            return Value{std::move(a)};
        }
        if (n == "string" || n == "integer" || n == "real" || n == "date" || n == "data") {
            if (open->self_closing) return Value{Scalar{n, {}}};
            auto t = text();
            if (!t || !close(n)) return std::nullopt;
            return Value{Scalar{n, std::move(*t)}};
        }
        return std::nullopt;
    }

    std::string_view s_;
    std::size_t pos_ = 0;
    bool bad_ = false;
};

std::optional<Value> read_plist(std::string_view text) {
    if (text.size() > kMaxPlistBytes) return std::nullopt;
    return Parser(text).document();
}

void escape(std::string& out, std::string_view s) {
    for (const char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out.push_back(c);
    }
}

void write_value(std::string& out, const Value& v, int depth) {
    const std::string indent(static_cast<std::size_t>(depth), '\t');
    out += indent;
    if (const auto* b = std::get_if<bool>(&v.v)) {
        out += *b ? "<true/>\n" : "<false/>\n";
    } else if (const auto* s = std::get_if<Scalar>(&v.v)) {
        out += "<" + s->tag + ">";
        escape(out, s->text);
        out += "</" + s->tag + ">\n";
    } else if (const auto* a = std::get_if<Array>(&v.v)) {
        if (a->empty()) {
            out += "<array/>\n";
            return;
        }
        out += "<array>\n";
        for (const auto& item : *a) write_value(out, item, depth + 1);
        out += indent + "</array>\n";
    } else if (const auto* d = std::get_if<Dict>(&v.v)) {
        if (d->empty()) {
            out += "<dict/>\n";
            return;
        }
        std::vector<const std::pair<std::string, Value>*> sorted;
        sorted.reserve(d->size());
        for (const auto& kv : *d) sorted.push_back(&kv);
        std::ranges::sort(sorted, [](const auto* x, const auto* y) { return x->first < y->first; });
        out += "<dict>\n";
        for (const auto* kv : sorted) {
            out += indent + "\t<key>";
            escape(out, kv->first);
            out += "</key>\n";
            write_value(out, kv->second, depth + 1);
        }
        out += indent + "</dict>\n";
    }
}

const Value* lookup(const std::optional<Value>& root, std::string_view key) {
    if (!root) return nullptr;
    const auto* d = std::get_if<Dict>(&root->v);
    if (d == nullptr) return nullptr;
    for (const auto& kv : *d)
        if (kv.first == key) return &kv.second;
    return nullptr;
}

void set(Dict& d, std::string_view key, Value v) {
    for (auto& kv : d) {
        if (kv.first == key) {
            kv.second = std::move(v);
            return;
        }
    }
    d.emplace_back(std::string(key), std::move(v));
}

}   // namespace

Result<std::string> make_info_plist(std::string_view template_xml, std::string_view short_version,
                                    std::string_view build_version, std::string_view min_macos) {
    auto root = read_plist(template_xml);
    Dict* dict = root ? std::get_if<Dict>(&root->v) : nullptr;
    if (dict == nullptr) return fail("invalid", "Info.plist template is not a dictionary");
    auto set_string = [&](std::string_view key, std::string_view value) {
        set(*dict, key, Value{Scalar{"string", std::string(value)}});
    };
    set_string("CFBundleIdentifier", kBundleId);
    set_string("CFBundleName", kAppName);
    set_string("CFBundleDisplayName", kAppName);
    set_string("CFBundleExecutable", kAppName);
    set_string("CFBundlePackageType", "APPL");
    set_string("CFBundleShortVersionString", short_version);
    set_string("CFBundleVersion", build_version);
    set_string("CFBundleIconFile", kAppName);
    set_string("LSMinimumSystemVersion", min_macos);
    set(*dict, "LSUIElement", Value{true});
    set(*dict, "LSArchitecturePriority", Value{Array{Value{Scalar{"string", "arm64"}}}});
    std::string out =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n";
    write_value(out, *root, 0);
    out += "</plist>\n";
    return out;
}

std::optional<std::string> plist_string(std::string_view plist, std::string_view key) {
    const auto root = read_plist(plist);
    const Value* v = lookup(root, key);
    const auto* s = v != nullptr ? std::get_if<Scalar>(&v->v) : nullptr;
    if (s == nullptr || s->tag != "string") return std::nullopt;
    return s->text;
}

std::optional<bool> plist_bool(std::string_view plist, std::string_view key) {
    const auto root = read_plist(plist);
    const Value* v = lookup(root, key);
    const auto* b = v != nullptr ? std::get_if<bool>(&v->v) : nullptr;
    if (b == nullptr) return std::nullopt;
    return *b;
}

}   // namespace astrala::buildtools
