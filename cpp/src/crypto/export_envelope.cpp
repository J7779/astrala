// Encrypted export container (STREAM over AES-256-GCM, scrypt key).
// Python reference: astrala/dataops.py (_derive, _nonce, encrypt_file, is_encrypted, decrypt_file, ENC_MAGIC,
// CHUNK, SCRYPT_N/R/P) — same bytes, same checks, same messages.
#include "astrala/crypto/export_envelope.hpp"

#if ASTRALA_WINDOWS
#include "private_file_windows.hpp"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <fstream>
#include <system_error>
#include <utility>

namespace astrala::crypto {
namespace {

constexpr std::size_t kMagicSize = kExportMagic.size();   // 13
static_assert(kMagicSize == 13);

Result<Aes256Gcm> derive_aead(std::string_view password, ByteView salt, const ScryptParams& prm) {
    if (prm.n < kExportMinN || prm.n > kExportMaxN || prm.r < 1 || prm.r > 32 || prm.p < 1 || prm.p > 16 ||
        !validate_scrypt_params(prm)) {
        return fail("invalid", "The archive's key-derivation settings are out of range.", 400);
    }
    SecureBytes key(kAes256KeySize);
    if (auto st = scrypt(as_bytes(password), salt, prm, key.span()); !st) return std::unexpected(st.error());
    return Aes256Gcm::create(key.view());
}

std::array<std::byte, kGcmNonceSize> nonce_for(ByteView prefix, std::uint64_t counter, bool last) noexcept {
    std::array<std::byte, kGcmNonceSize> n{};
    std::ranges::copy(prefix, n.begin());
    for (std::size_t i = 0; i < 4; ++i) n[kExportPrefixSize + i] = static_cast<std::byte>((counter >> (24 - 8 * i)) & 0xFF);
    n[11] = last ? std::byte{1} : std::byte{0};
    return n;
}

ByteView prefix_of(const std::array<std::byte, kExportHeaderSize>& h) noexcept {
    return ByteView(h).subspan(kMagicSize + 6 + kExportSaltSize, kExportPrefixSize);
}

#if ASTRALA_WINDOWS
// Windows: an owned file HANDLE with the same interface (private DACL instead of mode 0600, no reparse point followed).
class Fd {
public:
    explicit Fd(winpriv::Handle h) noexcept : h_(std::move(h)) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& o) noexcept = default;
    Fd& operator=(Fd&&) = delete;
    ~Fd() = default;
    [[nodiscard]] Status write_all(ByteView data) const noexcept {
        if (!winpriv::write_all(h_.get(), data.data(), data.size())) return fail("io", "Could not write the output file.", 500);
        return {};
    }
    [[nodiscard]] Status close() noexcept {
        const bool ok = ::FlushFileBuffers(h_.get()) != 0;
        h_.reset();
        if (!ok) return fail("io", "Could not write the output file.", 500);
        return {};
    }

private:
    winpriv::Handle h_;
};

Result<Fd> create_private(const std::filesystem::path& dst) {
    winpriv::Handle h(winpriv::open_private(dst, winpriv::Open::kCreateOrTrunc));
    if (!h.valid()) return fail("io", "Could not create the output file.", 500);
    return Fd(std::move(h));
}
#else
// Owned POSIX file descriptor.
class Fd {
public:
    explicit Fd(int fd) noexcept : fd_(fd) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    Fd& operator=(Fd&&) = delete;
    ~Fd() {
        if (fd_ >= 0) ::close(fd_);
    }
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] Status write_all(ByteView data) const noexcept {
        while (!data.empty()) {
            const ssize_t n = ::write(fd_, data.data(), data.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return fail("io", "Could not write the output file.", 500);
            data = data.subspan(static_cast<std::size_t>(n));
        }
        return {};
    }
    [[nodiscard]] Status close() noexcept {
        const int fd = fd_;
        fd_ = -1;
        if (::fsync(fd) != 0 || ::close(fd) != 0) return fail("io", "Could not write the output file.", 500);
        return {};
    }

private:
    int fd_;
};

Result<Fd> create_private(const std::filesystem::path& dst) {
    Fd fd(::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, S_IRUSR | S_IWUSR));
    if (fd.get() < 0) return fail("io", "Could not create the output file.", 500);
    if (::fchmod(fd.get(), S_IRUSR | S_IWUSR) != 0) return fail("io", "Could not create the output file.", 500);
    return fd;
}
#endif

