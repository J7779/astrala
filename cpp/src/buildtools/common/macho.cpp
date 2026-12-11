// Mach-O reader for astrala-pack (replaces otool -L / -D / lipo -archs of tools/build_macapp.py; adds the header,
// segment, rpath, symbol and code-signature checks). Layouts from Apple's <mach-o/loader.h>, <mach-o/fat.h>,
// <mach-o/nlist.h> and the code-signing blob format (cs_blobs.h); nothing is copied, offsets are spelled out here.
#include "macho.hpp"

#if ASTRALA_WINDOWS
#include "private_file_windows.hpp"
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <array>
#include <format>

namespace astrala::buildtools::macho {
namespace {

using Bytes = std::span<const std::uint8_t>;

constexpr std::uint32_t kMagic64 = 0xFEEDFACF;   // little-endian file: bytes CF FA ED FE
constexpr std::uint32_t kMagic32 = 0xFEEDFACE;
constexpr std::uint32_t kFatMagic = 0xCAFEBABE, kFatMagic64 = 0xCAFEBABF;   // big-endian
constexpr std::size_t kHeader64 = 32;

constexpr std::uint32_t kLcSegment64 = 0x19, kLcLoadDylib = 0xC, kLcIdDylib = 0xD, kLcLoadWeak = 0x80000018,
                        kLcReexport = 0x8000001F, kLcUpward = 0x80000023, kLcLazy = 0x20, kLcRpath = 0x8000001C,
                        kLcDyldEnv = 0x27, kLcBuildVersion = 0x32, kLcVersionMinMac = 0x24, kLcSymtab = 0x2,
                        kLcCodeSignature = 0x1D;
constexpr std::uint32_t kSuperBlob = 0xFADE0CC0, kCodeDirectory = 0xFADE0C02, kEntitlements = 0xFADE7171;
constexpr std::uint32_t kSlotCodeDirectory = 0, kSlotEntitlements = 5;
constexpr std::uint8_t kNTypeMask = 0x0E, kNUndf = 0x0, kNSect = 0xE, kNStab = 0xE0;
constexpr std::size_t kNlist64 = 16;

std::optional<std::uint32_t> le32(Bytes d, std::size_t off) noexcept {
    if (off > d.size() || d.size() - off < 4) return std::nullopt;
    return std::uint32_t{d[off]} | std::uint32_t{d[off + 1]} << 8 | std::uint32_t{d[off + 2]} << 16 | std::uint32_t{d[off + 3]} << 24;
}
std::optional<std::uint32_t> be32(Bytes d, std::size_t off) noexcept {
    if (off > d.size() || d.size() - off < 4) return std::nullopt;
    return std::uint32_t{d[off]} << 24 | std::uint32_t{d[off + 1]} << 16 | std::uint32_t{d[off + 2]} << 8 | std::uint32_t{d[off + 3]};
}
std::optional<std::uint64_t> be64(Bytes d, std::size_t off) noexcept {
    const auto hi = be32(d, off), lo = be32(d, off + 4);
    if (!lo || !hi) return std::nullopt;
    return std::uint64_t{*hi} << 32 | std::uint64_t{*lo};
}

// A sub-span [off, off + len) or nullopt when it does not lie inside d.
std::optional<Bytes> sub(Bytes d, std::uint64_t off, std::uint64_t len) noexcept {
    if (off > d.size() || len > d.size() - off) return std::nullopt;
    return d.subspan(static_cast<std::size_t>(off), static_cast<std::size_t>(len));
}

// NUL-terminated string starting at `off` inside `d` (must terminate inside d).
std::optional<std::string> cstr(Bytes d, std::size_t off) {
    if (off >= d.size()) return std::nullopt;
    std::size_t end = off;
    while (end < d.size() && d[end] != 0) ++end;
    if (end == d.size()) return std::nullopt;
    return std::string(d.begin() + static_cast<std::ptrdiff_t>(off), d.begin() + static_cast<std::ptrdiff_t>(end));
}

Signature parse_signature(Bytes slice, std::uint32_t off, std::uint32_t size) {
    Signature s;
    const auto blob = sub(slice, off, size);
    if (!blob || be32(*blob, 0) != kSuperBlob) return s;
    const auto count = be32(*blob, 8);
    if (!count || *count > kMaxBlobs) return s;
    s.present = true;
    for (std::uint32_t i = 0; i < *count; ++i) {
        const auto type = be32(*blob, 12 + std::size_t{i} * 8);
        const auto boff = be32(*blob, 16 + std::size_t{i} * 8);
        if (!type || !boff) return Signature{};
        const auto magic = be32(*blob, *boff);
        const auto len = be32(*blob, std::size_t{*boff} + 4);
        if (!magic || !len || *len < 8 || !sub(*blob, *boff, *len)) return Signature{};
        if (*type == kSlotCodeDirectory && *magic == kCodeDirectory) {
            const auto flags = be32(*blob, std::size_t{*boff} + 12);
            if (!flags) return Signature{};
            s.cd_flags = *flags;
        } else if (*type == kSlotEntitlements && *magic == kEntitlements) {
            const auto body = sub(*blob, std::uint64_t{*boff} + 8, *len - 8);
            if (body) s.entitlements.assign(body->begin(), body->end());
        }
    }
    return s;
}

Result<Slice> parse_slice(Bytes d) {
    const auto magic = le32(d, 0);
    if (magic == kMagic32) return fail("invalid", "32-bit Mach-O");
    if (magic != kMagic64 || d.size() < kHeader64) return fail("invalid", "not a 64-bit Mach-O");
    Slice s;
    s.cputype = *le32(d, 4);
    s.filetype = *le32(d, 12);
    const std::uint32_t ncmds = *le32(d, 16);
    const std::uint32_t sizeofcmds = *le32(d, 20);
    s.flags = *le32(d, 24);
    if (ncmds > kMaxLoadCommands) return fail("invalid", "too many load commands");
    const auto cmds = sub(d, kHeader64, sizeofcmds);
    if (!cmds) return fail("invalid", "load commands extend past the end of the file");
    std::size_t pos = 0;
    std::optional<std::array<std::uint32_t, 4>> symtab;
    for (std::uint32_t i = 0; i < ncmds; ++i) {
        const auto cmd = le32(*cmds, pos), cmdsize = le32(*cmds, pos + 4);
        if (!cmd || !cmdsize || *cmdsize < 8 || *cmdsize % 8 != 0) return fail("invalid", "malformed load command");
        const auto lc = sub(*cmds, pos, *cmdsize);
        if (!lc) return fail("invalid", "load command extends past the load command area");
        switch (*cmd) {
            case kLcSegment64: {
                if (lc->size() < 72) return fail("invalid", "short segment command");
                std::string name;
                for (std::size_t k = 8; k < 24 && (*lc)[k] != 0; ++k) name += static_cast<char>((*lc)[k]);
                s.segments.push_back({name, *le32(*lc, 60), *le32(*lc, 56)});
                break;
            }
            case kLcLoadDylib: case kLcLoadWeak: case kLcReexport: case kLcUpward: case kLcLazy: case kLcIdDylib: {
                const auto off = le32(*lc, 8);
                if (!off) return fail("invalid", "short dylib command");
                auto name = cstr(*lc, *off);
                if (!name) return fail("invalid", "dylib name not terminated inside its command");
                if (*cmd == kLcIdDylib) {
                    s.id = *name;
                } else {
                    const DylibKind k = *cmd == kLcLoadWeak ? DylibKind::weak : *cmd == kLcReexport ? DylibKind::reexport
                                      : *cmd == kLcUpward   ? DylibKind::upward : *cmd == kLcLazy ? DylibKind::lazy
                                                            : DylibKind::load;
                    s.dylibs.push_back({k, std::move(*name)});
                }
                break;
            }
            case kLcRpath: {
                const auto off = le32(*lc, 8);
                auto path = off ? cstr(*lc, *off) : std::nullopt;
                if (!path) return fail("invalid", "malformed LC_RPATH");
                s.rpaths.push_back(std::move(*path));
                break;
            }
            case kLcDyldEnv: s.dyld_environment = true; break;
            case kLcBuildVersion: {
                const auto v = le32(*lc, 12);
                if (!v) return fail("invalid", "short build version command");
                s.minos = *v;
                break;
            }
            case kLcVersionMinMac: {
                const auto v = le32(*lc, 8);
                if (!v) return fail("invalid", "short version command");
                if (s.minos == 0) s.minos = *v;
                break;
            }
            case kLcSymtab: {
                const auto a = le32(*lc, 8), b = le32(*lc, 12), c = le32(*lc, 16), e = le32(*lc, 20);
                if (!a || !b || !c || !e) return fail("invalid", "short symtab command");
                symtab = std::array<std::uint32_t, 4>{*a, *b, *c, *e};
                break;
            }
            case kLcCodeSignature: {
                const auto off = le32(*lc, 8), size = le32(*lc, 12);
                if (!off || !size) return fail("invalid", "short code signature command");
                s.signature = parse_signature(d, *off, *size);
                break;
            }
            default: break;
        }
        pos += *cmdsize;
    }
    if (symtab) {
        const auto [symoff, nsyms, stroff, strsize] = *symtab;
        if (nsyms > kMaxSymbols) return fail("invalid", "too many symbols");
        const auto syms = sub(d, symoff, std::uint64_t{nsyms} * kNlist64);
        const auto strs = sub(d, stroff, strsize);
        if (!syms || !strs) return fail("invalid", "symbol table outside the file");
        s.has_symtab = true;
        for (std::uint32_t i = 0; i < nsyms; ++i) {
            const std::size_t base = std::size_t{i} * kNlist64;
            const std::uint32_t strx = *le32(*syms, base);
            const std::uint8_t type = (*syms)[base + 4];
            if ((type & kNStab) != 0) continue;
            const std::uint8_t t = type & kNTypeMask;
            if (t != kNUndf && t != kNSect) continue;
            if (strx >= strs->size()) continue;
            const auto name = cstr(*strs, strx);
            if (!name) continue;
            if (*name == "___stack_chk_guard" || *name == "___stack_chk_fail") s.stack_protector = true;
            if (*name == "_Py_Initialize" || *name == "_Py_InitializeEx" || *name == "_PyRun_SimpleStringFlags") {
                s.python_symbols = true;
            }
        }
    }
    return s;
}

}   // namespace

const Slice* File::arm64() const noexcept {
    for (const auto& s : slices) {
        if (s.cputype == kCpuArm64) return &s;
    }
    return nullptr;
}

bool looks_like_macho(std::span<const std::uint8_t> head) noexcept {
    const auto le = le32(head, 0);
    const auto be = be32(head, 0);
    if (!le || !be) return false;
    if (*le == kMagic64 || *le == kMagic32) return true;
    if (*be == kFatMagic || *be == kFatMagic64) {
        // Java class files also start with CAFEBABE; their next word (versions) is >= 45, a fat count is small.
        const auto n = be32(head, 4);
        return n && *n > 0 && *n <= kMaxFatArchs;
    }
    return false;
}

Result<File> parse(std::span<const std::uint8_t> data) {
    if (!looks_like_macho(data)) return fail("not_macho", "not a Mach-O file");
    File f;
    const std::uint32_t be = *be32(data, 0);
    if (be == kFatMagic || be == kFatMagic64) {
        f.fat = true;
        const std::uint32_t n = *be32(data, 4);
        const bool wide = be == kFatMagic64;
        const std::size_t entry = wide ? 32 : 20;
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::size_t at = 8 + std::size_t{i} * entry;
            const auto off = wide ? be64(data, at + 8) : be32(data, at + 8).transform([](std::uint32_t v) { return std::uint64_t{v}; });
            const auto size = wide ? be64(data, at + 16) : be32(data, at + 12).transform([](std::uint32_t v) { return std::uint64_t{v}; });
            if (!off || !size) return fail("invalid", "truncated fat header");
            const auto slice = sub(data, *off, *size);
            if (!slice) return fail("invalid", "fat slice outside the file");
            auto s = parse_slice(*slice);
            if (!s) return std::unexpected(s.error());
            f.slices.push_back(std::move(*s));
        }
        return f;
    }
    auto s = parse_slice(data);
    if (!s) return std::unexpected(s.error());
    f.slices.push_back(std::move(*s));
    return f;
}

