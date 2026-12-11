// A strict, bounds-checked reader for the parts of Mach-O files the packager checks (replaces otool/lipo calls of
// tools/build_macapp.py and adds the hardening checks): fat headers, the mach header flags, segments and their
// protections, dylib load commands, LC_RPATH, LC_ID_DYLIB, LC_DYLD_ENVIRONMENT, LC_BUILD_VERSION, the undefined and
// defined symbol names, and the embedded code signature (CodeDirectory flags, entitlements).
//
// Input is untrusted: every offset and size is checked against the buffer before use; counts are limited.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::buildtools::macho {

inline constexpr std::uint32_t kCpuArm64 = 0x0100000C;
inline constexpr std::uint32_t kCpuX86_64 = 0x01000007;
inline constexpr std::uint32_t kFileExecute = 0x2, kFileDylib = 0x6, kFileBundle = 0x8;
inline constexpr std::uint32_t kFlagPie = 0x200000, kFlagAllowStackExecution = 0x20000, kFlagNoHeapExecution = 0x1000000;
inline constexpr std::uint32_t kProtRead = 1, kProtWrite = 2, kProtExecute = 4;
inline constexpr std::uint32_t kCsAdhoc = 0x2, kCsRuntime = 0x10000;

inline constexpr std::size_t kMaxFileBytes = std::size_t{4} << 30;   // 4 GiB
inline constexpr std::uint32_t kMaxLoadCommands = 10'000;
inline constexpr std::uint32_t kMaxFatArchs = 16;
inline constexpr std::uint32_t kMaxSymbols = 4'000'000;
inline constexpr std::uint32_t kMaxBlobs = 64;

enum class DylibKind { load, weak, reexport, upward, lazy };

struct Dylib {
    DylibKind kind = DylibKind::load;
    std::string path;
};

struct Segment {
    std::string name;
    std::uint32_t initprot = 0, maxprot = 0;
};

struct Signature {
    bool present = false;          // LC_CODE_SIGNATURE with a readable SuperBlob
    std::uint32_t cd_flags = 0;    // CodeDirectory flags (CS_ADHOC, CS_RUNTIME, ...)
    std::string entitlements;      // the XML entitlements blob, empty if none
};

struct Slice {
    std::uint32_t cputype = 0;
    std::uint32_t filetype = 0;
    std::uint32_t flags = 0;
    std::vector<Segment> segments;
    std::vector<Dylib> dylibs;
    std::vector<std::string> rpaths;
    std::optional<std::string> id;          // LC_ID_DYLIB
    bool dyld_environment = false;          // LC_DYLD_ENVIRONMENT present
    std::uint32_t minos = 0;                // LC_BUILD_VERSION / LC_VERSION_MIN_MACOSX, xxxx.yy.zz nibbles
    bool stack_protector = false;           // ___stack_chk_guard or ___stack_chk_fail named in the symbol table
    bool python_symbols = false;            // _Py_Initialize / _Py_InitializeEx / _PyRun_SimpleStringFlags named
    bool has_symtab = false;
    Signature signature;

    [[nodiscard]] bool pie() const noexcept { return (flags & kFlagPie) != 0; }
};

struct File {
    bool fat = false;
    std::vector<Slice> slices;
    [[nodiscard]] const Slice* arm64() const noexcept;
};

// True if the first bytes are a Mach-O or fat magic (Java class files, which share 0xCAFEBABE, are told apart by
// the architecture count as otool does).
[[nodiscard]] bool looks_like_macho(std::span<const std::uint8_t> head) noexcept;
// Parses a whole Mach-O or fat file held in memory. Error "invalid" with the reason.
[[nodiscard]] Result<File> parse(std::span<const std::uint8_t> data);
// Maps a file read-only and parses it. Errors: "io", "too_large", "invalid", "not_macho".
[[nodiscard]] Result<File> parse_file(const std::filesystem::path& path);
// True if the file at `path` starts with a Mach-O magic (regular files only, links not followed).
[[nodiscard]] bool is_macho_file(const std::filesystem::path& path) noexcept;
// "X.Y" (or "X.Y.Z" when Z is not 0) of an LC_BUILD_VERSION minos value.
[[nodiscard]] std::string version_text(std::uint32_t v);

}   // namespace astrala::buildtools::macho