// Reads up to out.size() bytes; returns the count (short only at end of file).
std::size_t read_some(std::ifstream& in, std::span<std::byte> out) {
    in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));   // C++ stream boundary
    return static_cast<std::size_t>(in.gcount());
}

bool at_eof(std::ifstream& in) { return in.peek() == std::ifstream::traits_type::eof(); }

void remove_quietly(const std::filesystem::path& p) noexcept {
    std::error_code ec;
    std::filesystem::remove(p, ec);
}

}   // namespace

Result<ExportSealer> ExportSealer::create(std::string_view password) {
    std::array<std::byte, kExportSaltSize> salt{};
    std::array<std::byte, kExportPrefixSize> prefix{};
    if (auto st = random_fill(salt); !st) return std::unexpected(st.error());
    if (auto st = random_fill(prefix); !st) return std::unexpected(st.error());
    return create_with(password, salt, prefix, kExportScrypt);
}

Result<ExportSealer> ExportSealer::create_with(std::string_view password, std::span<const std::byte, kExportSaltSize> salt,
                                               std::span<const std::byte, kExportPrefixSize> prefix,
                                               const ScryptParams& prm) {
    if (password.empty()) return fail("invalid", "A password is required.", 400);
    auto aead = derive_aead(password, salt, prm);
    if (!aead) return std::unexpected(aead.error());
    ExportSealer s(std::move(*aead));
    auto it = std::ranges::copy(as_bytes(kExportMagic), s.header_.begin()).out;
    const auto n = static_cast<std::uint32_t>(prm.n);   // <= kExportMaxN
    for (int shift = 24; shift >= 0; shift -= 8) *it++ = static_cast<std::byte>((n >> shift) & 0xFF);
    *it++ = static_cast<std::byte>(prm.r);
    *it++ = static_cast<std::byte>(prm.p);
    it = std::ranges::copy(salt, it).out;
    std::ranges::copy(prefix, it);
    return s;
}

Result<Bytes> ExportSealer::seal_chunk(ByteView chunk, bool last) {
    if (done_) return fail("invalid", "The archive is already complete.");
    if (chunk.size() > kExportChunk || (!last && chunk.size() != kExportChunk))
        return fail("invalid", "Export chunks must be 1 MiB except the last one.");
    if (counter_ >= kExportMaxChunks) return fail("limit", "Archive too large to encrypt.", 400);
    const auto nonce = nonce_for(prefix_of(header_), counter_, last);
    auto sealed = aead_->seal(nonce, chunk, header_);
    if (!sealed) return std::unexpected(sealed.error());
    ++counter_;
    done_ = last;
    return sealed;
}

Result<ExportOpener> ExportOpener::create(ByteView header, std::string_view password) {
    if (password.empty()) return fail("invalid", "This backup is encrypted: enter its password.", 400);
    if (header.size() != kExportHeaderSize || !is_encrypted_export(header))
        return fail("invalid", "Not an encrypted Astrala backup.", 400);
    std::uint32_t n = 0;
    for (std::size_t i = 0; i < 4; ++i) n = (n << 8) | std::to_integer<std::uint32_t>(header[kMagicSize + i]);
    const ScryptParams prm{n, std::to_integer<std::uint32_t>(header[kMagicSize + 4]), std::to_integer<std::uint32_t>(header[kMagicSize + 5])};
    auto aead = derive_aead(password, header.subspan(kMagicSize + 6, kExportSaltSize), prm);
    if (!aead) return std::unexpected(aead.error());
    ExportOpener o(std::move(*aead));
    std::ranges::copy(header, o.header_.begin());
    return o;
}

Result<SecureBytes> ExportOpener::open_chunk(ByteView sealed, bool last) {
    if (done_) return fail("invalid", "The encrypted backup has data after its end.", 400);
    if (sealed.size() > kExportSealedChunk || (!last && sealed.size() != kExportSealedChunk) || sealed.size() < kGcmTagSize)
        return fail("invalid", "The encrypted backup is damaged or was changed.", 400);
    if (counter_ >= kExportMaxChunks) return fail("invalid", "The encrypted backup is damaged or was changed.", 400);
    const auto nonce = nonce_for(prefix_of(header_), counter_, last);
    auto plain = aead_->open(nonce, sealed, header_);
    if (!plain) {
        if (counter_ == 0) return fail("auth", "Wrong password, or the backup is damaged.", 400);
        return fail("auth", "The encrypted backup is damaged or was changed.", 400);
    }
    ++counter_;
    done_ = last;
    return plain;
}

bool is_encrypted_export(ByteView head) noexcept {
    return head.size() >= kMagicSize && std::ranges::equal(head.first(kMagicSize), as_bytes(kExportMagic));
}

