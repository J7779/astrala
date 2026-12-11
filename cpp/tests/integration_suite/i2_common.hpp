// Shared helpers of the I2 conformance ports (tests/integration/test_chatcore.py ... test_imagegen_server.py):
// small replacements for Python standard-library pieces those tests use (zipfile, html.parser, struct, base64).
// Test code only.
#pragma once

#include <zlib.h>

#include <cctype>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kit/kit.hpp"

namespace i2 {

using namespace astrala::kit;
using astrala::Json;

// The real_model tests (pytest -m real_model) run only when asked: run_all.sh runs them in their own stage.
inline void require_real_model_stage() {
    if (getenv_str("ASTRALA_REAL_MODEL").value_or("") != "1")
        skip("real_model test: set ASTRALA_REAL_MODEL=1 (and hold the GPU lock) to run it");
}

// [x[key] for x in list] as strings.
inline std::vector<std::string> col(const Json& list, std::string_view key = "id") { return ids(list, key); }

inline bool has(const std::vector<std::string>& v, std::string_view s) {
    for (const auto& x : v)
        if (x == s) return true;
    return false;
}

inline bool icontains(std::string_view hay, std::string_view needle) {
    std::string h(hay), n(needle);
    for (auto& c : h) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (auto& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return h.find(n) != std::string::npos;
}

inline bool starts_with(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }
inline bool ends_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.substr(s.size() - p.size()) == p;
}

inline std::string join(const std::vector<std::string>& v, std::string_view sep = "; ") {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) out += (i ? std::string(sep) : "") + v[i];
    return out;
}

inline std::string dump_events(const std::vector<Json>& v) {
    Json a = Json::array();
    for (const auto& e : v) a.push_back(e);
    return a.dump();
}

// ------------------------------------------------------------------ zipfile

inline void put16(std::string& s, std::uint32_t v) {
    s += static_cast<char>(v & 0xff);
    s += static_cast<char>((v >> 8) & 0xff);
}
inline void put32(std::string& s, std::uint32_t v) {
    put16(s, v & 0xffff);
    put16(s, v >> 16);
}
inline std::uint32_t get16(std::string_view s, std::size_t at) {
    if (at + 2 > s.size()) throw std::runtime_error("zip: truncated");
    return static_cast<unsigned char>(s[at]) | (static_cast<std::uint32_t>(static_cast<unsigned char>(s[at + 1])) << 8);
}
inline std::uint32_t get32(std::string_view s, std::size_t at) { return get16(s, at) | (get16(s, at + 2) << 16); }

// zipfile.ZipFile(buf, "w") + writestr(name, data) (ZIP_STORED, as Python's default).
inline std::string zip_stored(const std::vector<std::pair<std::string, std::string>>& files) {
    std::string out, cd;
    for (const auto& [name, data] : files) {
        const auto crc = static_cast<std::uint32_t>(
            crc32(0, reinterpret_cast<const Bytef*>(data.data()), static_cast<uInt>(data.size())));
        const auto off = static_cast<std::uint32_t>(out.size());
        put32(out, 0x04034b50); put16(out, 20); put16(out, 0); put16(out, 0); put16(out, 0); put16(out, 0x21);
        put32(out, crc); put32(out, static_cast<std::uint32_t>(data.size())); put32(out, static_cast<std::uint32_t>(data.size()));
        put16(out, static_cast<std::uint32_t>(name.size())); put16(out, 0);
        out += name;
        out += data;
        put32(cd, 0x02014b50); put16(cd, 20); put16(cd, 20); put16(cd, 0); put16(cd, 0); put16(cd, 0); put16(cd, 0x21);
        put32(cd, crc); put32(cd, static_cast<std::uint32_t>(data.size())); put32(cd, static_cast<std::uint32_t>(data.size()));
        put16(cd, static_cast<std::uint32_t>(name.size())); put16(cd, 0); put16(cd, 0); put16(cd, 0); put16(cd, 0);
        put32(cd, 0); put32(cd, off);
        cd += name;
    }
    const auto cd_off = static_cast<std::uint32_t>(out.size());
    out += cd;
    put32(out, 0x06054b50); put16(out, 0); put16(out, 0);
    put16(out, static_cast<std::uint32_t>(files.size())); put16(out, static_cast<std::uint32_t>(files.size()));
    put32(out, static_cast<std::uint32_t>(cd.size())); put32(out, cd_off); put16(out, 0);
    return out;
}

