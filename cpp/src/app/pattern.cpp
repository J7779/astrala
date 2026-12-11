// The one place the app library uses the regex engine (textlib, WP-03): Python re.search / re.fullmatch for the
// access policy patterns and the configuration validators.
#include "astrala/textlib/regex.hpp"
#include "internal.hpp"

namespace astrala::app {

PathPattern::PathPattern() = default;
PathPattern::PathPattern(PathPattern&&) noexcept = default;
PathPattern& PathPattern::operator=(PathPattern&&) noexcept = default;
PathPattern::~PathPattern() = default;

Result<PathPattern> PathPattern::compile(std::string_view pattern) {
    auto re = textlib::Regex::compile(pattern);
    if (!re) return std::unexpected(re.error());
    PathPattern p;
    p.regex_ = std::make_unique<textlib::Regex>(std::move(*re));
    return p;
}

bool PathPattern::search(std::string_view text) const {
    auto m = regex_->search(text);
    return m && m->has_value();
}

bool PathPattern::fullmatch(std::string_view text) const {
    auto m = regex_->fullmatch(text);
    return m && m->has_value();
}

}   // namespace astrala::app
