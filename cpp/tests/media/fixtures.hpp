// Fixture access for the media tests (files made by cpp/tests/media/make_fixtures.py).
#pragma once

#include <astrala/media/sniff.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace media_test {

inline std::vector<std::uint8_t> read_file(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

inline std::filesystem::path fixtures() { return ASTRALA_MEDIA_FIXTURES; }
inline std::filesystem::path repo() { return ASTRALA_REPO_ROOT; }
inline std::vector<std::uint8_t> fixture(std::string_view name) { return read_file(fixtures() / name); }

inline std::vector<std::uint8_t> bytes(std::string_view s) { return {s.begin(), s.end()}; }

inline bool contains(const std::vector<std::uint8_t>& hay, std::string_view needle) {
    return std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                       [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); }) != hay.end();
}

// Lines of fixtures/expected.txt whose first word is `key`, split on spaces.
inline std::vector<std::vector<std::string>> expected(std::string_view key) {
    std::ifstream f(fixtures() / "expected.txt");
    std::vector<std::vector<std::string>> out;
    for (std::string line; std::getline(f, line);) {
        std::istringstream in(line);
        std::vector<std::string> words;
        for (std::string w; in >> w;) words.push_back(w);
        if (!words.empty() && words[0] == key) out.push_back(std::move(words));
    }
    return out;
}

inline std::optional<std::string_view> py(const std::string& s) {
    if (s == "None") return std::nullopt;
    return std::string_view(s);
}

}   // namespace media_test
