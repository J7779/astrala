// ZIP reader and writer from PKWARE APPNOTE 6.3.10; behaviour checked against CPython 3.14 Lib/zipfile (name
// decoding, zip64 extra, Info-ZIP unicode path, prepended data) and astrala/extract.py, astrala/dataops.py
// (caps, ratio, refused member kinds), astrala/features/workspace.py and astrala/engines.py (unsafe names, links).
#define ZLIB_CONST
#include "astrala/docs/zip.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#if ASTRALA_WINDOWS
#include <windows.h>
// windows.h first.
#include <io.h>

#include "astrala/base/fs.hpp"
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <ctime>
#include <format>
#include <limits>
#include <utility>

#include "text_util.hpp"

namespace astrala::docs {

namespace {

// File types in the Unix mode of a member's external attributes (the S_IF* values; the same on every system that
// writes them, so spelled out here rather than taken from <sys/stat.h>, which on Windows lacks some).
constexpr std::uint32_t kUnixFifo = 0010000;
constexpr std::uint32_t kUnixChar = 0020000;
constexpr std::uint32_t kUnixBlock = 0060000;
constexpr std::uint32_t kUnixLink = 0120000;
constexpr std::uint32_t kUnixSocket = 0140000;

#if ASTRALA_WINDOWS
// pread / pwrite on a C runtime descriptor: ReadFile / WriteFile at an explicit offset (OVERLAPPED on a synchronous
// handle). -1 on error, 0 at the end of the file.
HANDLE os_handle(int fd) noexcept { return reinterpret_cast<HANDLE>(::_get_osfhandle(fd)); }

std::string utf8_name(const std::filesystem::path& p) {
    const std::u8string u = p.filename().u8string();
    return {u.begin(), u.end()};
}

ssize_t pread_fd(int fd, void* buf, std::size_t n, std::uint64_t off) noexcept {
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(off & 0xFFFFFFFFU);
    ov.OffsetHigh = static_cast<DWORD>(off >> 32);
    DWORD got = 0;
    if (::ReadFile(os_handle(fd), buf, static_cast<DWORD>(std::min<std::size_t>(n, 1U << 30)), &got, &ov) == FALSE) {
        return ::GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
    }
    return static_cast<ssize_t>(got);
}

ssize_t pwrite_fd(int fd, const void* buf, std::size_t n, std::uint64_t off) noexcept {
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(off & 0xFFFFFFFFU);
    ov.OffsetHigh = static_cast<DWORD>(off >> 32);
    DWORD put = 0;
    if (::WriteFile(os_handle(fd), buf, static_cast<DWORD>(std::min<std::size_t>(n, 1U << 30)), &put, &ov) == FALSE) return -1;
    return static_cast<ssize_t>(put);
}
#endif

constexpr std::uint32_t kSigLocal = 0x04034b50;
constexpr std::uint32_t kSigCentral = 0x02014b50;
constexpr std::uint32_t kSigEnd = 0x06054b50;
constexpr std::uint32_t kSigEnd64 = 0x06064b50;
constexpr std::uint32_t kSigLocator64 = 0x07064b50;
constexpr std::size_t kEndSize = 22;
constexpr std::size_t kEnd64Size = 56;
constexpr std::size_t kLocatorSize = 20;
constexpr std::size_t kCentralSize = 46;
constexpr std::size_t kLocalSize = 30;
constexpr std::size_t kMaxComment = 65535;
constexpr std::uint64_t kMaxCentralDirectory = 256ull * 1024 * 1024;
constexpr std::uint32_t kMax32 = 0xFFFFFFFFu;
constexpr std::uint16_t kFlagEncrypted = 0x0001;
constexpr std::uint16_t kFlagPatched = 0x0020;
constexpr std::uint16_t kFlagStrong = 0x0040;
constexpr std::uint16_t kFlagUtf8 = 0x0800;
constexpr std::uint16_t kFlagMaskedHeader = 0x2000;

std::unexpected<Error> damaged(std::string m) { return fail("damaged", std::move(m), 422); }
std::unexpected<Error> limit(std::string m) { return fail("limit", std::move(m), 413); }
std::unexpected<Error> unsupported(std::string m) { return fail("unsupported", std::move(m), 415); }
std::unexpected<Error> unsafe(std::string m) { return fail("unsafe", std::move(m), 422); }

std::uint16_t u16(std::span<const std::byte> b, std::size_t at) noexcept {
    return static_cast<std::uint16_t>(std::to_integer<unsigned>(b[at]) | (std::to_integer<unsigned>(b[at + 1]) << 8));
}
std::uint32_t u32(std::span<const std::byte> b, std::size_t at) noexcept {
    return static_cast<std::uint32_t>(u16(b, at)) | (static_cast<std::uint32_t>(u16(b, at + 2)) << 16);
}
std::uint64_t u64(std::span<const std::byte> b, std::size_t at) noexcept {
    return static_cast<std::uint64_t>(u32(b, at)) | (static_cast<std::uint64_t>(u32(b, at + 4)) << 32);
}

std::string_view as_view(std::span<const std::byte> b) noexcept {
    // Documented C++ boundary: std::byte and char have the same representation.
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}

std::string short_name(std::string_view n) {
    return std::string(n.substr(0, text::prefix_bytes(n, 80)));
}

// Owns a file descriptor.
class Fd {
public:
    explicit Fd(int fd = -1) noexcept : fd_(fd) {}
    Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    Fd& operator=(Fd&& o) noexcept {
        if (this != &o) {
            reset();
            fd_ = std::exchange(o.fd_, -1);
        }
        return *this;
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { reset(); }
    [[nodiscard]] int get() const noexcept { return fd_; }
    int release_close() noexcept {
        const int r = fd_ >= 0 ? ::close(fd_) : 0;
        fd_ = -1;
        return r;
    }
    void reset() noexcept {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
    }

private:
    int fd_;
};

// Owns a zlib stream (inflate or deflate).
class ZStream {
public:
    enum class Kind { inflate, deflate };
    ZStream() = default;
    ZStream(const ZStream&) = delete;
    ZStream& operator=(const ZStream&) = delete;
    ~ZStream() { end(); }
    [[nodiscard]] bool init_inflate(int window_bits) noexcept {
        end();
        if (inflateInit2(&z_, window_bits) != Z_OK) return false;
        kind_ = Kind::inflate;
        live_ = true;
        return true;
    }
    [[nodiscard]] bool init_deflate(int level, int window_bits) noexcept {
        end();
        if (deflateInit2(&z_, level, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
        kind_ = Kind::deflate;
        live_ = true;
        return true;
    }
    void end() noexcept {
        if (!live_) return;
        if (kind_ == Kind::inflate) inflateEnd(&z_);
        else deflateEnd(&z_);
        live_ = false;
        z_ = z_stream{};
    }
    z_stream* operator->() noexcept { return &z_; }
    z_stream* get() noexcept { return &z_; }

private:
    z_stream z_{};
    Kind kind_ = Kind::inflate;
    bool live_ = false;
};

// zlib's C interface takes unsigned char pointers (documented boundary).
const Bytef* zin(std::span<const std::byte> b) noexcept { return reinterpret_cast<const Bytef*>(b.data()); }
Bytef* zout(std::span<std::byte> b) noexcept { return reinterpret_cast<Bytef*>(b.data()); }

void put16(std::string& o, std::uint16_t v) {
    o.push_back(static_cast<char>(v & 0xFF));
    o.push_back(static_cast<char>(v >> 8));
}
void put32(std::string& o, std::uint32_t v) {
    put16(o, static_cast<std::uint16_t>(v & 0xFFFF));
    put16(o, static_cast<std::uint16_t>(v >> 16));
}
void put64(std::string& o, std::uint64_t v) {
    put32(o, static_cast<std::uint32_t>(v & 0xFFFFFFFFu));
    put32(o, static_cast<std::uint32_t>(v >> 32));
}

bool is_ascii(std::string_view s) noexcept {
    return std::ranges::all_of(s, [](char c) { return static_cast<unsigned char>(c) < 0x80; });
}

}   // namespace

// ------------------------------------------------------------------ sources

class ZipSource {
public:
    ZipSource() = default;
    ZipSource(const ZipSource&) = delete;
    ZipSource& operator=(const ZipSource&) = delete;
    virtual ~ZipSource() = default;
    [[nodiscard]] virtual std::uint64_t size() const noexcept = 0;
    // Fills `out` from offset `at` completely or fails.
    [[nodiscard]] virtual Status read_at(std::uint64_t at, std::span<std::byte> out) const = 0;
};

namespace {

class MemorySource final : public ZipSource {
public:
    explicit MemorySource(std::span<const std::byte> d) noexcept : d_(d) {}
    std::uint64_t size() const noexcept override { return d_.size(); }
    Status read_at(std::uint64_t at, std::span<std::byte> out) const override {
        if (at > d_.size() || out.size() > d_.size() - at) return damaged("The archive is truncated.");
        std::ranges::copy(d_.subspan(static_cast<std::size_t>(at), out.size()), out.begin());
        return {};
    }

private:
    std::span<const std::byte> d_;
};

class FileSource final : public ZipSource {
public:
    FileSource(Fd fd, std::uint64_t size) noexcept : fd_(std::move(fd)), size_(size) {}
    std::uint64_t size() const noexcept override { return size_; }
    Status read_at(std::uint64_t at, std::span<std::byte> out) const override {
        if (at > size_ || out.size() > size_ - at) return damaged("The archive is truncated.");
        std::size_t done = 0;
        while (done < out.size()) {
            const auto off = at + done;
            if (!std::in_range<off_t>(off)) return damaged("The archive offset is out of range.");
#if ASTRALA_WINDOWS
            const ssize_t n = pread_fd(fd_.get(), out.subspan(done).data(), out.size() - done, off);
#else
            const ssize_t n = ::pread(fd_.get(), out.subspan(done).data(), out.size() - done, static_cast<off_t>(off));
#endif
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return fail("io", "The archive could not be read.", 500);
            done += static_cast<std::size_t>(n);
        }
        return {};
    }

private:
    Fd fd_;
    std::uint64_t size_;
};

}   // namespace

// ------------------------------------------------------------------ names

std::optional<std::string> zip_name_problem(std::string_view name, std::size_t max_bytes) {
    if (name.empty()) return "empty name";
    if (name.size() > max_bytes) return "name too long";
    if (name.find('\0') != std::string_view::npos) return "NUL in name";
    if (name.find('\\') != std::string_view::npos) return "backslash in name";
    if (name.front() == '/') return "absolute path";
    if (name.size() >= 2 && name[1] == ':' &&
        ((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z')))
        return "drive letter";
    std::string_view rest = name;
    if (rest.ends_with('/')) rest.remove_suffix(1);
    if (rest.empty()) return "empty name";
    std::size_t pos = 0;
    while (pos <= rest.size()) {
        const std::size_t slash = rest.find('/', pos);
        const std::string_view part = rest.substr(pos, slash == std::string_view::npos ? std::string_view::npos : slash - pos);
        if (part.empty() || part == "." || part == "..") return "path traversal";
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    return std::nullopt;
}

// ------------------------------------------------------------------ reader

ZipReader::ZipReader(std::unique_ptr<ZipSource> src, ZipLimits limits) noexcept
    : src_(std::move(src)), limits_(limits) {}
ZipReader::ZipReader(ZipReader&&) noexcept = default;
ZipReader& ZipReader::operator=(ZipReader&&) noexcept = default;
ZipReader::~ZipReader() = default;

Result<ZipReader> ZipReader::open(std::span<const std::byte> data, const ZipLimits& limits) {
    ZipReader r(std::make_unique<MemorySource>(data), limits);
    if (auto st = r.load(); !st) return std::unexpected(st.error());
    return r;
}

Result<ZipReader> ZipReader::open_file(const std::filesystem::path& path, const ZipLimits& limits) {
#if ASTRALA_WINDOWS
    // The last component is opened without following a reparse point (O_NOFOLLOW): fs::open_beneath of its folder.
    auto opened = fs::open_beneath(path.has_parent_path() ? path.parent_path() : std::filesystem::path("."),
                                   utf8_name(path), O_RDONLY);
    if (!opened) return fail("io", "The archive could not be opened.", 500);
    Fd fd(opened->release());
    LARGE_INTEGER size{};
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(os_handle(fd.get()), &info) == FALSE ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 || ::GetFileType(os_handle(fd.get())) != FILE_TYPE_DISK ||
        ::GetFileSizeEx(os_handle(fd.get()), &size) == FALSE || size.QuadPart < 0)
        return fail("io", "The archive is not a regular file.", 400);
    ZipReader r(std::make_unique<FileSource>(std::move(fd), static_cast<std::uint64_t>(size.QuadPart)), limits);
#else
    Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (fd.get() < 0) return fail("io", "The archive could not be opened.", 500);
    struct stat st {};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0)
        return fail("io", "The archive is not a regular file.", 400);
    ZipReader r(std::make_unique<FileSource>(std::move(fd), static_cast<std::uint64_t>(st.st_size)), limits);
#endif
    if (auto s = r.load(); !s) return std::unexpected(s.error());
    return r;
}

const ZipEntry* ZipReader::find(std::string_view name) const noexcept {
    const auto it = std::ranges::lower_bound(by_name_, name, std::less<>{},
                                             [this](std::size_t i) -> std::string_view { return entries_[i].name; });
    if (it == by_name_.end() || entries_[*it].name != name) return nullptr;
    return &entries_[*it];
}

Status ZipReader::load() {
    const std::uint64_t size = src_->size();
    if (size < kEndSize) return damaged("File is not a zip file.");
    const std::size_t tail_len = static_cast<std::size_t>(std::min<std::uint64_t>(size, kEndSize + kMaxComment));
    std::vector<std::byte> tail(tail_len);
    if (auto s = src_->read_at(size - tail_len, tail); !s) return s;
    const std::span<const std::byte> t(tail);

    // End of central directory: the last signature whose record (and comment) fits in the file.
    std::optional<std::size_t> end_at;
    for (std::size_t p = tail_len - kEndSize + 1; p-- > 0;) {
        if (u32(t, p) != kSigEnd) continue;
        if (p + kEndSize + u16(t, p + 20) <= tail_len) {
            end_at = p;
            break;
        }
    }
    if (!end_at) return damaged("File is not a zip file.");
    const std::size_t e = *end_at;
    const std::uint64_t end_pos = size - tail_len + e;
    std::uint64_t entries_total = u16(t, e + 10);
    std::uint64_t cd_size = u32(t, e + 12);
    std::uint64_t cd_offset = u32(t, e + 16);
    std::uint64_t location = end_pos;
    if (u16(t, e + 4) != 0 || u16(t, e + 6) != 0 || u16(t, e + 8) != u16(t, e + 10))
        return unsupported("Archives that span multiple disks are not supported.");

    if (end_pos >= kLocatorSize) {
        std::array<std::byte, kLocatorSize> loc{};
        if (auto s = src_->read_at(end_pos - kLocatorSize, loc); !s) return s;
        if (u32(loc, 0) == kSigLocator64) {
            if (u32(loc, 4) != 0 || u32(loc, 16) > 1)
                return unsupported("Archives that span multiple disks are not supported.");
            if (end_pos < kLocatorSize + kEnd64Size) return damaged("Corrupt zip64 end of central directory.");
            const std::uint64_t rec = end_pos - kLocatorSize - kEnd64Size;   // as CPython: directly before the locator
            std::array<std::byte, kEnd64Size> z{};
            if (auto s = src_->read_at(rec, z); !s) return s;
            if (u32(z, 0) != kSigEnd64) return damaged("Corrupt zip64 end of central directory.");
            if (u32(z, 16) != 0 || u32(z, 20) != 0 || u64(z, 24) != u64(z, 32))
                return unsupported("Archives that span multiple disks are not supported.");
            entries_total = u64(z, 32);
            cd_size = u64(z, 40);
            cd_offset = u64(z, 48);
            location = rec;
        }
    }
    std::uint64_t cd_end_expected = 0;
    if (__builtin_add_overflow(cd_size, cd_offset, &cd_end_expected) || cd_end_expected > location)
        return damaged("Bad offset for central directory.");
    const std::uint64_t concat = location - cd_end_expected;   // bytes prepended to the archive (self-extractors)
    const std::uint64_t cd_start = cd_offset + concat;
    if (entries_total > limits_.max_entries) return limit("The archive has too many entries.");
    if (cd_size > kMaxCentralDirectory) return limit("The archive's central directory is too large.");
    if (entries_total * kCentralSize > cd_size) return damaged("Truncated central directory.");

    std::vector<std::byte> cdbuf(static_cast<std::size_t>(cd_size));
    if (auto s = src_->read_at(cd_start, cdbuf); !s) return s;
    const std::span<const std::byte> cd(cdbuf);

    entries_.clear();
    entries_.reserve(static_cast<std::size_t>(entries_total));
    std::vector<std::string> raw_names;   // names before the unicode-path extra, compared with local headers
    raw_names.reserve(static_cast<std::size_t>(entries_total));
    std::size_t pos = 0;
    for (std::uint64_t n = 0; n < entries_total; ++n) {
        if (cd.size() - pos < kCentralSize || u32(cd, pos) != kSigCentral)
            return damaged("Bad magic number for central directory.");
        ZipEntry z;
        z.version_made_by = u16(cd, pos + 4);
        z.flags = u16(cd, pos + 8);
        z.method = u16(cd, pos + 10);
        z.dos_time = u16(cd, pos + 12);
        z.dos_date = u16(cd, pos + 14);
        z.crc32 = u32(cd, pos + 16);
        z.compressed_size = u32(cd, pos + 20);
        z.uncompressed_size = u32(cd, pos + 24);
        const std::size_t nlen = u16(cd, pos + 28);
        const std::size_t mlen = u16(cd, pos + 30);
        const std::size_t klen = u16(cd, pos + 32);
        z.external_attr = u32(cd, pos + 38);
        z.header_offset = u32(cd, pos + 42);
        const std::size_t var = nlen + mlen + klen;
        if (cd.size() - pos - kCentralSize < var) return damaged("Truncated central directory.");
        const auto raw_name = cd.subspan(pos + kCentralSize, nlen);
        const auto extra = cd.subspan(pos + kCentralSize + nlen, mlen);
        pos += kCentralSize + var;

        if ((z.flags & kFlagEncrypted) != 0 || (z.flags & kFlagStrong) != 0 || (z.flags & kFlagMaskedHeader) != 0)
            return unsupported("Encrypted ZIP members are not supported.");
        if ((z.flags & kFlagPatched) != 0) return unsupported("Compressed patched data is not supported.");
        if (nlen > limits_.max_name_bytes) return unsafe("A member name is too long.");
        const std::string_view rn = as_view(raw_name);
        if ((z.flags & kFlagUtf8) != 0) {
            if (!text::valid_utf8(rn)) return damaged("A member name is not valid UTF-8.");
            z.name = std::string(rn);
        } else {
            z.name = text::cp437_to_utf8(rn);
        }
        raw_names.push_back(z.name);
        // Extra fields, as CPython's ZipInfo._decodeExtra.
        std::span<const std::byte> x = extra;
        while (x.size() >= 4) {
            const std::uint16_t tp = u16(x, 0);
            const std::size_t ln = u16(x, 2);
            if (ln + 4 > x.size()) return damaged(std::format("Corrupt extra field {:04x}.", tp));
            std::span<const std::byte> d = x.subspan(4, ln);
            if (tp == 0x0001) {
                const auto take = [&](std::uint64_t& v) -> bool {
                    if (d.size() < 8) return false;
                    v = u64(d, 0);
                    d = d.subspan(8);
                    return true;
                };
                if (z.uncompressed_size == kMax32 && !take(z.uncompressed_size)) return damaged("Corrupt zip64 extra field.");
                if (z.compressed_size == kMax32 && !take(z.compressed_size)) return damaged("Corrupt zip64 extra field.");
                if (z.header_offset == kMax32 && !take(z.header_offset)) return damaged("Corrupt zip64 extra field.");
            } else if (tp == 0x7075) {
                if (d.size() < 5) return damaged("Corrupt unicode path extra field (0x7075).");
                const auto version = std::to_integer<unsigned>(d[0]);
                const std::uint32_t name_crc = u32(d, 1);
                if (version == 1 && name_crc == crc32(raw_name)) {
                    const std::string_view un = as_view(d.subspan(5));
                    if (!text::valid_utf8(un)) return damaged("Corrupt unicode path extra field (0x7075): invalid utf-8 bytes.");
                    if (!un.empty()) z.name = std::string(un);
                }
            }
            x = x.subspan(4 + ln);
        }
        if (auto why = zip_name_problem(z.name, limits_.max_name_bytes))
            return unsafe(std::format("Refused member name {:?}: {}.", short_name(z.name), *why));
        if (!text::valid_utf8(z.name)) return damaged("A member name is not valid UTF-8.");
        const std::uint32_t mode = (z.external_attr >> 16) & 0170000u;
        if (mode == kUnixLink) return unsafe(std::format("Refused: {} is a symbolic link.", short_name(z.name)));
        if (mode == kUnixChar || mode == kUnixBlock || mode == kUnixFifo || mode == kUnixSocket)
            return unsafe(std::format("Refused: {} is a device or special file.", short_name(z.name)));
        z.is_dir = z.name.ends_with('/');
        if (__builtin_add_overflow(z.header_offset, concat, &z.header_offset))
            return damaged("Bad local header offset.");
        entries_.push_back(std::move(z));
    }
    if (pos != cd.size()) return damaged("The central directory has trailing data.");

    // Local headers: inside the file before the directory, same name, data inside the file before the directory.
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        ZipEntry& z = entries_[i];
        if (z.header_offset > cd_start || cd_start - z.header_offset < kLocalSize)
            return damaged(std::format("Bad local header offset for {}.", short_name(z.name)));
        std::array<std::byte, kLocalSize> lh{};
        if (auto s = src_->read_at(z.header_offset, lh); !s) return s;
        if (u32(lh, 0) != kSigLocal) return damaged("Bad magic number for file header.");
        const std::uint16_t lflags = u16(lh, 6);
        const std::size_t lnlen = u16(lh, 26);
        const std::size_t lmlen = u16(lh, 28);
        if (cd_start - z.header_offset - kLocalSize < lnlen + lmlen) return damaged("Truncated local header.");
        std::vector<std::byte> lname(lnlen);
        if (auto s = src_->read_at(z.header_offset + kLocalSize, lname); !s) return s;
        const std::string_view lv = as_view(lname);
        std::string decoded;
        if ((lflags & kFlagUtf8) != 0) {
            if (!text::valid_utf8(lv)) return damaged("A member name is not valid UTF-8.");
            decoded = std::string(lv);
        } else {
            decoded = text::cp437_to_utf8(lv);
        }
        if (decoded != raw_names[i])
            return damaged(std::format("File name in directory {:?} and header differ.", short_name(raw_names[i])));
        z.data_offset = z.header_offset + kLocalSize + lnlen + lmlen;
        std::uint64_t data_end = 0;
        if (__builtin_add_overflow(z.data_offset, z.compressed_size, &data_end) || data_end > cd_start)
            return damaged(std::format("The data of {} runs past the end of the archive.", short_name(z.name)));
    }
    // No two entries may overlap (the 'overlapping files' zip bomb): sort by local header offset.
    std::vector<std::size_t> order(entries_.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::ranges::sort(order, {}, [this](std::size_t i) { return entries_[i].header_offset; });
    for (std::size_t k = 1; k < order.size(); ++k) {
        const ZipEntry& a = entries_[order[k - 1]];
        const ZipEntry& b = entries_[order[k]];
        if (a.data_offset + a.compressed_size > b.header_offset)
            return damaged("Overlapped entries (possible zip bomb).");
    }
    by_name_ = order;
    std::ranges::sort(by_name_, std::less<>{}, [this](std::size_t i) -> std::string_view { return entries_[i].name; });
    for (std::size_t k = 1; k < by_name_.size(); ++k)
        if (entries_[by_name_[k - 1]].name == entries_[by_name_[k]].name)
            return damaged(std::format("Duplicate member {}.", short_name(entries_[by_name_[k]].name)));
    return {};
}

Result<std::string> ZipReader::read(const ZipEntry& entry) {
    std::string out;
    if (entry.uncompressed_size <= limits_.max_entry_bytes) out.reserve(static_cast<std::size_t>(entry.uncompressed_size));
    auto st = stream(entry, [&](std::span<const std::byte> chunk) -> Status {
        out.append(as_view(chunk));
        return {};
    });
    if (!st) return std::unexpected(st.error());
    return out;
}

Status ZipReader::stream(const ZipEntry& entry, const std::function<Status(std::span<const std::byte>)>& sink) {
    const std::string nm = short_name(entry.name);
    if (entry.method != 0 && entry.method != 8) return unsupported(std::format("{}: unsupported compression method {}.", nm, entry.method));
    if (entry.uncompressed_size > limits_.max_entry_bytes) return limit(std::format("{} is too large when unpacked.", nm));
    if (entry.uncompressed_size > limits_.max_total_bytes - std::min(total_read_, limits_.max_total_bytes))
        return limit("The archive is too large when unpacked.");
    if (entry.uncompressed_size > limits_.ratio_floor &&
        entry.uncompressed_size / std::max<std::uint64_t>(entry.compressed_size, 1) >= limits_.max_ratio)
        return limit(std::format("{} is compressed suspiciously well (zip bomb?).", nm));

    std::vector<std::byte> in(kZipChunk);
    std::vector<std::byte> outbuf(kZipChunk);
    std::uint64_t consumed = 0;
    std::uint64_t produced = 0;
    std::uint32_t crc = 0;
    const auto deliver = [&](std::span<const std::byte> chunk) -> Status {
        if (chunk.size() > entry.uncompressed_size - produced)
            return damaged(std::format("{}: more data than its declared size.", nm));
        produced += chunk.size();
        total_read_ += chunk.size();
        crc = crc32(chunk, crc);
        return sink(chunk);
    };
    if (entry.method == 0) {
        if (entry.compressed_size != entry.uncompressed_size) return damaged(std::format("{}: stored size mismatch.", nm));
        while (consumed < entry.compressed_size) {
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(kZipChunk, entry.compressed_size - consumed));
            const std::span<std::byte> part(in.data(), n);
            if (auto s = src_->read_at(entry.data_offset + consumed, part); !s) return s;
            consumed += n;
            if (auto s = deliver(part); !s) return s;
        }
    } else {
        ZStream z;
        if (!z.init_inflate(-MAX_WBITS)) return fail("internal", "zlib could not start.", 500);
        bool ended = false;
        while (!ended) {
            if (z->avail_in == 0) {
                if (consumed >= entry.compressed_size) return damaged(std::format("{}: compressed data is truncated.", nm));
                const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(kZipChunk, entry.compressed_size - consumed));
                const std::span<std::byte> part(in.data(), n);
                if (auto s = src_->read_at(entry.data_offset + consumed, part); !s) return s;
                consumed += n;
                z->next_in = zin(part);
                z->avail_in = static_cast<uInt>(n);
            }
            z->next_out = zout(outbuf);
            z->avail_out = static_cast<uInt>(outbuf.size());
            const int rc = inflate(z.get(), Z_NO_FLUSH);
            if (rc == Z_STREAM_END) ended = true;
            else if (rc == Z_BUF_ERROR && z->avail_in == 0) continue;   // needs more input
            else if (rc != Z_OK) return damaged(std::format("{}: invalid compressed data.", nm));
            const std::size_t got = outbuf.size() - z->avail_out;
            if (got > 0) {
                if (auto s = deliver(std::span<const std::byte>(outbuf.data(), got)); !s) return s;
            }
        }
    }
    if (produced != entry.uncompressed_size) return damaged(std::format("{}: size does not match the directory.", nm));
    if (crc != entry.crc32) return damaged(std::format("Bad CRC-32 for file {}.", nm));
    return {};
}

// ------------------------------------------------------------------ sinks

class ZipSink {
public:
    ZipSink() = default;
    ZipSink(const ZipSink&) = delete;
    ZipSink& operator=(const ZipSink&) = delete;
    virtual ~ZipSink() = default;
    [[nodiscard]] virtual Status append(std::string_view bytes) = 0;
    [[nodiscard]] virtual Status patch(std::uint64_t at, std::string_view bytes) = 0;
    [[nodiscard]] virtual std::uint64_t position() const noexcept = 0;
    [[nodiscard]] virtual Status close() = 0;
    [[nodiscard]] virtual std::string take() { return {}; }
};

namespace {

class MemorySink final : public ZipSink {
public:
    Status append(std::string_view b) override {
        buf_.append(b);
        return {};
    }
    Status patch(std::uint64_t at, std::string_view b) override {
        if (at > buf_.size() || b.size() > buf_.size() - at) return fail("internal", "patch outside the archive", 500);
        std::ranges::copy(b, buf_.begin() + static_cast<std::ptrdiff_t>(at));
        return {};
    }
    std::uint64_t position() const noexcept override { return buf_.size(); }
    Status close() override { return {}; }
    std::string take() override { return std::exchange(buf_, {}); }

private:
    std::string buf_;
};

class FileSink final : public ZipSink {
public:
    explicit FileSink(Fd fd) noexcept : fd_(std::move(fd)) {}
    Status append(std::string_view b) override {
        if (auto s = pwrite_all(pos_, b); !s) return s;
        pos_ += b.size();
        return {};
    }
    Status patch(std::uint64_t at, std::string_view b) override { return pwrite_all(at, b); }
    std::uint64_t position() const noexcept override { return pos_; }
    Status close() override {
        if (fd_.get() < 0) return {};
#if ASTRALA_WINDOWS
        const bool synced = ::FlushFileBuffers(reinterpret_cast<HANDLE>(::_get_osfhandle(fd_.get()))) != FALSE;
#else
        const bool synced = ::fsync(fd_.get()) == 0;
#endif
        if (!synced || fd_.release_close() != 0) return fail("io", "The archive could not be written.", 500);
        return {};
    }

private:
    Status pwrite_all(std::uint64_t at, std::string_view b) {
        std::size_t done = 0;
        while (done < b.size()) {
            const auto off = at + done;
            if (!std::in_range<off_t>(off)) return fail("io", "The archive is too large.", 500);
#if ASTRALA_WINDOWS
            const ssize_t n = pwrite_fd(fd_.get(), b.data() + done, b.size() - done, off);
#else
            const ssize_t n = ::pwrite(fd_.get(), b.data() + done, b.size() - done, static_cast<off_t>(off));
#endif
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return fail("io", "The archive could not be written.", 500);
            done += static_cast<std::size_t>(n);
        }
        return {};
    }
    Fd fd_;
    std::uint64_t pos_ = 0;
};

Result<std::pair<std::uint16_t, std::uint16_t>> dos_stamp(const DosTime& t) {
    if (t.year < 1980 || t.year > 2107 || t.month < 1 || t.month > 12 || t.day < 1 || t.day > 31 || t.hour < 0 ||
        t.hour > 23 || t.minute < 0 || t.minute > 59 || t.second < 0 || t.second > 59)
        return fail("invalid", "The timestamp cannot be stored in a ZIP archive.", 400);
    const auto date = static_cast<std::uint16_t>(((t.year - 1980) << 9) | (t.month << 5) | t.day);
    const auto time = static_cast<std::uint16_t>((t.hour << 11) | (t.minute << 5) | (t.second / 2));
    return std::pair{time, date};
}

DosTime now_local() noexcept {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#if ASTRALA_WINDOWS
    if (localtime_s(&tm, &now) != 0) return {};
#else
    if (localtime_r(&now, &tm) == nullptr) return {};
#endif
    DosTime t{tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, std::min(tm.tm_sec, 59)};
    if (t.year < 1980) return {};
    return t;
}

}   // namespace

// ------------------------------------------------------------------ writer

struct ZipWriter::Open {
    Done d;
    bool zip64_local = false;
    std::uint64_t extra_at = 0;   // offset of the zip64 local extra values
    ZStream z;
};

ZipWriter::ZipWriter(std::unique_ptr<ZipSink> sink, bool deterministic) noexcept
    : sink_(std::move(sink)), deterministic_(deterministic) {}
ZipWriter::ZipWriter(ZipWriter&&) noexcept = default;
ZipWriter& ZipWriter::operator=(ZipWriter&&) noexcept = default;
ZipWriter::~ZipWriter() = default;

ZipWriter ZipWriter::to_memory(bool deterministic) { return ZipWriter(std::make_unique<MemorySink>(), deterministic); }

Result<ZipWriter> ZipWriter::to_file(const std::filesystem::path& path, bool deterministic) {
#if ASTRALA_WINDOWS
    // O_EXCL create with an owner-only DACL (mode 0600), never through a reparse point.
    auto opened = fs::open_beneath(path.has_parent_path() ? path.parent_path() : std::filesystem::path("."),
                                   utf8_name(path), O_RDWR | O_CREAT | O_EXCL, 0600);
    if (!opened) return fail("io", "The archive file could not be created.", 500);
    Fd fd(opened->release());
#else
    Fd fd(::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (fd.get() < 0) return fail("io", "The archive file could not be created.", 500);
#endif
    return ZipWriter(std::make_unique<FileSink>(std::move(fd)), deterministic);
}

Status ZipWriter::begin(std::string_view name, const ZipEntryOptions& opts) {
    if (finished_) return fail("invalid", "The archive is already finished.", 500);
    if (open_) return fail("invalid", "Another entry is still open.", 500);
    if (auto why = zip_name_problem(name)) return fail("invalid", std::format("Invalid member name: {}.", *why), 400);
    if (!text::valid_utf8(name)) return fail("invalid", "Member names must be UTF-8.", 400);
    if (names_.contains(name)) return fail("invalid", "Duplicate member name.", 400);
    if (opts.method == ZipMethod::deflated && (opts.level < -1 || opts.level > 9))
        return fail("invalid", "Invalid compression level.", 400);
    const DosTime when = opts.mtime ? *opts.mtime : (deterministic_ ? DosTime{} : now_local());
    auto stamp = dos_stamp(when);
    if (!stamp) return std::unexpected(stamp.error());
    const bool dir = name.ends_with('/');
    auto o = std::make_unique<Open>();
    o->d.name = std::string(name);
    o->d.header_offset = sink_->position();
    o->d.method = static_cast<std::uint16_t>(dir ? ZipMethod::stored : opts.method);
    o->d.flags = is_ascii(name) ? 0 : kFlagUtf8;
    o->d.dos_time = stamp->first;
    o->d.dos_date = stamp->second;
    o->d.crc = 0;
    o->d.compressed = 0;
    o->d.uncompressed = 0;
    o->d.external_attr = opts.external_attr.value_or(dir ? ((040755u << 16) | 0x10u) : (0100644u << 16));
    o->zip64_local = opts.force_zip64;
    if (o->d.method == 8 && !o->z.init_deflate(opts.level, -MAX_WBITS)) return fail("internal", "zlib could not start.", 500);

    std::string h;
    put32(h, kSigLocal);
    put16(h, o->zip64_local ? 45 : 20);
    put16(h, o->d.flags);
    put16(h, o->d.method);
    put16(h, o->d.dos_time);
    put16(h, o->d.dos_date);
    put32(h, 0);
    put32(h, o->zip64_local ? kMax32 : 0);
    put32(h, o->zip64_local ? kMax32 : 0);
    put16(h, static_cast<std::uint16_t>(name.size()));
    put16(h, o->zip64_local ? 20 : 0);
    h.append(name);
    if (o->zip64_local) {
        o->extra_at = o->d.header_offset + h.size() + 4;
        put16(h, 0x0001);
        put16(h, 16);
        put64(h, 0);
        put64(h, 0);
    }
    if (auto s = sink_->append(h); !s) return s;
    open_ = std::move(o);
    return {};
}

Status ZipWriter::write(std::span<const std::byte> data) {
    if (!open_) return fail("invalid", "No entry is open.", 500);
    Open& o = *open_;
    if (o.d.name.ends_with('/') && !data.empty()) return fail("invalid", "A directory entry has no data.", 400);
    o.d.crc = crc32(data, o.d.crc);
    o.d.uncompressed += data.size();
    if (o.d.method == 0) {
        o.d.compressed += data.size();
        return sink_->append(as_view(data));
    }
    std::array<std::byte, kZipChunk> out{};
    std::span<const std::byte> rest = data;
    while (!rest.empty()) {
        const std::size_t n = std::min<std::size_t>(rest.size(), std::numeric_limits<uInt>::max());
        o.z->next_in = zin(rest.first(n));
        o.z->avail_in = static_cast<uInt>(n);
        do {
            o.z->next_out = zout(out);
            o.z->avail_out = static_cast<uInt>(out.size());
            if (deflate(o.z.get(), Z_NO_FLUSH) == Z_STREAM_ERROR) return fail("internal", "zlib failed.", 500);
            const std::size_t got = out.size() - o.z->avail_out;
            o.d.compressed += got;
            if (auto s = sink_->append(as_view(std::span<const std::byte>(out.data(), got))); !s) return s;
        } while (o.z->avail_out == 0);
        rest = rest.subspan(n);
    }
    return {};
}

Status ZipWriter::end() {
    if (!open_) return fail("invalid", "No entry is open.", 500);
    Open& o = *open_;
    if (o.d.method == 8) {
        std::array<std::byte, kZipChunk> out{};
        o.z->next_in = nullptr;
        o.z->avail_in = 0;
        int rc = Z_OK;
        do {
            o.z->next_out = zout(out);
            o.z->avail_out = static_cast<uInt>(out.size());
            rc = deflate(o.z.get(), Z_FINISH);
            if (rc == Z_STREAM_ERROR) return fail("internal", "zlib failed.", 500);
            const std::size_t got = out.size() - o.z->avail_out;
            o.d.compressed += got;
            if (auto s = sink_->append(as_view(std::span<const std::byte>(out.data(), got))); !s) return s;
        } while (rc != Z_STREAM_END);
        o.z.end();
    }
    if (!o.zip64_local && (o.d.compressed >= kMax32 || o.d.uncompressed >= kMax32))
        return fail("limit", "The entry exceeds 4 GiB; write it with force_zip64.", 413);
    std::string p;
    put32(p, o.d.crc);
    if (auto s = sink_->patch(o.d.header_offset + 14, p); !s) return s;
    p.clear();
    if (o.zip64_local) {
        put64(p, o.d.uncompressed);
        put64(p, o.d.compressed);
        if (auto s = sink_->patch(o.extra_at, p); !s) return s;
    } else {
        put32(p, static_cast<std::uint32_t>(o.d.compressed));
        put32(p, static_cast<std::uint32_t>(o.d.uncompressed));
        if (auto s = sink_->patch(o.d.header_offset + 18, p); !s) return s;
    }
    names_.insert(o.d.name);
    done_.push_back(std::move(o.d));
    open_.reset();
    return {};
}

Status ZipWriter::add(std::string_view name, std::span<const std::byte> data, const ZipEntryOptions& opts) {
    if (auto s = begin(name, opts); !s) return s;
    if (auto s = write(data); !s) {
        open_.reset();
        return s;
    }
    return end();
}

Status ZipWriter::add(std::string_view name, std::string_view data, const ZipEntryOptions& opts) {
    return add(name, as_bytes(data), opts);
}

Status ZipWriter::add_directory(std::string_view name, const ZipEntryOptions& opts) {
    std::string n(name);
    if (!n.ends_with('/')) n.push_back('/');
    if (auto s = begin(n, opts); !s) return s;
    return end();
}

Status ZipWriter::finish() {
    if (finished_) return fail("invalid", "The archive is already finished.", 500);
    if (open_) return fail("invalid", "An entry is still open.", 500);
    const std::uint64_t cd_offset = sink_->position();
    std::string cd;
    for (const Done& d : done_) {
        std::string extra;
        const bool big_u = d.uncompressed >= kMax32;
        const bool big_c = d.compressed >= kMax32;
        const bool big_o = d.header_offset >= kMax32;
        if (big_u || big_c || big_o) {
            std::string v;
            if (big_u) put64(v, d.uncompressed);
            if (big_c) put64(v, d.compressed);
            if (big_o) put64(v, d.header_offset);
            put16(extra, 0x0001);
            put16(extra, static_cast<std::uint16_t>(v.size()));
            extra += v;
        }
        const std::uint16_t version = extra.empty() ? 20 : 45;
        put32(cd, kSigCentral);
        put16(cd, static_cast<std::uint16_t>((3u << 8) | version));
        put16(cd, version);
        put16(cd, d.flags);
        put16(cd, d.method);
        put16(cd, d.dos_time);
        put16(cd, d.dos_date);
        put32(cd, d.crc);
        put32(cd, big_c ? kMax32 : static_cast<std::uint32_t>(d.compressed));
        put32(cd, big_u ? kMax32 : static_cast<std::uint32_t>(d.uncompressed));
        put16(cd, static_cast<std::uint16_t>(d.name.size()));
        put16(cd, static_cast<std::uint16_t>(extra.size()));
        put16(cd, 0);
        put16(cd, 0);
        put16(cd, 0);
        put32(cd, d.external_attr);
        put32(cd, big_o ? kMax32 : static_cast<std::uint32_t>(d.header_offset));
        cd += d.name;
        cd += extra;
    }
    if (auto s = sink_->append(cd); !s) return s;
    const std::uint64_t cd_size = cd.size();
    const std::uint64_t count = done_.size();
    std::string tail;
    const bool z64 = count >= 0xFFFF || cd_size >= kMax32 || cd_offset >= kMax32;
    if (z64) {
        const std::uint64_t rec = sink_->position();
        put32(tail, kSigEnd64);
        put64(tail, kEnd64Size - 12);
        put16(tail, (3u << 8) | 45);
        put16(tail, 45);
        put32(tail, 0);
        put32(tail, 0);
        put64(tail, count);
        put64(tail, count);
        put64(tail, cd_size);
        put64(tail, cd_offset);
        put32(tail, kSigLocator64);
        put32(tail, 0);
        put64(tail, rec);
        put32(tail, 1);
    }
    put32(tail, kSigEnd);
    put16(tail, 0);
    put16(tail, 0);
    put16(tail, z64 ? 0xFFFF : static_cast<std::uint16_t>(count));
    put16(tail, z64 ? 0xFFFF : static_cast<std::uint16_t>(count));
    put32(tail, z64 ? kMax32 : static_cast<std::uint32_t>(cd_size));
    put32(tail, z64 ? kMax32 : static_cast<std::uint32_t>(cd_offset));
    put16(tail, 0);
    if (auto s = sink_->append(tail); !s) return s;
    finished_ = true;
    return sink_->close();
}

std::string ZipWriter::take() { return finished_ ? sink_->take() : std::string(); }

// ------------------------------------------------------------------ CRC and gzip

std::uint32_t crc32(std::span<const std::byte> data, std::uint32_t crc) noexcept {
    return static_cast<std::uint32_t>(::crc32_z(crc, zin(data), data.size()));
}

Result<std::string> gzip_compress(std::span<const std::byte> data, int level) {
    ZStream z;
    if (level < -1 || level > 9) return fail("invalid", "Invalid compression level.", 400);
    if (!z.init_deflate(level, MAX_WBITS + 16)) return fail("internal", "zlib could not start.", 500);
    std::string out;
    std::array<std::byte, kZipChunk> buf{};
    std::span<const std::byte> rest = data;
    int rc = Z_OK;
    do {
        const std::size_t n = std::min<std::size_t>(rest.size(), std::numeric_limits<uInt>::max());
        z->next_in = zin(rest.first(n));
        z->avail_in = static_cast<uInt>(n);
        rest = rest.subspan(n);
        const int flush = rest.empty() ? Z_FINISH : Z_NO_FLUSH;
        do {
            z->next_out = zout(buf);
            z->avail_out = static_cast<uInt>(buf.size());
            rc = deflate(z.get(), flush);
            if (rc == Z_STREAM_ERROR) return fail("internal", "zlib failed.", 500);
            out.append(as_view(std::span<const std::byte>(buf.data(), buf.size() - z->avail_out)));
        } while (z->avail_out == 0);
    } while (rc != Z_STREAM_END);
    return out;
}

Result<std::string> gzip_decompress(std::span<const std::byte> data, std::size_t max_out) {
    std::string out;
    std::array<std::byte, kZipChunk> buf{};
    std::span<const std::byte> rest = data;
    bool first = true;
    while (true) {
        if (!first) {
            if (std::ranges::all_of(rest, [](std::byte b) { return b == std::byte{0}; })) break;
        }
        if (rest.size() < 2 || rest[0] != std::byte{0x1f} || rest[1] != std::byte{0x8b})
            return damaged("Not a gzipped file.");
        first = false;
        ZStream z;
        if (!z.init_inflate(MAX_WBITS + 16)) return fail("internal", "zlib could not start.", 500);
        bool ended = false;
        std::size_t fed = 0;
        while (!ended) {
            if (z->avail_in == 0) {
                if (fed >= rest.size()) return damaged("Compressed file ended before the end-of-stream marker was reached.");
                const std::size_t n = std::min<std::size_t>(rest.size() - fed, kZipChunk);
                z->next_in = zin(rest.subspan(fed, n));
                z->avail_in = static_cast<uInt>(n);
                fed += n;
            }
            z->next_out = zout(buf);
            z->avail_out = static_cast<uInt>(buf.size());
            const int rc = inflate(z.get(), Z_NO_FLUSH);
            if (rc == Z_STREAM_END) ended = true;
            else if (rc == Z_BUF_ERROR && z->avail_in == 0) continue;
            else if (rc != Z_OK) return damaged("Invalid gzip data.");
            const std::size_t got = buf.size() - z->avail_out;
            if (got > max_out - out.size()) return limit("The gzip data is too large when unpacked.");
            out.append(as_view(std::span<const std::byte>(buf.data(), got)));
        }
        rest = rest.subspan(fed - z->avail_in);
        if (rest.empty()) break;
    }
    return out;
}

}   // namespace astrala::docs
