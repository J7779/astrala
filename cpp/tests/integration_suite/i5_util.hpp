// Small helpers shared by the I5 / I6 conformance ports (test_publish*, test_rules, test_runs_server,
// test_selftools_server, test_studiotest_server, test_threed_*, test_tls, test_videogen_*, test_workspace):
// Python built-ins the tests lean on, and a tiny PNG writer (the Python tests used PIL / zlib for that).
#pragma once

#include <array>
#include <cstdint>
#include <format>
#include <initializer_list>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "kit/kit.hpp"

// Python `assert expr`: fails and leaves the test.
#define PY_ASSERT(expr) ASSERT_MSG(expr, std::string(#expr))

namespace i5 {

using astrala::Json;
using namespace astrala::kit;

// Python list[i]: an IndexError (test failure) instead of reading past the end.
inline const Json& nth(const Json& v, std::size_t i) {
    if (!v.is_array() || i >= v.size()) throw std::runtime_error(std::format("IndexError: index {} of {}", i, v.dump().substr(0, 500)));
    return v[i];
}
inline const Json& last(const Json& v) {
    if (!v.is_array() || v.size() == 0) throw std::runtime_error("IndexError: [-1] of an empty list");
    return v[v.size() - 1];
}
// dict[key]: a KeyError instead of a silent null.
inline const Json& key(const Json& o, std::string_view k) {
    const Json* f = o.find(k);
    if (!f) throw std::runtime_error(std::format("KeyError: '{}' in {}", k, o.dump().substr(0, 500)));
    return *f;
}
// r.headers[name]: a KeyError when the header is missing.
inline std::string hdr(const Response& r, std::string_view name) {
    auto v = r.header(name);
    if (!v) throw std::runtime_error(std::format("KeyError: header '{}'", name));
    return *v;
}
inline bool has(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }
inline bool status_in(int s, std::initializer_list<int> l) {
    for (int x : l)
        if (s == x) return true;
    return false;
}
inline Json user_msg(std::string_view text) { return arr({obj({{"role", Json("user")}, {"content", Json(text)}})}); }
// [x[k] for x in list] as JSON values.
inline Json pluck(const Json& list, std::string_view k) {
    Json out = Json::array();
    for (const auto& x : list.items()) out.push_back(x[k]);
    return out;
}
inline std::set<std::string> str_set(const Json& list, std::string_view k) {
    std::set<std::string> out;
    for (const auto& x : list.items()) out.insert(x[k].is_string() ? x[k].str() : x[k].dump());
    return out;
}
// {"Authorization": f"Bearer {secret}", **extra}
inline std::vector<Header> bearer(std::string_view secret, std::vector<Header> extra = {}) {
    std::vector<Header> h{{"Authorization", std::format("Bearer {}", secret)}};
    for (auto& e : extra) h.push_back(std::move(e));
    return h;
}
// (x.get("content") or "")
inline std::string content_of(const Json& x) { return x["content"].is_string() ? x["content"].str() : std::string(); }

// pytest.mark.real_model: such tests run only in the "real" stage (ASTRALA_REAL_MODEL=1, under the GPU lock), the
// same convention as the other conformance ports.
inline void require_real_model_stage() {
    if (getenv_str("ASTRALA_REAL_MODEL").value_or("") != "1")
        skip("real_model test: set ASTRALA_REAL_MODEL=1 (and hold the GPU lock) to run it");
}

// ---- PNG (stored deflate blocks; enough for decoders, no zlib needed)
inline std::uint32_t crc32(std::string_view d, std::uint32_t c = 0) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t n = 0; n < 256; ++n) {
            std::uint32_t v = n;
            for (int k = 0; k < 8; ++k) v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            t[n] = v;
        }
        return t;
    }();
    c ^= 0xFFFFFFFFu;
    for (char sc : d) { const auto ch = static_cast<unsigned char>(sc); c = table[(c ^ ch) & 0xFF] ^ (c >> 8); }
    return c ^ 0xFFFFFFFFu;
}
inline void be32(std::string& s, std::uint32_t v) {
    for (int i = 3; i >= 0; --i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
inline std::string zlib_stored(std::string_view raw) {
    std::string out("\x78\x01", 2);
    std::size_t pos = 0;
    do {
        const std::size_t n = std::min<std::size_t>(65535, raw.size() - pos);
        const bool final = pos + n == raw.size();
        out.push_back(final ? 1 : 0);
        out.push_back(static_cast<char>(n & 0xFF));
        out.push_back(static_cast<char>(n >> 8));
        out.push_back(static_cast<char>(~n & 0xFF));
        out.push_back(static_cast<char>((~n >> 8) & 0xFF));
        out.append(raw.substr(pos, n));
        pos += n;
    } while (pos < raw.size());
    std::uint32_t a = 1, b = 0;
    for (char sc : raw) {
        const auto ch = static_cast<unsigned char>(sc);
        a = (a + ch) % 65521;
        b = (b + a) % 65521;
    }
    be32(out, (b << 16) | a);
    return out;
}
struct Rgb {
    unsigned char r, g, b;
};
// An RGB PNG of w x h filled with `bg`, with the box [x0, x1) x [y0, y1) painted `fg` (PIL Image.new + paste).
inline std::string png(int w, int h, Rgb bg, Rgb fg = {}, int x0 = 0, int y0 = 0, int x1 = 0, int y1 = 0) {
    std::string raw;
    raw.reserve(static_cast<std::size_t>(h) * (1 + 3 * static_cast<std::size_t>(w)));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);
        for (int x = 0; x < w; ++x) {
            const Rgb c = (x >= x0 && x < x1 && y >= y0 && y < y1) ? fg : bg;
            raw.push_back(static_cast<char>(c.r));
            raw.push_back(static_cast<char>(c.g));
            raw.push_back(static_cast<char>(c.b));
        }
    }
    auto chunk = [](std::string& s, std::string_view type, std::string_view data) {
        be32(s, static_cast<std::uint32_t>(data.size()));
        std::string td(type);
        td.append(data);
        s.append(td);
        be32(s, crc32(td));
    };
    std::string s("\x89PNG\r\n\x1a\n", 8);
    std::string ihdr;
    be32(ihdr, static_cast<std::uint32_t>(w));
    be32(ihdr, static_cast<std::uint32_t>(h));
    ihdr.append(std::string("\x08\x02\x00\x00\x00", 5));
    chunk(s, "IHDR", ihdr);
    chunk(s, "IDAT", zlib_stored(raw));
    chunk(s, "IEND", "");
    return s;
}

}   // namespace i5