// zipfile.ZipFile(io.BytesIO(blob)): names and read() for stored and deflated members. Throws on a bad archive.
class ZipReader {
public:
    explicit ZipReader(std::string blob) : blob_(std::move(blob)) {
        const std::string_view b = blob_;
        if (b.size() < 22) throw std::runtime_error("zip: too small");
        std::size_t eocd = std::string_view::npos;
        for (std::size_t i = b.size() - 22 + 1; i-- > 0 && b.size() - i < 66000;)
            if (get32(b, i) == 0x06054b50) { eocd = i; break; }
        if (eocd == std::string_view::npos) throw std::runtime_error("zip: no end of central directory");
        const std::size_t count = get16(b, eocd + 10);
        std::size_t p = get32(b, eocd + 16);
        for (std::size_t k = 0; k < count; ++k) {
            if (get32(b, p) != 0x02014b50) throw std::runtime_error("zip: bad central entry");
            Entry e;
            e.method = get16(b, p + 10);
            e.csize = get32(b, p + 20);
            e.usize = get32(b, p + 24);
            const std::size_t nlen = get16(b, p + 28), elen = get16(b, p + 30), clen = get16(b, p + 32);
            e.local = get32(b, p + 42);
            if (p + 46 + nlen > b.size()) throw std::runtime_error("zip: truncated name");
            e.name = std::string(b.substr(p + 46, nlen));
            entries_.push_back(std::move(e));
            p += 46 + nlen + elen + clen;
        }
    }
    [[nodiscard]] std::vector<std::string> namelist() const {
        std::vector<std::string> v;
        for (const auto& e : entries_) v.push_back(e.name);
        return v;
    }
    [[nodiscard]] std::string read(std::string_view name) const {
        for (const auto& e : entries_) {
            if (e.name != name) continue;
            const std::string_view b = blob_;
            if (get32(b, e.local) != 0x04034b50) throw std::runtime_error("zip: bad local header");
            const std::size_t start = e.local + 30 + get16(b, e.local + 26) + get16(b, e.local + 28);
            if (start + e.csize > b.size()) throw std::runtime_error("zip: truncated data");
            const std::string_view raw = b.substr(start, e.csize);
            if (e.method == 0) return std::string(raw);
            if (e.method != 8) throw std::runtime_error("zip: unsupported method");
            if (e.usize > 512u * 1024u * 1024u) throw std::runtime_error("zip: member too large");
            std::string out(e.usize, '\0');
            z_stream zs{};
            if (inflateInit2(&zs, -15) != Z_OK) throw std::runtime_error("zip: inflateInit2");
            zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(raw.data()));
            zs.avail_in = static_cast<uInt>(raw.size());
            zs.next_out = reinterpret_cast<Bytef*>(out.data());
            zs.avail_out = static_cast<uInt>(out.size());
            const int rc = inflate(&zs, Z_FINISH);
            inflateEnd(&zs);
            if (rc != Z_STREAM_END) throw std::runtime_error("zip: inflate failed");
            return out;
        }
        throw std::runtime_error("zip: no member " + std::string(name));
    }

private:
    struct Entry {
        std::string name;
        std::uint32_t method = 0, csize = 0, usize = 0, local = 0;
    };
    std::string blob_;
    std::vector<Entry> entries_;
};

// ------------------------------------------------------------------ html.parser (start tags only)

struct StartTag {
    std::string tag;
    std::vector<std::pair<std::string, std::optional<std::string>>> attrs;
};

inline std::string html_unescape(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out += s[i]; continue; }
        const auto semi = s.find(';', i);
        if (semi == std::string_view::npos || semi - i > 10) { out += s[i]; continue; }
        const std::string_view ent = s.substr(i + 1, semi - i - 1);
        long cp = -1;
        if (ent == "amp") cp = '&';
        else if (ent == "lt") cp = '<';
        else if (ent == "gt") cp = '>';
        else if (ent == "quot") cp = '"';
        else if (ent == "apos") cp = '\'';
        else if (!ent.empty() && ent[0] == '#') {
            try {
                cp = (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) ? std::stol(std::string(ent.substr(2)), nullptr, 16)
                                                                           : std::stol(std::string(ent.substr(1)));
            } catch (...) { cp = -1; }
        }
        if (cp < 0 || cp > 0x10FFFF) { out += s[i]; continue; }
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F));
        }
        i = semi;
    }
    return out;
}

