// Python matched: astrala/engines.py (safe_extract, _safe_member, _safe_link, _links_stay_inside, UnsafeArchive
// messages). The tar reader is written here from the POSIX ustar / pax specification (IEEE Std 1003.1, "pax"
// utility, ustar and pax interchange formats) and the GNU long-name extension; gzip goes through the system zlib,
// zip through astrala::docs::ZipReader.
#define ZLIB_CONST
#include "archive.hpp"

#include <fcntl.h>
#if ASTRALA_WINDOWS
#include <windows.h>
// after windows.h:
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <format>
#include <map>
#include <set>
#include <system_error>
#include <utility>

#include "astrala/base/fs.hpp"
#include "astrala/docs/zip.hpp"

namespace astrala::appmgmt {
namespace stdfs = std::filesystem;

namespace {

constexpr std::size_t kChunk = 64 * 1024;
constexpr std::size_t kMaxLinkPayload = 4096;   // a zip symlink entry's target

Error unsafe(std::string message) { return Error{"unsafe_archive", std::move(message), 400}; }
std::unexpected<Error> unsafe_fail(std::string message) { return std::unexpected(unsafe(std::move(message))); }

// ------------------------------------------------------------------ sources

class MemorySource final : public ByteSource {
public:
    explicit MemorySource(std::span<const std::byte> data) noexcept : data_(data) {}
    Result<std::size_t> read(std::span<std::byte> out) override {
        const std::size_t n = std::min(out.size(), data_.size() - pos_);
        std::copy_n(data_.begin() + static_cast<std::ptrdiff_t>(pos_), n, out.begin());
        pos_ += n;
        return n;
    }

private:
    std::span<const std::byte> data_;
    std::size_t pos_ = 0;
};

class FileSource final : public ByteSource {
public:
    explicit FileSource(fs::Fd fd) noexcept : fd_(std::move(fd)) {}
    Result<std::size_t> read(std::span<std::byte> out) override {
        for (;;) {
#if ASTRALA_WINDOWS
            const auto h = reinterpret_cast<HANDLE>(::_get_osfhandle(fd_.get()));   // C API boundary
            DWORD n = 0;
            if (h != INVALID_HANDLE_VALUE &&
                ::ReadFile(h, out.data(), static_cast<DWORD>(std::min<std::size_t>(out.size(), 1U << 30)), &n, nullptr) != FALSE)
                return static_cast<std::size_t>(n);
            return fail("io", std::format("read failed: error {}", ::GetLastError()));
#else
            const ssize_t n = ::read(fd_.get(), out.data(), out.size());
            if (n >= 0) return static_cast<std::size_t>(n);
            if (errno != EINTR) return fail("io", std::format("read failed: {}", std::strerror(errno)));
#endif
        }
    }

private:
    fs::Fd fd_;
};

// zlib's z_stream with inflateEnd in the destructor.
class GzipSource final : public ByteSource {
public:
    GzipSource(std::unique_ptr<ByteSource> inner, std::uint64_t max_out) noexcept
        : inner_(std::move(inner)), max_out_(max_out) {
        ok_ = inflateInit2(&z_, 16 + MAX_WBITS) == Z_OK;
    }
    GzipSource(const GzipSource&) = delete;
    GzipSource& operator=(const GzipSource&) = delete;
    ~GzipSource() override {
        if (ok_) inflateEnd(&z_);
    }

