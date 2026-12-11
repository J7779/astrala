// CHECK_MODE(path, bits): fs::get_mode(path) == bits. On Windows the bits are read back from the DACL; Wine does not
// keep the DACLs a program sets (it shows one made from the Unix mode), so under Wine the check is skipped with a
// note and left to the native Windows run.
#pragma once

#include "astrala/base/fs.hpp"
#include "test.hpp"

#if ASTRALA_WINDOWS
#include <windows.h>

#include <cstdio>

namespace astrala_test {
inline bool under_wine() {
    static const bool wine = [] {
        HMODULE nt = ::GetModuleHandleW(L"ntdll.dll");
        const bool w = nt != nullptr && ::GetProcAddress(nt, "wine_get_version") != nullptr;
        if (w) std::fputs("  note: running under Wine; DACL (mode) checks are skipped\n", stderr);
        return w;
    }();
    return wine;
}
}   // namespace astrala_test

#define CHECK_MODE(path, bits)                                                          \
    do {                                                                                \
        if (!astrala_test::under_wine()) CHECK_EQ(astrala::fs::get_mode(path).value_or(0), bits); \
    } while (0)
#else
#define CHECK_MODE(path, bits) CHECK_EQ(astrala::fs::get_mode(path).value_or(0), bits)
#endif
