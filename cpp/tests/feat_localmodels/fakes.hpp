// The fake programs of these tests, built from fake_llama.cpp and fake_hub.cpp (src/feat_localmodels/CMakeLists.txt).
#pragma once

#include <string>

#include "astrala/proc/process.hpp"   // the tests start the fakes as child processes

namespace wp05 {

inline std::string fake_llama() { return WP05_FAKE_LLAMA; }   // a llama-server stand-in (modes in fake_llama.cpp)
inline std::string fake_hub() { return WP05_FAKE_HUB; }       // a Hugging Face Hub stand-in (fake_hub.cpp)

}   // namespace wp05
