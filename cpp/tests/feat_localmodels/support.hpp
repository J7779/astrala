// Test helpers for feat_localmodels: scratch folders, file writing, a GGUF builder, a fixed-seed PRNG.
#pragma once

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace wp05 {
namespace fs = std::filesystem;

// A fresh, empty folder under the build's scratch root.
inline fs::path scratch(std::string_view name) {
    fs::path p = fs::path(WP05_SCRATCH) / std::string(name);
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

inline void write(const fs::path& p, std::string_view content) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
}

inline std::string read(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// Little-endian GGUF header writer.
struct Gguf {
    std::string b;
    Gguf& u32(std::uint32_t v) { for (int i = 0; i < 4; ++i) b += static_cast<char>((v >> (8 * i)) & 0xff); return *this; }
    Gguf& u64(std::uint64_t v) { for (int i = 0; i < 8; ++i) b += static_cast<char>((v >> (8 * i)) & 0xff); return *this; }
    Gguf& str(std::string_view s) { u64(s.size()); b += s; return *this; }
    Gguf& head(std::uint64_t kv, std::uint32_t version = 3) { b = "GGUF"; u32(version); u64(0); u64(kv); return *this; }
    Gguf& kv_str(std::string_view k, std::string_view v) { str(k); u32(8); str(v); return *this; }
    Gguf& kv_u32(std::string_view k, std::uint32_t v) { str(k); u32(4); u32(v); return *this; }
};

// xorshift64* with a fixed seed.
struct Rng {
    std::uint64_t s;
    explicit Rng(std::uint64_t seed) : s(seed) {}
    std::uint64_t next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 0x2545F4914F6CDD1DULL;
    }
    std::size_t below(std::size_t n) { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }
};

// Flip / insert / delete 1-4 bytes.
inline std::string mutate(std::string s, Rng& r) {
    const std::size_t edits = 1 + r.below(4);
    for (std::size_t e = 0; e < edits; ++e) {
        switch (r.below(4)) {
            case 0: if (!s.empty()) s[r.below(s.size())] = static_cast<char>(r.next() & 0xff); break;
            case 1: s.insert(s.begin() + static_cast<std::ptrdiff_t>(r.below(s.size() + 1)), static_cast<char>(r.next() & 0xff)); break;
            case 2: if (!s.empty()) s.erase(s.begin() + static_cast<std::ptrdiff_t>(r.below(s.size()))); break;
            default: if (s.size() >= 8) { const auto at = r.below(s.size() - 7); for (int i = 0; i < 8; ++i) s[at + static_cast<std::size_t>(i)] = static_cast<char>(0xff); } break;
        }
    }
    return s;
}

}   // namespace wp05
