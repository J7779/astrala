// The application's name and version: the one place the C++ build defines them (astrala/__init__.py:
// __version__, NAME, TAGLINE). The conformance package (WP-26) checks they agree with the Python file.
#pragma once

#include <string_view>

namespace astrala::app {

inline constexpr std::string_view kVersion = "3.0.0";
inline constexpr std::string_view kAppName = "Astrala";
inline constexpr std::string_view kTagline = "Local models, charted by starlight";
// server.py DEFAULT_MODEL: what /api/status reports when the model manager names none.
inline constexpr std::string_view kDefaultModel = "mlx::lmstudio-community/Qwen4-35B-A3B-MLX-4bit";

}   // namespace astrala::app
