// The central directory of a ZIP as CPython's zipfile reads it (_EndRecData, _RealGetContents, _decodeExtra), so the
// checks of dataops.validate_zip see the same member names, sizes, flags and attributes and refuse with Python's
// messages. Member data is never read here (extraction uses astrala::docs::ZipReader, which re-validates strictly).
// Python source: astrala/dataops.py (validate_zip), CPython Lib/zipfile/__init__.py.
#include <cerrno>
#include <cstring>
#include <format>
#include <string>

#include "astrala/base/fs.hpp"
#include "dataops.hpp"
#include "osfile.hpp"

namespace astrala::feat_dataops {

namespace {

constexpr std::size_t kEocdSize = 22;
constexpr std::size_t kEocd64Size = 56;
constexpr std::size_t kLocatorSize = 20;
constexpr std::size_t kCentralHeaderSize = 46;
constexpr std::size_t kMaxComment = 65535;

std::uint16_t u16(std::string_view b, std::size_t at) noexcept {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(b[at]) | (static_cast<unsigned char>(b[at + 1]) << 8));
}
std::uint32_t u32(std::string_view b, std::size_t at) noexcept {
    return static_cast<std::uint32_t>(u16(b, at)) | (static_cast<std::uint32_t>(u16(b, at + 2)) << 16);
}
std::uint64_t u64(std::string_view b, std::size_t at) noexcept {
    return static_cast<std::uint64_t>(u32(b, at)) | (static_cast<std::uint64_t>(u32(b, at + 4)) << 32);
}

Error bad_zip(std::string message) { return Error{"bad_zip", std::move(message), 400}; }

// Random access to the archive bytes.
struct Source {
    std::string_view mem;
    int fd = -1;
    std::uint64_t size = 0;
    [[nodiscard]] Result<std::string> read(std::uint64_t off, std::uint64_t n) const {
        if (off > size || n > size - off) return std::unexpected(bad_zip("Truncated central directory"));
        if (fd < 0) return std::string(mem.substr(static_cast<std::size_t>(off), static_cast<std::size_t>(n)));
        std::string out(static_cast<std::size_t>(n), '\0');
        std::size_t got = 0;
        while (got < out.size()) {
            const long r = osf::pread(fd, out.data() + got, out.size() - got, off + got);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return std::unexpected(bad_zip("Truncated central directory"));
            got += static_cast<std::size_t>(r);
        }
        return out;
    }
};

Result<std::vector<ZipInfo>> scan(const Source& src, std::uint64_t max_members) {
    if (src.size < kEocdSize) return std::unexpected(bad_zip("File is not a zip file"));
    // _EndRecData: the record at the very end (no comment), else search the last 64 KiB + 22 bytes.
    const std::uint64_t tail_len = std::min<std::uint64_t>(src.size, kEocdSize + kMaxComment);
    auto tail = src.read(src.size - tail_len, tail_len);
    if (!tail) return std::unexpected(tail.error());
    std::size_t at = std::string::npos;
    const std::string_view t = *tail;
    if (t.substr(t.size() - kEocdSize, 4) == std::string_view("PK\x05\x06", 4) && u16(t, t.size() - 2) == 0) {
        at = t.size() - kEocdSize;
    } else {
        const std::size_t p = t.rfind(std::string_view("PK\x05\x06", 4));
        if (p != std::string_view::npos && p + kEocdSize <= t.size()) at = p;
    }
    if (at == std::string::npos) return std::unexpected(bad_zip("File is not a zip file"));
    const std::uint64_t eocd_pos = src.size - tail_len + at;
    std::uint64_t count = u16(t, at + 10);
    std::uint64_t size_cd = u32(t, at + 12);
    std::uint64_t offset_cd = u32(t, at + 16);
    std::uint64_t end_of_cd = eocd_pos;
    // zip64 end of central directory locator right before the record
    if (eocd_pos >= kLocatorSize) {
        auto loc = src.read(eocd_pos - kLocatorSize, kLocatorSize);
        if (loc && loc->substr(0, 4) == std::string_view("PK\x06\x07", 4)) {
            if (u32(*loc, 4) != 0 || u32(*loc, 16) != 1) return std::unexpected(bad_zip("zipfiles that span multiple disks are not supported"));
            if (eocd_pos < kLocatorSize + kEocd64Size) return std::unexpected(bad_zip("Corrupt zip64 end of central directory locator"));
            auto rec = src.read(eocd_pos - kLocatorSize - kEocd64Size, kEocd64Size);
            if (!rec || rec->substr(0, 4) != std::string_view("PK\x06\x06", 4)) {
                return std::unexpected(bad_zip("Corrupt zip64 end of central directory record"));
            }
            count = u64(*rec, 32);
            size_cd = u64(*rec, 40);
            offset_cd = u64(*rec, 48);
            end_of_cd = eocd_pos - kLocatorSize - kEocd64Size;
        }
    }
    if (size_cd > end_of_cd) return std::unexpected(bad_zip("Bad offset for central directory"));
    const std::uint64_t cd_start = end_of_cd - size_cd;
    if (offset_cd > cd_start) return std::unexpected(bad_zip("Bad offset for central directory"));
    if (size_cd > kMaxCentralDirectoryBytes) return std::unexpected(bad_zip("The central directory is too large"));
    (void)count;
    auto cd = src.read(cd_start, size_cd);
    if (!cd) return std::unexpected(cd.error());
    const std::string_view c = *cd;
    std::vector<ZipInfo> out;
    std::size_t pos = 0;
    while (pos < c.size()) {
        if (c.size() - pos < kCentralHeaderSize) return std::unexpected(bad_zip("Truncated central directory"));
        if (c.substr(pos, 4) != std::string_view("PK\x01\x02", 4)) return std::unexpected(bad_zip("Bad magic number for central directory"));
        ZipInfo z;
        z.flag_bits = u16(c, pos + 8);
        z.compress_type = u16(c, pos + 10);
        z.compress_size = u32(c, pos + 20);
        z.file_size = u32(c, pos + 24);
        const std::size_t nlen = u16(c, pos + 28), xlen = u16(c, pos + 30), clen = u16(c, pos + 32);
        z.external_attr = u32(c, pos + 38);
        std::uint64_t header_offset = u32(c, pos + 42);
        const std::size_t need = kCentralHeaderSize + nlen + xlen + clen;
        if (c.size() - pos < need) return std::unexpected(bad_zip("Truncated central directory"));
        const std::string_view raw = c.substr(pos + kCentralHeaderSize, nlen);
        z.filename = (z.flag_bits & 0x800) ? std::string(raw) : py::cp437_decode(raw);
        // _decodeExtra: zip64 sizes and offset
        std::string_view extra = c.substr(pos + kCentralHeaderSize + nlen, xlen);
        while (extra.size() >= 4) {
            const std::uint16_t tp = u16(extra, 0);
            const std::size_t ln = u16(extra, 2);
            if (ln + 4 > extra.size()) return std::unexpected(bad_zip(std::format("Corrupt extra field {:04x} (size={})", tp, ln)));
            if (tp == 1) {
                std::string_view data = extra.substr(4, ln);
                auto take = [&](std::uint64_t& field) -> bool {
                    if (field != 0xFFFFFFFFu) return true;
                    if (data.size() < 8) return false;
                    field = u64(data, 0);
                    data.remove_prefix(8);
                    return true;
                };
                if (!take(z.file_size) || !take(z.compress_size) || !take(header_offset)) {
                    return std::unexpected(bad_zip(std::format("Corrupt extra field {:04x} (size={})", tp, ln)));
                }
            }
            extra.remove_prefix(ln + 4);
        }
        out.push_back(std::move(z));
        if (out.size() > max_members) break;   // the caller refuses "too many members"
        pos += need;
    }
    return out;
}

}   // namespace

Result<std::vector<ZipInfo>> zip_infolist_bytes(std::string_view data, std::uint64_t max_members) {
    return scan(Source{data, -1, data.size()}, max_members);
}

Result<std::vector<ZipInfo>> zip_infolist(const stdfs::path& path, std::uint64_t max_members) {
    fs::Fd fd = osf::open_read(path, true);
    if (!fd.valid()) return std::unexpected(bad_zip(std::format("[Errno {}] {}: {}", errno, std::strerror(errno), py::repr(path.string()))));
    const auto size = osf::regular_size(fd.get());
    if (!size) return std::unexpected(bad_zip("File is not a zip file"));
    return scan(Source{{}, fd.get(), *size}, max_members);
}

}   // namespace astrala::feat_dataops
