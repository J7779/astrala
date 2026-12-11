// Shared helpers for cpp/tests/feat_modelsx.
#pragma once
#include <filesystem>
#include <string>

#include "astrala/base/fs.hpp"
#include "astrala/base/json.hpp"

namespace wp19 {

inline std::filesystem::path repo() { return std::filesystem::weakly_canonical(WP19_REPO_ROOT); }
inline std::filesystem::path scratch(const std::string& name) {
    std::filesystem::path p = std::filesystem::weakly_canonical(WP19_SCRATCH) / name;
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    (void)astrala::fs::create_directories(p, 0700);
    return std::filesystem::canonical(p);
}
inline astrala::Json golden() {
    static const astrala::Json g = [] {
        auto raw = astrala::fs::read_file(std::filesystem::path(WP19_FIXTURES) / "golden.json", 64U << 20U);
        if (!raw) return astrala::Json::object();
        auto j = astrala::Json::parse(*raw);
        return j ? *j : astrala::Json::object();
    }();
    return g;
}
// Python's json.dumps of a value: the comparison ignores nothing but object key order is Python's insertion order.
inline std::string dumps(const astrala::Json& j) { return astrala::python_json_dumps(j); }

}   // namespace wp19