#if ASTRALA_WINDOWS
// Windows: the same reads on a HANDLE (no reparse point followed) and a read-only file mapping.
namespace {
class Mapping {
public:
    explicit Mapping(const void* p, std::size_t n) noexcept : p_(p), n_(n) {}
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    ~Mapping() {
        if (p_ != nullptr) ::UnmapViewOfFile(p_);
    }
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept {
        return {static_cast<const std::uint8_t*>(p_), n_};
    }

private:
    const void* p_;
    std::size_t n_;
};
}   // namespace

Result<File> parse_file(const std::filesystem::path& path) {
    winpriv::Handle h(winpriv::open_private(path, winpriv::Open::kRead));
    if (!h.valid()) {
        if (::GetLastError() == ERROR_CANT_ACCESS_FILE) return fail("io", std::format("{} is not a regular file", path.string()));
        return fail("io", std::format("cannot open {}", path.string()));
    }
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(h.get(), &size)) return fail("io", std::format("{} is not a regular file", path.string()));
    if (size.QuadPart <= 0) return fail("not_macho", "empty file");
    if (static_cast<std::uint64_t>(size.QuadPart) > kMaxFileBytes)
        return fail("too_large", std::format("{} is larger than 4 GiB", path.string()));
    const auto n = static_cast<std::size_t>(size.QuadPart);
    winpriv::Handle section(::CreateFileMappingW(h.get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
    if (!section.valid()) return fail("io", std::format("cannot map {}", path.string()));
    const void* p = ::MapViewOfFile(section.get(), FILE_MAP_READ, 0, 0, n);
    if (p == nullptr) return fail("io", std::format("cannot map {}", path.string()));
    const Mapping m(p, n);
    return parse(m.bytes());
}

bool is_macho_file(const std::filesystem::path& path) noexcept {
    winpriv::Handle h(winpriv::open_private(path, winpriv::Open::kRead));
    if (!h.valid()) return false;
    std::array<std::uint8_t, 8> head{};
    const bool ok = winpriv::read_some(h.get(), head.data(), head.size()) == 8;
    return ok && looks_like_macho(head);
}
#else
namespace {
class Mapping {
public:
    Mapping(void* p, std::size_t n) noexcept : p_(p), n_(n) {}
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    ~Mapping() {
        if (p_ != MAP_FAILED && p_ != nullptr) ::munmap(p_, n_);
    }
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept {
        return {static_cast<const std::uint8_t*>(p_), n_};
    }

private:
    void* p_;
    std::size_t n_;
};
}   // namespace

Result<File> parse_file(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return fail("io", std::format("cannot open {}", path.string()));
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return fail("io", std::format("{} is not a regular file", path.string()));
    }
    if (st.st_size <= 0) {
        ::close(fd);
        return fail("not_macho", "empty file");
    }
    if (static_cast<std::uint64_t>(st.st_size) > kMaxFileBytes) {
        ::close(fd);
        return fail("too_large", std::format("{} is larger than 4 GiB", path.string()));
    }
    const auto n = static_cast<std::size_t>(st.st_size);
    void* p = ::mmap(nullptr, n, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) return fail("io", std::format("cannot map {}", path.string()));
    const Mapping m(p, n);
    return parse(m.bytes());
}

bool is_macho_file(const std::filesystem::path& path) noexcept {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st{};
    std::array<std::uint8_t, 8> head{};
    bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && ::read(fd, head.data(), head.size()) == 8;
    ::close(fd);
    return ok && looks_like_macho(head);
}
#endif

std::string version_text(std::uint32_t v) {
    const std::uint32_t major = v >> 16, minor = (v >> 8) & 0xFF, patch = v & 0xFF;
    return patch != 0 ? std::format("{}.{}.{}", major, minor, patch) : std::format("{}.{}", major, minor);
}

}   // namespace astrala::buildtools::macho
