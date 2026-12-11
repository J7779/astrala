// The encrypted export container (".zip.enc") of astrala/dataops.py — the crypto envelope only (zip is another
// library). Byte-for-byte the Python format, so either implementation reads the other's files:
//
//   header (42 bytes) = "ASTRALA-ENC1\n" || n (uint32 BE) || r (uint8) || p (uint8) || salt (16) || prefix (7)
//   key               = scrypt(password UTF-8, salt, n, r, p, 32)            (written with n=2^15, r=8, p=1)
//   then chunks       : AES-256-GCM(key, nonce = prefix || counter (uint32 BE) || last (0x00 / 0x01),
//                                   plaintext chunk of 1 MiB (the last one may be shorter or empty),
//                                   aad = the whole 42-byte header)  ->  chunk || 16-byte tag
//
// Every chunk but the last is exactly 1 MiB + 16 bytes; the last one carries last = 1 and must end the file
// (STREAM construction: truncation, reordering and appending are all detected).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>

#include "astrala/crypto/aead.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/kdf.hpp"

namespace astrala::crypto {

inline constexpr std::string_view kExportMagic = "ASTRALA-ENC1\n";                 // ENC_MAGIC
inline constexpr std::size_t kExportSaltSize = 16;
inline constexpr std::size_t kExportPrefixSize = 7;
inline constexpr std::size_t kExportHeaderSize = 13 + 6 + kExportSaltSize + kExportPrefixSize;   // 42
inline constexpr std::size_t kExportChunk = 1024 * 1024;                             // CHUNK
inline constexpr std::size_t kExportSealedChunk = kExportChunk + kGcmTagSize;
inline constexpr ScryptParams kExportScrypt{std::uint64_t{1} << 15, 8, 1};          // SCRYPT_N, _R, _P
inline constexpr std::uint64_t kExportMinN = std::uint64_t{1} << 10;                // dataops._derive bounds
inline constexpr std::uint64_t kExportMaxN = std::uint64_t{1} << 20;
inline constexpr std::uint64_t kExportMaxChunks = std::uint64_t{1} << 32;          // counter is 32 bits

// Writes the container incrementally: header() first, then seal_chunk() for each chunk in order.
class ExportSealer {
public:
    // Fresh random salt and nonce prefix; key derived with kExportScrypt. Error for an empty password.
    [[nodiscard]] static Result<ExportSealer> create(std::string_view password);
    // Deterministic variant for tests and fixtures (explicit salt, prefix and parameters).
    [[nodiscard]] static Result<ExportSealer> create_with(std::string_view password, std::span<const std::byte, kExportSaltSize> salt,
                                                          std::span<const std::byte, kExportPrefixSize> prefix,
                                                          const ScryptParams& params);
    [[nodiscard]] ByteView header() const noexcept { return header_; }
    // The sealed form of the next chunk. Non-last chunks must be exactly kExportChunk bytes; the last one 0..kExportChunk.
    // Nothing may follow a last chunk.
    [[nodiscard]] Result<Bytes> seal_chunk(ByteView chunk, bool last);

private:
    ExportSealer(std::optional<Aes256Gcm> aead) : aead_(std::move(aead)) {}
    std::optional<Aes256Gcm> aead_;
    std::array<std::byte, kExportHeaderSize> header_{};
    std::uint64_t counter_ = 0;
    bool done_ = false;
};

// Reads the container incrementally: create() from the header, then open_chunk() for each sealed chunk.
class ExportOpener {
public:
    // Parses and checks the header (magic, scrypt bounds of dataops._derive plus the kdf memory cap) and derives the
    // key. Errors carry Python's messages ("Not an encrypted Astrala backup.", ...).
    [[nodiscard]] static Result<ExportOpener> create(ByteView header, std::string_view password);
    // The plaintext of the next sealed chunk; `last` is true when the chunk ends the input. Non-last chunks must be
    // exactly kExportSealedChunk bytes. A tag failure on the first chunk reads "Wrong password, or the backup is
    // damaged.", later ones "The encrypted backup is damaged or was changed."
    [[nodiscard]] Result<SecureBytes> open_chunk(ByteView sealed, bool last);
    [[nodiscard]] bool finished() const noexcept { return done_; }

private:
    ExportOpener(std::optional<Aes256Gcm> aead) : aead_(std::move(aead)) {}
    std::optional<Aes256Gcm> aead_;
    std::array<std::byte, kExportHeaderSize> header_{};
    std::uint64_t counter_ = 0;
    bool done_ = false;
};

// True when `head` starts with the container magic (Python dataops.is_encrypted).
[[nodiscard]] bool is_encrypted_export(ByteView head) noexcept;

// Whole-buffer helpers.
[[nodiscard]] Result<Bytes> encrypt_export(ByteView plaintext, std::string_view password);
// `limit` > 0 refuses output larger than `limit` bytes ("The backup is larger than allowed.").
[[nodiscard]] Result<Bytes> decrypt_export(ByteView container, std::string_view password, std::uint64_t limit = 0);

// File helpers (Python dataops.encrypt_file / decrypt_file). The output is created with mode 0600 (replacing an
// existing file); on any error the partial output file is removed.
[[nodiscard]] Status encrypt_export_file(const std::filesystem::path& src, const std::filesystem::path& dst,
                                         std::string_view password);
[[nodiscard]] Status decrypt_export_file(const std::filesystem::path& src, const std::filesystem::path& dst,
                                         std::string_view password, std::uint64_t limit = 0);

}   // namespace astrala::crypto