    Result<std::size_t> read(std::span<std::byte> out) override {
        if (!ok_) return fail("io", "zlib could not be initialised");
        while (true) {
            if (state_ == State::done || out.empty()) return std::size_t{0};
            if (z_.avail_in == 0) {
                auto n = inner_->read(in_);
                if (!n) return std::unexpected(n.error());
                if (*n == 0) {
                    if (state_ == State::stream) return fail("damaged", "the gzip data is truncated");
                    state_ = State::done;
                    return std::size_t{0};
                }
                // C API boundary: zlib takes unsigned char pointers.
                z_.next_in = reinterpret_cast<const Bytef*>(in_.data());
                z_.avail_in = static_cast<uInt>(*n);
            }
            if (state_ == State::boundary || state_ == State::zero_tail) {
                const auto* p = z_.next_in;
                if (state_ == State::boundary && *p == 0x1f) {
                    if (inflateReset(&z_) != Z_OK) return fail("damaged", "the gzip data is damaged");
                    state_ = State::stream;
                    continue;
                }
                for (uInt i = 0; i < z_.avail_in; ++i)
                    if (z_.next_in[i] != 0) return fail("damaged", "unexpected data after the gzip stream");
                state_ = State::zero_tail;
                z_.avail_in = 0;
                continue;
            }
            z_.next_out = reinterpret_cast<Bytef*>(out.data());
            z_.avail_out = static_cast<uInt>(std::min<std::size_t>(out.size(), kChunk));
            const uInt before = z_.avail_out;
            const int rc = inflate(&z_, Z_NO_FLUSH);
            const std::size_t produced = before - z_.avail_out;
            if (rc == Z_STREAM_END) {
                state_ = State::boundary;
            } else if (rc != Z_OK && !(rc == Z_BUF_ERROR && z_.avail_in == 0)) {
                return fail("damaged", "the gzip data is damaged");
            }
            if (__builtin_add_overflow(total_, produced, &total_) || total_ > max_out_)
                return fail("limit", "archive too large when unpacked");
            if (produced > 0) return produced;
        }
    }

private:
    enum class State : std::uint8_t { stream, boundary, zero_tail, done };
    std::unique_ptr<ByteSource> inner_;
    std::uint64_t max_out_;
    std::uint64_t total_ = 0;
    z_stream z_{};
    bool ok_ = false;
    State state_ = State::stream;
    std::array<std::byte, kChunk> in_{};
};

// ------------------------------------------------------------------ header fields

std::string_view field(std::span<const std::byte, kTarBlock> b, std::size_t off, std::size_t len) {
    const auto* p = reinterpret_cast<const char*>(b.data()) + off;   // C-style byte view of the header block
    std::string_view s(p, len);
    if (const auto z = s.find('\0'); z != std::string_view::npos) s = s.substr(0, z);
    return s;
}

// Octal number field: optional leading spaces, digits, then only NUL / space. Empty (all NUL/space) = 0.
Result<std::uint64_t> octal(std::span<const std::byte, kTarBlock> b, std::size_t off, std::size_t len) {
    const auto* p = reinterpret_cast<const char*>(b.data()) + off;
    std::string_view s(p, len);
    if (!s.empty() && (static_cast<unsigned char>(s[0]) & 0x80U) != 0)
        return fail("unsafe_archive", "base-256 numbers are not supported", 400);
    std::size_t i = 0;
    while (i < s.size() && s[i] == ' ') ++i;
    std::uint64_t v = 0;
    bool digits = false;
    for (; i < s.size() && s[i] >= '0' && s[i] <= '7'; ++i) {
        digits = true;
        if (v > (UINT64_MAX >> 3)) return fail("damaged", "a number in a tar header overflows");
        v = (v << 3) | static_cast<std::uint64_t>(s[i] - '0');
    }
    for (; i < s.size(); ++i)
        if (s[i] != '\0' && s[i] != ' ') return fail("damaged", "a number in a tar header is malformed");
    (void)digits;
    return v;
}

bool all_zero(std::span<const std::byte> b) noexcept {
    return std::ranges::all_of(b, [](std::byte x) { return x == std::byte{0}; });
}

Result<std::uint64_t> parse_decimal(std::string_view s, std::uint64_t max) {
    if (s.empty() || s.size() > 20) return fail("damaged", "malformed number in a pax record");
    std::uint64_t v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') return fail("damaged", "malformed number in a pax record");
        if (__builtin_mul_overflow(v, 10U, &v) || __builtin_add_overflow(v, static_cast<std::uint64_t>(c - '0'), &v))
            return fail("damaged", "a number in a pax record overflows");
    }
    if (v > max) return fail("limit", "a number in a pax record is too large");
    return v;
}

struct Pax {
    std::optional<std::string> path, linkpath;
    std::optional<std::uint64_t> size;
};

// "LEN KEY=VALUE\n" records (LEN counts the whole record).
Status parse_pax(std::string_view data, Pax& out, bool global, std::uint64_t max_size) {
    while (!data.empty()) {
        const auto sp = data.find(' ');
        if (sp == std::string_view::npos || sp == 0 || sp > 20) return fail("damaged", "malformed pax record");
        auto len = parse_decimal(data.substr(0, sp), data.size());
        if (!len) return std::unexpected(len.error());
        if (*len <= sp + 1 || *len > data.size()) return fail("damaged", "malformed pax record length");
        const std::string_view rec = data.substr(sp + 1, static_cast<std::size_t>(*len) - sp - 1);
        if (rec.empty() || rec.back() != '\n') return fail("damaged", "pax record without newline");
        const std::string_view kv = rec.substr(0, rec.size() - 1);
        const auto eq = kv.find('=');
        if (eq == std::string_view::npos || eq == 0) return fail("damaged", "pax record without key");
        const std::string_view key = kv.substr(0, eq), value = kv.substr(eq + 1);
        if (key.starts_with("GNU.sparse")) return fail("unsafe_archive", "sparse files are not supported", 400);
        if (key == "path" || key == "linkpath" || key == "size") {
            if (global) return fail("unsafe_archive", "a global pax header may not set path, linkpath or size", 400);
            if (value.find('\0') != std::string_view::npos) return unsafe_fail(std::format("absolute or empty path: {}", py_repr(value)));
            if (key == "size") {
                auto v = parse_decimal(value, max_size);
                if (!v) return std::unexpected(v.error());
                out.size = *v;
            } else if (key == "path") {
                out.path = std::string(value);
            } else {
                out.linkpath = std::string(value);
            }
        }
        data.remove_prefix(static_cast<std::size_t>(*len));
    }
    return {};
}

std::uint64_t padded(std::uint64_t n) noexcept { return (kTarBlock - n % kTarBlock) % kTarBlock; }

}   // namespace

// ------------------------------------------------------------------ public helpers

std::unique_ptr<ByteSource> memory_source(std::span<const std::byte> data) { return std::make_unique<MemorySource>(data); }

Result<std::unique_ptr<ByteSource>> file_source(const stdfs::path& path) {
#if ASTRALA_WINDOWS
    // O_NOFOLLOW: the file itself may not be a reparse point (base refuses it).
    auto fd = fs::open_beneath(path.parent_path(), path.filename().string(), O_RDONLY);
    if (!fd) return fail("io", std::format("cannot open the archive: {}", fd.error().message));
    return std::unique_ptr<ByteSource>(std::make_unique<FileSource>(std::move(*fd)));
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return fail("io", std::format("cannot open the archive: {}", std::strerror(errno)));
    return std::unique_ptr<ByteSource>(std::make_unique<FileSource>(fs::Fd(fd)));
#endif
}

std::unique_ptr<ByteSource> gunzip_source(std::unique_ptr<ByteSource> inner, std::uint64_t max_out) {
    return std::make_unique<GzipSource>(std::move(inner), max_out);
}

