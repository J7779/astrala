// Info.plist of Astrala.app (build_macapp.py make_info_plist() + plistlib), through CoreFoundation's property list
// reader and writer; and reading values back for the tests.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"

namespace astrala::buildtools {

inline constexpr std::string_view kBundleId = "app.astrala.desktop";
inline constexpr std::string_view kAppName = "Astrala";

// The template (macapp/Info.plist, XML) with the bundle keys of make_info_plist() set. Error "invalid" for a template
// that is not an XML dictionary plist.
[[nodiscard]] Result<std::string> make_info_plist(std::string_view template_xml, std::string_view short_version,
                                                  std::string_view build_version, std::string_view min_macos);
// A top-level string value of a plist, or nullopt.
[[nodiscard]] std::optional<std::string> plist_string(std::string_view plist, std::string_view key);
// A top-level boolean value of a plist, or nullopt.
[[nodiscard]] std::optional<bool> plist_bool(std::string_view plist, std::string_view key);

// build_macapp.py parse_version(): "3.0.0" -> ("3.0.0", "3.0.0"); "3.1" -> ("3.1.0", "3.1.0");
// "3.0.0-beta.2" -> ("3.0.0", "3.0.0.2"). Error "invalid" otherwise.
[[nodiscard]] Result<std::pair<std::string, std::string>> parse_version(std::string_view v);

}   // namespace astrala::buildtools