// Every start tag of an HTML document as html.parser.HTMLParser.handle_starttag sees it (lower-case names, attribute
// values unescaped, None for a bare attribute; <script>/<style> content is text, not markup).
inline std::vector<StartTag> start_tags(std::string_view d) {
    std::vector<StartTag> out;
    auto lower = [](std::string s) {
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    std::size_t i = 0;
    while ((i = d.find('<', i)) != std::string_view::npos) {
        if (d.substr(i, 4) == "<!--") {
            const auto e = d.find("-->", i + 4);
            i = e == std::string_view::npos ? d.size() : e + 3;
            continue;
        }
        if (i + 1 >= d.size()) break;
        const char c = d[i + 1];
        if (c == '!' || c == '?' || c == '/') {
            const auto e = d.find('>', i);
            i = e == std::string_view::npos ? d.size() : e + 1;
            continue;
        }
        if (!std::isalpha(static_cast<unsigned char>(c))) { ++i; continue; }
        std::size_t p = i + 1;
        while (p < d.size() && !std::isspace(static_cast<unsigned char>(d[p])) && d[p] != '>' && d[p] != '/') ++p;
        StartTag t;
        t.tag = lower(std::string(d.substr(i + 1, p - i - 1)));
        while (p < d.size() && d[p] != '>') {
            while (p < d.size() && (std::isspace(static_cast<unsigned char>(d[p])) || d[p] == '/')) ++p;
            if (p >= d.size() || d[p] == '>') break;
            const std::size_t ns = p;
            while (p < d.size() && !std::isspace(static_cast<unsigned char>(d[p])) && d[p] != '=' && d[p] != '>' &&
                   !(d[p] == '/' && p + 1 < d.size() && d[p + 1] == '>'))
                ++p;
            std::string name = lower(std::string(d.substr(ns, p - ns)));
            while (p < d.size() && std::isspace(static_cast<unsigned char>(d[p]))) ++p;
            std::optional<std::string> value;
            if (p < d.size() && d[p] == '=') {
                ++p;
                while (p < d.size() && std::isspace(static_cast<unsigned char>(d[p]))) ++p;
                if (p < d.size() && (d[p] == '"' || d[p] == '\'')) {
                    const char q = d[p];
                    const auto e = d.find(q, p + 1);
                    const std::size_t end = e == std::string_view::npos ? d.size() : e;
                    value = html_unescape(d.substr(p + 1, end - p - 1));
                    p = end + 1;
                } else {
                    const std::size_t vs = p;
                    while (p < d.size() && !std::isspace(static_cast<unsigned char>(d[p])) && d[p] != '>') ++p;
                    value = html_unescape(d.substr(vs, p - vs));
                }
            }
            if (!name.empty()) t.attrs.emplace_back(std::move(name), std::move(value));
        }
        i = p < d.size() ? p + 1 : d.size();
        const bool cdata = t.tag == "script" || t.tag == "style";
        const std::string closing = "</" + t.tag;
        out.push_back(std::move(t));
        if (cdata) {
            std::string low = lower(std::string(d.substr(i)));
            const auto e = low.find(closing);
            i = e == std::string::npos ? d.size() : i + e;
        }
    }
    return out;
}

// ------------------------------------------------------------------ misc

inline std::string b64decode(std::string_view in) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::string out;
    int buf = 0, bits = 0;
    for (char c : in) {
        if (c == '=') break;
        const int v = val(c);
        if (v < 0) continue;
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((buf >> bits) & 0xff);
        }
    }
    return out;
}

inline std::uint32_t be32(std::string_view s, std::size_t at) {
    if (at + 4 > s.size()) throw std::runtime_error("be32: truncated");
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(s[at])) << 24) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(s[at + 1])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(s[at + 2])) << 8) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(s[at + 3]));
}

inline const std::string PNG_SIG = std::string("\x89PNG\r\n\x1a\n", 8);

}   // namespace i2
