// Shared helpers for the crypto tests.
#pragma once

#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/codec.hpp"

namespace astrala::crypto::testutil {

inline Bytes hex(std::string_view h) {
    std::string clean;
    for (const char c : h) if (c != ' ' && c != '\n') clean.push_back(c);
    auto r = codec::hex_decode(clean);
    return r ? *r : Bytes{};
}
template <class R>
std::string tohex(const R& r) { return codec::hex_encode(ByteView(r)); }

// Deterministic PRNG for the mutation loops (splitmix64; not cryptographic).
struct Prng {
    std::uint64_t s;
    std::uint64_t next() {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    std::size_t below(std::size_t n) { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }
};

// One random edit (flip / insert / delete / overwrite) of `s`.
inline std::string mutate(std::string s, Prng& rng) {
    const std::size_t edits = 1 + rng.below(4);
    for (std::size_t e = 0; e < edits; ++e) {
        switch (rng.below(4)) {
        case 0:
            if (!s.empty()) s[rng.below(s.size())] ^= static_cast<char>(1u << rng.below(8));
            break;
        case 1: s.insert(s.begin() + static_cast<std::ptrdiff_t>(rng.below(s.size() + 1)), static_cast<char>(rng.next() & 0xFF)); break;
        case 2:
            if (!s.empty()) s.erase(rng.below(s.size()), 1 + rng.below(3));
            break;
        default:
            if (!s.empty()) s[rng.below(s.size())] = static_cast<char>(rng.next() & 0xFF);
            break;
        }
    }
    return s;
}

inline std::string read_fixture(std::string_view name) {
    std::ifstream f(std::string(ASTRALA_CRYPTO_FIXTURES) + "/" + std::string(name), std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Lines of a fixture split on '\n', each line split on '\t'.
inline std::vector<std::vector<std::string>> read_tsv(std::string_view name) {
    std::vector<std::vector<std::string>> rows;
    std::istringstream in(read_fixture(name));
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> cols;
        std::size_t start = 0;
        for (;;) {
            const auto tab = line.find('\t', start);
            cols.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
            if (tab == std::string::npos) break;
            start = tab + 1;
        }
        rows.push_back(std::move(cols));
    }
    return rows;
}

}   // namespace astrala::crypto::testutil