std::string py_repr(std::string_view s) {
    const bool dq = s.find('\'') != std::string_view::npos && s.find('"') == std::string_view::npos;
    const char q = dq ? '"' : '\'';
    std::string out(1, q);
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '\\') out += "\\\\";
        else if (c == q) { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (u < 0x20 || u == 0x7f) out += std::format("\\x{:02x}", u);
        else out += c;
    }
    out += q;
    return out;
}

std::optional<std::string> member_name_problem(std::string_view name) {
    if (name.empty() || name.starts_with('/') || name.starts_with('\\') || name.find('\0') != std::string_view::npos ||
        (name.size() >= 2 && name[1] == ':' && ((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z'))))
        return std::format("absolute or empty path: {}", py_repr(name));
    if (name.size() > kTarMaxNameBytes) return std::format("path too long: {}", py_repr(name.substr(0, 200)));
    if (name.find('\\') != std::string_view::npos) return std::format("backslash in path: {}", py_repr(name));
    std::size_t parts = 0;
    std::size_t start = 0;
    while (start <= name.size()) {
        const auto slash = name.find('/', start);
        const std::string_view part = name.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (part == "..") return std::format("path goes up: {}", py_repr(name));
        if (!part.empty() && part != ".") ++parts;
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    if (parts > kTarMaxComponents) return std::format("path too deep: {}", py_repr(name.substr(0, 200)));
    return std::nullopt;
}

std::vector<std::string> member_parts(std::string_view name) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= name.size()) {
        const auto slash = name.find('/', start);
        const std::string_view part = name.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (!part.empty() && part != ".") out.emplace_back(part);
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return out;
}

std::optional<std::string> link_problem(std::string_view member, std::string_view target) {
    if (target.empty() || target.starts_with('/') || target.find('\0') != std::string_view::npos)
        return std::format("link to an absolute path: {}", py_repr(target));
    if (target.size() > kTarMaxNameBytes) return std::format("link points outside: {}", py_repr(target.substr(0, 200)));
    std::vector<std::string> at = member_parts(member);
    if (!at.empty()) at.pop_back();
    std::size_t start = 0;
    while (start <= target.size()) {
        const auto slash = target.find('/', start);
        const std::string_view part =
            target.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (part == "..") {
            if (at.empty()) return std::format("link points outside: {}", py_repr(target));
            at.pop_back();
        } else if (!part.empty() && part != ".") {
            at.emplace_back(part);
        }
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return std::nullopt;
}

// ------------------------------------------------------------------ tar reader

Status TarReader::read_exact(std::span<std::byte> out) {
    std::size_t got = 0;
    while (got < out.size()) {
        auto n = src_.read(out.subspan(got));
        if (!n) return std::unexpected(n.error());
        if (*n == 0) return fail("damaged", "the tar data is truncated");
        got += *n;
    }
    return {};
}

Status TarReader::skip(std::uint64_t n) {
    std::array<std::byte, 8192> buf{};
    while (n > 0) {
        const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(n, buf.size()));
        if (auto st = read_exact(std::span(buf).first(take)); !st) return st;
        n -= take;
    }
    return {};
}

Result<std::string> TarReader::read_record(std::uint64_t size) {
    if (size > kTarMaxPaxBytes) return fail("limit", "a tar extension record is too large");
    std::string out(static_cast<std::size_t>(size), '\0');
    if (auto st = read_exact(std::as_writable_bytes(std::span(out))); !st) return std::unexpected(st.error());
    if (auto st = skip(padded(size)); !st) return std::unexpected(st.error());
    return out;
}

Status TarReader::read_data(const std::function<Status(std::span<const std::byte>)>& sink) {
    std::array<std::byte, kChunk> buf{};
    while (remaining_ > 0) {
        const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, buf.size()));
        if (auto st = read_exact(std::span(buf).first(take)); !st) return st;
        remaining_ -= take;
        if (auto st = sink(std::span<const std::byte>(buf).first(take)); !st) return st;
    }
    if (auto st = skip(padding_); !st) return st;
    padding_ = 0;
    return {};
}

Result<std::optional<TarEntry>> TarReader::next() {
    if (remaining_ > 0 || padding_ > 0) {
        if (auto st = skip(remaining_ + padding_); !st) return std::unexpected(st.error());
        remaining_ = padding_ = 0;
    }
    Pax pax;
    std::optional<std::string> long_name, long_link;
    bool pending = false;
    for (;;) {
        std::array<std::byte, kTarBlock> block{};
        std::size_t got = 0;
        while (got < block.size()) {
            auto n = src_.read(std::span(block).subspan(got));
            if (!n) return std::unexpected(n.error());
            if (*n == 0) break;
            got += *n;
        }
        if (got == 0) {
            if (pending) return fail("damaged", "the tar data ends after an extension header");
            return std::optional<TarEntry>();
        }
        if (got < block.size()) return fail("damaged", "the tar data is truncated");
        const std::span<const std::byte, kTarBlock> b(block);
        if (all_zero(b)) {
            if (pending) return fail("damaged", "the tar data ends after an extension header");
            return std::optional<TarEntry>();
        }
        auto chk = octal(b, 148, 8);
        if (!chk) return std::unexpected(chk.error());
        std::uint64_t usum = 0;
        std::int64_t ssum = 0;
        for (std::size_t i = 0; i < kTarBlock; ++i) {
            const auto byte = (i >= 148 && i < 156) ? std::byte{' '} : b[i];
            usum += std::to_integer<std::uint8_t>(byte);
            ssum += static_cast<std::int8_t>(std::to_integer<std::uint8_t>(byte));
        }
        if (*chk != usum && std::cmp_not_equal(*chk, ssum)) return fail("damaged", "bad tar header checksum");
        if (++entries_ > limits_.max_entries) return fail("limit", "too many members in the archive");

        const std::string_view magic = field(b, 257, 6);
        const auto raw_magic = std::string_view(reinterpret_cast<const char*>(b.data()) + 257, 6);
        const bool posix = raw_magic == std::string_view("ustar\0", 6);
        (void)magic;
        auto size = octal(b, 124, 12);
        if (!size) return std::unexpected(size.error());
        auto mode = octal(b, 100, 8);
        if (!mode) return std::unexpected(mode.error());
        const char type = static_cast<char>(std::to_integer<std::uint8_t>(b[156]));
        std::string name(field(b, 0, 100));
        if (posix) {
            const std::string_view prefix = field(b, 345, 155);
            if (!prefix.empty()) name = std::string(prefix) + "/" + name;
        }
        std::string link(field(b, 157, 100));

        if (type == 'x' || type == 'g') {
            auto rec = read_record(*size);
            if (!rec) return std::unexpected(rec.error());
            Pax* target = &pax;
            Pax ignored;
            if (type == 'g') target = &ignored;
            if (auto st = parse_pax(*rec, *target, type == 'g', limits_.max_member); !st) return std::unexpected(st.error());
            if (type == 'x') pending = true;
            continue;
        }
        if (type == 'L' || type == 'K') {
            auto rec = read_record(*size);
            if (!rec) return std::unexpected(rec.error());
            std::string v = std::move(*rec);
            if (const auto z = v.find('\0'); z != std::string::npos) v.resize(z);
            (type == 'L' ? long_name : long_link) = std::move(v);
            pending = true;
            continue;
        }
        TarEntry e;
        e.name = pax.path ? *pax.path : long_name ? *long_name : name;
        e.link = pax.linkpath ? *pax.linkpath : long_link ? *long_link : link;
        e.mode = static_cast<std::uint32_t>(*mode & 07777U);
        const std::uint64_t data_size = pax.size ? *pax.size : *size;
        switch (type) {
            case '0': case '7': e.kind = TarEntry::Kind::file; break;
            case '\0': e.kind = e.name.ends_with('/') ? TarEntry::Kind::directory : TarEntry::Kind::file; break;
            case '5': e.kind = TarEntry::Kind::directory; break;
            case '2': e.kind = TarEntry::Kind::symlink; break;
            case '1': e.kind = TarEntry::Kind::hardlink; break;
            default: return unsafe_fail(std::format("special file: {}", py_repr(e.name)));
        }
        if (e.kind == TarEntry::Kind::file) {
            if (data_size > limits_.max_member) return fail("unsafe_archive", std::format("member too large: {}", py_repr(e.name)), 400);
            e.size = data_size;
            remaining_ = data_size;
            padding_ = padded(data_size);
        } else if (data_size != 0) {
            return fail("damaged", std::format("a non-file member has data: {}", py_repr(e.name)));
        }
        return std::optional<TarEntry>(std::move(e));
    }
}

// ------------------------------------------------------------------ extraction

namespace {

enum class Format : std::uint8_t { zip, gzip_tar, tar, unknown };

Result<Format> sniff(const stdfs::path& archive) {
    auto src = file_source(archive);
    if (!src) return std::unexpected(src.error());
    std::array<std::byte, kTarBlock> head{};
    std::size_t got = 0;
    while (got < head.size()) {
        auto n = (*src)->read(std::span(head).subspan(got));
        if (!n) return std::unexpected(n.error());
        if (*n == 0) break;
        got += *n;
    }
    if (got >= 4 && head[0] == std::byte{'P'} && head[1] == std::byte{'K'}) return Format::zip;
    if (got >= 2 && head[0] == std::byte{0x1f} && head[1] == std::byte{0x8b}) return Format::gzip_tar;
    if (got == kTarBlock) {
        const auto magic = std::string_view(reinterpret_cast<const char*>(head.data()) + 257, 5);
        if (magic == "ustar") return Format::tar;
    }
    return Format::unknown;
}

#if !ASTRALA_WINDOWS
// Writes members below a directory without following any symlink on the way (openat + O_NOFOLLOW).
class Writer {
public:
    explicit Writer(stdfs::path dest) : dest_(std::move(dest)) {}

    Status open_root() {
        if (auto st = fs::create_directories(dest_, 0755); !st) return st;
        const int fd = ::open(dest_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return fail("io", std::format("cannot open {}: {}", dest_.string(), std::strerror(errno)));
        root_ = fs::Fd(fd);
        return {};
    }

    // The directory holding parts.back(), created as needed (each step refuses a symlink).
    Result<fs::Fd> parent(const std::vector<std::string>& parts, std::string_view name) {
        fs::Fd cur(::dup(root_.get()));
        if (cur.get() < 0) return fail("io", "dup failed");
        stdfs::path rel;
        for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
            rel /= parts[i];
            int fd = ::openat(cur.get(), parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0 && errno == ENOENT) {
                if (::mkdirat(cur.get(), parts[i].c_str(), 0755) != 0 && errno != EEXIST)
                    return fail("io", std::format("cannot create a folder: {}", std::strerror(errno)));
                created_dirs_.push_back(dest_ / rel);
                fd = ::openat(cur.get(), parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            }
            if (fd < 0) return unsafe_fail(std::format("path leaves the folder: {}", py_repr(name)));
            cur = fs::Fd(fd);
        }
        return cur;
    }

    // Removes a non-directory leaf; refuses to replace a directory.
    static Status clear_leaf(int dirfd, const std::string& leaf, std::string_view name) {
        struct stat st {};
        if (::fstatat(dirfd, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
            if (S_ISDIR(st.st_mode)) return unsafe_fail(std::format("a file replaces a folder: {}", py_repr(name)));
            if (::unlinkat(dirfd, leaf.c_str(), 0) != 0) return fail("io", std::format("cannot replace {}", py_repr(name)));
        }
        return {};
    }

    Status directory(const std::vector<std::string>& parts, std::string_view name) {
        if (parts.empty()) return {};
        auto dir = parent(parts, name);
        if (!dir) return std::unexpected(dir.error());
        if (::mkdirat(dir->get(), parts.back().c_str(), 0755) == 0) {
            created_dirs_.push_back(join(parts));
            return {};
        }
        struct stat st {};
        if (errno == EEXIST && ::fstatat(dir->get(), parts.back().c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode))
            return {};
        return unsafe_fail(std::format("path leaves the folder: {}", py_repr(name)));
    }

    // Opens a fresh regular file for writing (mode set by finish_file).
    Result<fs::Fd> create_file(const std::vector<std::string>& parts, std::string_view name) {
        if (parts.empty()) return unsafe_fail(std::format("absolute or empty path: {}", py_repr(name)));
        auto dir = parent(parts, name);
        if (!dir) return std::unexpected(dir.error());
        if (auto st = clear_leaf(dir->get(), parts.back(), name); !st) return std::unexpected(st.error());
        const int fd = ::openat(dir->get(), parts.back().c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return fail("io", std::format("cannot write {}: {}", py_repr(name), std::strerror(errno)));
        written_.push_back(join(parts));
        return fs::Fd(fd);
    }

    static Status write_all(int fd, std::span<const std::byte> data) {
        while (!data.empty()) {
            const ssize_t n = ::write(fd, data.data(), data.size());
            if (n < 0) {
                if (errno == EINTR) continue;
                return fail("io", std::format("write failed: {}", std::strerror(errno)));
            }
            data = data.subspan(static_cast<std::size_t>(n));
        }
        return {};
    }

    static Status finish_file(int fd, std::uint32_t mode) {
        const std::uint32_t perm = mode & 0777U;
        if (::fchmod(fd, static_cast<mode_t>(((perm != 0U) ? perm : 0644U) & 0755U) | 0600U) != 0)
            return fail("io", "chmod failed");
        return {};
    }

    Status symlink(const std::vector<std::string>& parts, std::string_view name, const std::string& target) {
        if (parts.empty()) return unsafe_fail(std::format("absolute or empty path: {}", py_repr(name)));
        auto dir = parent(parts, name);
        if (!dir) return std::unexpected(dir.error());
        if (auto st = clear_leaf(dir->get(), parts.back(), name); !st) return st;
        if (::symlinkat(target.c_str(), dir->get(), parts.back().c_str()) != 0)
            return fail("io", std::format("cannot create the link {}", py_repr(name)));
        written_.push_back(join(parts));
        return {};
    }

    // Copies an already written regular file (a hard link inside the archive).
    Status copy(const std::vector<std::string>& from, const std::vector<std::string>& to, std::string_view name) {
        auto dir = parent(from, name);
        if (!dir) return std::unexpected(dir.error());
        fs::Fd in(::openat(dir->get(), from.back().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        struct stat st {};
        if (in.get() < 0 || ::fstat(in.get(), &st) != 0 || !S_ISREG(st.st_mode))
            return unsafe_fail(std::format("hard link to a missing member: {}", py_repr(name)));
        auto out = create_file(to, name);
        if (!out) return std::unexpected(out.error());
        std::array<std::byte, kChunk> buf{};
        for (;;) {
            const ssize_t n = ::read(in.get(), buf.data(), buf.size());
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return fail("io", "read failed");
            if (n == 0) break;
            if (auto w = write_all(out->get(), std::span(buf).first(static_cast<std::size_t>(n))); !w) return w;
        }
        return finish_file(out->get(), static_cast<std::uint32_t>(st.st_mode));
    }

    // engines._links_stay_inside: every link must resolve to dest or below; otherwise remove what was written.
    Status links_stay_inside() {
        std::error_code ec;
        const stdfs::path root = stdfs::weakly_canonical(dest_, ec);
        std::vector<stdfs::path> bad;
        for (auto it = stdfs::recursive_directory_iterator(dest_, ec); !ec && it != stdfs::recursive_directory_iterator();
             it.increment(ec)) {
            if (!it->is_symlink(ec)) continue;
            const stdfs::path real = stdfs::weakly_canonical(it->path(), ec);
            if (ec) { bad.push_back(it->path()); ec.clear(); continue; }
            auto [r, p] = std::mismatch(root.begin(), root.end(), real.begin(), real.end());
            if (r != root.end()) bad.push_back(it->path());
        }
        if (ec) return fail("io", "cannot check the unpacked links");
        if (bad.empty()) return {};
        for (const auto& p : bad) stdfs::remove(p, ec);
        rollback();
        return unsafe_fail(std::format("a link resolves outside the folder: {}", py_repr(stdfs::relative(bad[0], dest_, ec).string())));
    }

    void rollback() noexcept {
        std::error_code ec;
        for (auto it = written_.rbegin(); it != written_.rend(); ++it) stdfs::remove(*it, ec);
        for (auto it = created_dirs_.rbegin(); it != created_dirs_.rend(); ++it) stdfs::remove(*it, ec);   // only if empty
    }

private:
    stdfs::path join(const std::vector<std::string>& parts) const {
        stdfs::path p = dest_;
        for (const auto& s : parts) p /= s;
        return p;
    }
    stdfs::path dest_;
    fs::Fd root_;
    std::vector<stdfs::path> written_;
    std::vector<stdfs::path> created_dirs_;
};
#else   // ASTRALA_WINDOWS
// Writes members below a directory without following any reparse point on the way. Windows has no openat: every
// file is opened with fs::open_beneath (one component at a time relative to the folder handle above, each refused if
// it is a reparse point: symlink, junction, mount point; 8.3 short names, device names, streams and trailing dots or
// spaces refused by base). Folders are checked the same way before and after they are created. Files are created
// 0600 (an explicit DACL: this user and SYSTEM); Windows has no execute bit, so the member's mode is not applied.
// Symbolic links in an archive are refused: creating them needs a privilege, and a link on Windows can also be a
// junction that std::filesystem would follow (base fs::remove_tree exists for that reason).
class Writer {
public:
    explicit Writer(stdfs::path dest) : dest_(std::move(dest)) {}

    Status open_root() {
        if (auto st = fs::create_directories(dest_, 0755); !st) return st;
        const DWORD a = ::GetFileAttributesW(dest_.c_str());
        if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY) == 0 || (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            return fail("io", std::format("cannot open {}: not a plain folder", dest_.string()));
        return {};
    }

    // The folder for parts[0..n) exists below dest (created as needed), no step a reparse point.
    Status ensure_dirs(const std::vector<std::string>& parts, std::size_t n, std::string_view name) {
        std::string rel;
        for (std::size_t i = 0; i < n; ++i) {
            rel += (rel.empty() ? "" : "/") + parts[i];
            auto st = plain_dir(rel);
            if (!st) return std::unexpected(st.error());
            if (*st) continue;
            const stdfs::path p = join_n(parts, i + 1);
            if (::CreateDirectoryW(p.c_str(), nullptr) == FALSE && ::GetLastError() != ERROR_ALREADY_EXISTS)
                return fail("io", std::format("cannot create a folder: error {}", ::GetLastError()));
            created_dirs_.push_back(p);
            auto again = plain_dir(rel);
            if (!again || !*again) return unsafe_fail(std::format("path leaves the folder: {}", py_repr(name)));
        }
        return {};
    }

    Status directory(const std::vector<std::string>& parts, std::string_view name) {
        if (parts.empty()) return {};
        return ensure_dirs(parts, parts.size(), name);
    }

    Result<fs::Fd> create_file(const std::vector<std::string>& parts, std::string_view name) {
        if (parts.empty()) return unsafe_fail(std::format("absolute or empty path: {}", py_repr(name)));
        if (auto st = ensure_dirs(parts, parts.size() - 1, name); !st) return std::unexpected(st.error());
        const std::string rel = rel_of(parts);
        // An existing leaf is replaced unless it is a folder (as clear_leaf does); a reparse point is removed itself.
        const stdfs::path leaf = join_n(parts, parts.size());
        const DWORD a = ::GetFileAttributesW(leaf.c_str());
        if (a != INVALID_FILE_ATTRIBUTES) {
            if ((a & FILE_ATTRIBUTE_DIRECTORY) != 0 && (a & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
                return unsafe_fail(std::format("a file replaces a folder: {}", py_repr(name)));
            if (auto r = fs::remove_tree(leaf); !r) return fail("io", std::format("cannot replace {}", py_repr(name)));
        }
        auto fd = fs::open_beneath(dest_, rel, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (!fd) {
            if (fd.error().code == "invalid" || fd.error().code == "forbidden" || fd.error().code == "symlink")
                return unsafe_fail(std::format("path leaves the folder: {}", py_repr(name)));
            return fail("io", std::format("cannot write {}: {}", py_repr(name), fd.error().message));
        }
        written_.push_back(leaf);
        return std::move(*fd);
    }

    static Status write_all(int fd, std::span<const std::byte> data) {
        const auto h = reinterpret_cast<HANDLE>(::_get_osfhandle(fd));   // C API boundary
        if (h == INVALID_HANDLE_VALUE) return fail("io", "write failed: bad descriptor");
        while (!data.empty()) {
            DWORD n = 0;
            const auto want = static_cast<DWORD>(std::min<std::size_t>(data.size(), 1U << 30));
            if (::WriteFile(h, data.data(), want, &n, nullptr) == FALSE)
                return fail("io", std::format("write failed: error {}", ::GetLastError()));
            data = data.subspan(n);
        }
        return {};
    }

    static Status finish_file(int, std::uint32_t) { return {}; }   // no execute bit on Windows; the DACL is set at creation

    Status symlink(const std::vector<std::string>&, std::string_view name, const std::string&) {
        return fail("unavailable", std::format("The archive holds a symbolic link ({}); links are not unpacked on Windows.",
                                               py_repr(name)), 503);
    }

    Status copy(const std::vector<std::string>& from, const std::vector<std::string>& to, std::string_view name) {
        auto in = fs::open_beneath(dest_, rel_of(from), O_RDONLY);
        if (!in) return unsafe_fail(std::format("hard link to a missing member: {}", py_repr(name)));
        const auto h = reinterpret_cast<HANDLE>(::_get_osfhandle(in->get()));   // C API boundary
        BY_HANDLE_FILE_INFORMATION info{};
        if (h == INVALID_HANDLE_VALUE || ::GetFileInformationByHandle(h, &info) == FALSE ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            return unsafe_fail(std::format("hard link to a missing member: {}", py_repr(name)));
        auto out = create_file(to, name);
        if (!out) return std::unexpected(out.error());
        std::array<std::byte, kChunk> buf{};
        for (;;) {
            DWORD n = 0;
            if (::ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) == FALSE) return fail("io", "read failed");
            if (n == 0) break;
            if (auto w = write_all(out->get(), std::span(buf).first(n)); !w) return w;
        }
        return {};
    }

    // No link is ever written here; checked anyway (a reparse point found below dest is removed and refused).
    Status links_stay_inside() {
        std::error_code ec;
        std::vector<stdfs::path> bad;
        for (auto it = stdfs::recursive_directory_iterator(dest_, ec); !ec && it != stdfs::recursive_directory_iterator();
             it.increment(ec)) {
            const DWORD a = ::GetFileAttributesW(it->path().c_str());
            if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                bad.push_back(it->path());
                it.disable_recursion_pending();
            }
        }
        if (ec) return fail("io", "cannot check the unpacked links");
        if (bad.empty()) return {};
        for (const auto& p : bad) (void)fs::remove_tree(p);
        rollback();
        return unsafe_fail(std::format("a link resolves outside the folder: {}", py_repr(stdfs::relative(bad[0], dest_, ec).string())));
    }

    void rollback() noexcept {
        std::error_code ec;
        for (auto it = written_.rbegin(); it != written_.rend(); ++it) stdfs::remove(*it, ec);
        for (auto it = created_dirs_.rbegin(); it != created_dirs_.rend(); ++it) stdfs::remove(*it, ec);   // only if empty
    }

private:
    // True if rel is an existing plain folder below dest (no step a reparse point), false if it does not exist.
    Result<bool> plain_dir(const std::string& rel) const {
        auto fd = fs::open_beneath(dest_, rel, O_RDONLY);
        if (!fd) {
            const DWORD a = ::GetFileAttributesW(join_rel(rel).c_str());
            if (a == INVALID_FILE_ATTRIBUTES) return false;
            return unsafe_fail(std::format("path leaves the folder: {}", py_repr(rel)));
        }
        const auto h = reinterpret_cast<HANDLE>(::_get_osfhandle(fd->get()));   // C API boundary
        BY_HANDLE_FILE_INFORMATION info{};
        if (h == INVALID_HANDLE_VALUE || ::GetFileInformationByHandle(h, &info) == FALSE ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            return unsafe_fail(std::format("path leaves the folder: {}", py_repr(rel)));
        return true;
    }
    stdfs::path join_rel(const std::string& rel) const { return dest_ / stdfs::path(rel); }
    static std::string rel_of(const std::vector<std::string>& parts) {
        std::string rel;
        for (const auto& s : parts) rel += (rel.empty() ? "" : "/") + s;
        return rel;
    }
    stdfs::path join_n(const std::vector<std::string>& parts, std::size_t n) const {
        stdfs::path p = dest_;
        for (std::size_t i = 0; i < n; ++i) p /= parts[i];
        return p;
    }
    stdfs::path dest_;
    std::vector<stdfs::path> written_;
    std::vector<stdfs::path> created_dirs_;
};
#endif

Result<std::unique_ptr<ByteSource>> open_tar(const stdfs::path& archive, bool gz, const ExtractLimits& limits) {
    auto src = file_source(archive);
    if (!src) return std::unexpected(src.error());
    if (!gz) return std::move(*src);
    // Headers and padding count as well: allow one header block per entry on top of the data total.
    std::uint64_t cap = limits.max_total;
    if (__builtin_add_overflow(cap, static_cast<std::uint64_t>(limits.max_entries) * 3 * kTarBlock + 2 * kTarBlock + kTarMaxPaxBytes, &cap))
        cap = UINT64_MAX;
    return gunzip_source(std::move(*src), cap);
}

Result<std::vector<std::string>> extract_tar(const stdfs::path& archive, const stdfs::path& dest, bool gz,
                                             const ExtractLimits& limits) {
    // Pass 1: check every member before anything is written.
    std::vector<std::string> names;
    std::set<std::string> files;   // normalised names of regular files seen so far (hard-link targets)
    {
        auto src = open_tar(archive, gz, limits);
        if (!src) return std::unexpected(src.error());
        TarReader reader(**src, limits);
        std::uint64_t total = 0;
        for (;;) {
            auto e = reader.next();
            if (!e) return std::unexpected(e.error());
            if (!*e) break;
            const TarEntry& m = **e;
            if (auto why = member_name_problem(m.name)) return unsafe_fail(*why);
            const auto parts = member_parts(m.name);
            std::string norm;
            for (const auto& p : parts) norm += (norm.empty() ? "" : "/") + p;
            if (m.kind == TarEntry::Kind::symlink) {
                if (auto why = link_problem(m.name, m.link)) return unsafe_fail(*why);
            } else if (m.kind == TarEntry::Kind::hardlink) {
                if (auto why = member_name_problem(m.link)) return unsafe_fail(*why);
                std::string target;
                for (const auto& p : member_parts(m.link)) target += (target.empty() ? "" : "/") + p;
                if (!files.contains(target)) return unsafe_fail(std::format("hard link to a missing member: {}", py_repr(m.link)));
                files.insert(norm);
            } else if (m.kind == TarEntry::Kind::file) {
                if (parts.empty()) return unsafe_fail(std::format("absolute or empty path: {}", py_repr(m.name)));
                files.insert(norm);
            }
            if (__builtin_add_overflow(total, m.size, &total) || total > limits.max_total)
                return unsafe_fail("archive too large when unpacked");
            names.push_back(m.name);
        }
    }
    // Pass 2: write.
    Writer w(dest);
    if (auto st = w.open_root(); !st) return std::unexpected(st.error());
    auto src = open_tar(archive, gz, limits);
    if (!src) return std::unexpected(src.error());
    TarReader reader(**src, limits);
    auto run = [&]() -> Status {
        for (;;) {
            auto e = reader.next();
            if (!e) return std::unexpected(e.error());
            if (!*e) return {};
            const TarEntry& m = **e;
            if (auto why = member_name_problem(m.name)) return unsafe_fail(*why);   // the file cannot change, but check again
            const auto parts = member_parts(m.name);
            switch (m.kind) {
                case TarEntry::Kind::directory:
                    if (auto st = w.directory(parts, m.name); !st) return st;
                    break;
                case TarEntry::Kind::symlink:
                    if (auto why = link_problem(m.name, m.link)) return unsafe_fail(*why);
                    if (auto st = w.symlink(parts, m.name, m.link); !st) return st;
                    break;
                case TarEntry::Kind::hardlink:
                    if (auto st = w.copy(member_parts(m.link), parts, m.name); !st) return st;
                    break;
                case TarEntry::Kind::file: {
                    auto fd = w.create_file(parts, m.name);
                    if (!fd) return std::unexpected(fd.error());
                    const int raw = fd->get();
                    if (auto st = reader.read_data([raw](std::span<const std::byte> d) { return Writer::write_all(raw, d); }); !st)
                        return st;
                    if (auto st = Writer::finish_file(raw, m.mode); !st) return st;
                    break;
                }
            }
        }
    };
    if (auto st = run(); !st) {
        w.rollback();
        return std::unexpected(st.error());
    }
    if (auto st = w.links_stay_inside(); !st) return std::unexpected(st.error());
    return names;
}

constexpr std::uint32_t kIfMt = 0170000, kIfLnk = 0120000, kIfReg = 0100000, kIfDir = 0040000;

Result<std::vector<std::string>> extract_zip(const stdfs::path& archive, const stdfs::path& dest, const ExtractLimits& limits) {
    docs::ZipLimits zl;
    zl.max_entries = limits.max_entries;
    zl.max_entry_bytes = limits.max_member;
    zl.max_total_bytes = UINT64_MAX;    // checked here against the declared sizes, and by the stream below
    zl.max_name_bytes = kTarMaxNameBytes;
    auto zip = docs::ZipReader::open_file(archive, zl);
    if (!zip) return unsafe_fail("not a zip or tar archive");
    std::vector<std::string> names;
    std::map<std::string, std::string> links;
    std::uint64_t total = 0;
    for (const auto& e : zip->entries()) {   // check everything before writing anything
        if (auto why = member_name_problem(e.name)) return unsafe_fail(*why);
        const std::uint32_t mode = (e.external_attr >> 16) & kIfMt;
        if (mode == kIfLnk) {
            if (e.uncompressed_size > kMaxLinkPayload) return unsafe_fail(std::format("link points outside: {}", py_repr(e.name)));
            auto target = zip->read(e);
            if (!target) return std::unexpected(target.error());
            if (auto why = link_problem(e.name, *target)) return unsafe_fail(*why);
            links[e.name] = std::move(*target);
        } else if (mode != 0 && mode != kIfReg && mode != kIfDir) {
            return unsafe_fail(std::format("special file: {}", py_repr(e.name)));
        }
        if (__builtin_add_overflow(total, e.uncompressed_size, &total) || total > limits.max_total)
            return unsafe_fail("archive too large when unpacked");
    }
    Writer w(dest);
    if (auto st = w.open_root(); !st) return std::unexpected(st.error());
    auto run = [&]() -> Status {
        for (const auto& e : zip->entries()) {
            const auto parts = member_parts(e.name);
            const std::uint32_t mode = (e.external_attr >> 16) & kIfMt;
            if (e.is_dir || mode == kIfDir) {
                if (auto st = w.directory(parts, e.name); !st) return st;
                names.push_back(e.name);
                continue;
            }
            if (mode == kIfLnk) {
                if (auto st = w.symlink(parts, e.name, links[e.name]); !st) return st;
            } else {
                auto fd = w.create_file(parts, e.name);
                if (!fd) return std::unexpected(fd.error());
                const int raw = fd->get();
                if (auto st = zip->stream(e, [raw](std::span<const std::byte> d) { return Writer::write_all(raw, d); }); !st)
                    return st;
                if (auto st = Writer::finish_file(raw, (e.external_attr >> 16) & 0777U); !st) return st;
            }
            names.push_back(e.name);
        }
        return {};
    };
    if (auto st = run(); !st) {
        w.rollback();
        return std::unexpected(st.error());
    }
    if (auto st = w.links_stay_inside(); !st) return std::unexpected(st.error());
    return names;
}

}   // namespace

Result<std::vector<std::string>> safe_extract(const stdfs::path& archive, const stdfs::path& dest, const ExtractLimits& limits) {
    auto format = sniff(archive);
    if (!format) return std::unexpected(format.error());
    switch (*format) {
        case Format::zip: return extract_zip(archive, dest, limits);
        case Format::gzip_tar: return extract_tar(archive, dest, true, limits);
        case Format::tar: return extract_tar(archive, dest, false, limits);
        case Format::unknown: break;
    }
    return unsafe_fail("not a zip or tar archive");
}

}   // namespace astrala::appmgmt
