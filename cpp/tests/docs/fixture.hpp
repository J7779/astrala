// Shared helpers of the docs tests: fixture files, scratch folder, a deterministic PRNG for the mutation loops.
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace docs_test {

inline std::filesystem::path fixtures() { return ASTRALA_DOCS_FIXTURES; }
inline std::filesystem::path scratch() {
    std::filesystem::path p = ASTRALA_DOCS_SCRATCH;
    std::filesystem::create_directories(p);
    return p;
}

inline std::optional<std::string> slurp(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

inline std::string fixture(std::string_view name) { return slurp(fixtures() / name).value_or(std::string()); }
// The input bytes of fixture `name`. A sample whose own name would put a script file in the repository (x.py: no
// Python files in the tree) is stored as <name>.input; the test still extracts it under its original name.
inline std::string input_fixture(std::string_view name) {
    if (auto s = slurp(fixtures() / name)) return *s;
    return slurp(fixtures() / (std::string(name) + ".input")).value_or(std::string());
}

// Value of key=... in <fixture>.meta, or nullopt.
inline std::optional<std::string> meta(std::string_view name, std::string_view key) {
    const auto m = slurp(fixtures() / (std::string(name) + ".meta"));
    if (!m) return std::nullopt;
    std::string_view rest = *m;
    while (!rest.empty()) {
        const auto nl = rest.find('\n');
        const std::string_view line = rest.substr(0, nl);
        if (line.size() > key.size() && line.starts_with(key) && line[key.size()] == '=')
            return std::string(line.substr(key.size() + 1));
        if (nl == std::string_view::npos) break;
        rest.remove_prefix(nl + 1);
    }
    return std::nullopt;
}

inline std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span<const char>(s.data(), s.size())); }

// xorshift64*: fixed seed, same sequence on every run.
class Rng {
public:
    explicit Rng(std::uint64_t seed) : s_(seed | 1) {}
    std::uint64_t next() {
        s_ ^= s_ >> 12;
        s_ ^= s_ << 25;
        s_ ^= s_ >> 27;
        return s_ * 2685821657736338717ull;
    }
    std::size_t below(std::size_t n) { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }

private:
    std::uint64_t s_;
};

// One random edit: flip a bit, overwrite a byte with an interesting value, insert or delete a run of bytes,
// or duplicate a slice. The result is a new string.
inline std::string mutate(std::string s, Rng& rng) {
    static constexpr unsigned char kInteresting[] = {0x00, 0xFF, 0x7F, 0x80, '<', '>', '&', '"', ';', '/', 'P', 'K'};
    const std::size_t edits = 1 + rng.below(4);
    for (std::size_t e = 0; e < edits; ++e) {
        switch (rng.below(5)) {
        case 0:
            if (!s.empty()) s[rng.below(s.size())] ^= static_cast<char>(1u << rng.below(8));
            break;
        case 1:
            if (!s.empty()) s[rng.below(s.size())] = static_cast<char>(kInteresting[rng.below(sizeof kInteresting)]);
            break;
        case 2: {
            const std::size_t at = rng.below(s.size() + 1);
            s.insert(at, std::string(1 + rng.below(8), static_cast<char>(kInteresting[rng.below(sizeof kInteresting)])));
            break;
        }
        case 3:
            if (!s.empty()) {
                const std::size_t at = rng.below(s.size());
                s.erase(at, 1 + rng.below(std::min<std::size_t>(16, s.size() - at)));
            }
            break;
        default:
            if (s.size() > 4) {
                const std::size_t at = rng.below(s.size() - 1);
                const std::size_t len = 1 + rng.below(std::min<std::size_t>(32, s.size() - at - 1));
                s.insert(rng.below(s.size()), s.substr(at, len));
            }
            break;
        }
    }
    return s;
}

}   // namespace docs_test