Result<Bytes> encrypt_export(ByteView plaintext, std::string_view password) {
    auto s = ExportSealer::create(password);
    if (!s) return std::unexpected(s.error());
    Bytes out(s->header().begin(), s->header().end());
    std::size_t off = 0;
    for (;;) {
        const std::size_t n = std::min(kExportChunk, plaintext.size() - off);
        const bool last = off + n >= plaintext.size();
        auto c = s->seal_chunk(plaintext.subspan(off, n), last);
        if (!c) return std::unexpected(c.error());
        out.insert(out.end(), c->begin(), c->end());
        off += n;
        if (last) break;
    }
    return out;
}

Result<Bytes> decrypt_export(ByteView container, std::string_view password, std::uint64_t limit) {
    if (password.empty()) return fail("invalid", "This backup is encrypted: enter its password.", 400);
    if (container.size() < kExportHeaderSize || !is_encrypted_export(container))
        return fail("invalid", "Not an encrypted Astrala backup.", 400);
    auto o = ExportOpener::create(container.first(kExportHeaderSize), password);
    if (!o) return std::unexpected(o.error());
    Bytes out;
    ByteView rest = container.subspan(kExportHeaderSize);
    while (!rest.empty()) {
        const std::size_t n = std::min(kExportSealedChunk, rest.size());
        auto p = o->open_chunk(rest.first(n), n == rest.size());
        if (!p) return std::unexpected(p.error());
        if (limit != 0 && out.size() + p->size() > limit) return fail("limit", "The backup is larger than allowed.", 400);
        out.insert(out.end(), p->view().begin(), p->view().end());
        rest = rest.subspan(n);
    }
    if (!o->finished()) return fail("invalid", "The encrypted backup is truncated.", 400);
    return out;
}

Status encrypt_export_file(const std::filesystem::path& src, const std::filesystem::path& dst, std::string_view password) {
    auto s = ExportSealer::create(password);
    if (!s) return std::unexpected(s.error());
    std::ifstream in(src, std::ios::binary);
    if (!in) return fail("io", "Could not read the archive.", 500);
    auto fd = create_private(dst);
    if (!fd) return std::unexpected(fd.error());
    auto run = [&]() -> Status {
        if (auto st = fd->write_all(s->header()); !st) return st;
        SecureBytes buf(kExportChunk);
        for (;;) {
            const std::size_t n = read_some(in, buf.span());
            if (in.bad()) return fail("io", "Could not read the archive.", 500);
            const bool last = at_eof(in);
            if (!last && n != kExportChunk) return fail("io", "Could not read the archive.", 500);
            auto c = s->seal_chunk(buf.view().first(n), last);
            if (!c) return std::unexpected(c.error());
            if (auto st = fd->write_all(*c); !st) return st;
            if (last) break;
        }
        return fd->close();
    };
    auto st = run();
    if (!st) remove_quietly(dst);
    return st;
}

Status decrypt_export_file(const std::filesystem::path& src, const std::filesystem::path& dst, std::string_view password,
                           std::uint64_t limit) {
    if (password.empty()) return fail("invalid", "This backup is encrypted: enter its password.", 400);
    std::ifstream in(src, std::ios::binary);
    if (!in) return fail("io", "Could not read the backup.", 500);
    std::array<std::byte, kExportHeaderSize> header{};
    if (read_some(in, header) != header.size() || !is_encrypted_export(header))
        return fail("invalid", "Not an encrypted Astrala backup.", 400);
    auto o = ExportOpener::create(header, password);
    if (!o) return std::unexpected(o.error());
    auto fd = create_private(dst);
    if (!fd) return std::unexpected(fd.error());
    auto run = [&]() -> Status {
        Bytes buf(kExportSealedChunk);
        std::uint64_t written = 0;
        for (;;) {
            const std::size_t n = read_some(in, buf);
            if (in.bad()) return fail("io", "Could not read the backup.", 500);
            if (n == 0) break;
            auto p = o->open_chunk(ByteView(buf).first(n), at_eof(in));
            if (!p) return std::unexpected(p.error());
            written += p->size();
            if (limit != 0 && written > limit) return fail("limit", "The backup is larger than allowed.", 400);
            if (auto st = fd->write_all(p->view()); !st) return st;
        }
        if (!o->finished()) return fail("invalid", "The encrypted backup is truncated.", 400);
        return fd->close();
    };
    auto st = run();
    if (!st) remove_quietly(dst);
    return st;
}

}   // namespace astrala::crypto
