#define __STDC_WANT_LIB_EXT1__ 1
// Key files of tools/sign_update_feed.py (Ed25519 PKCS#8 PEM) and tools/dev_license.py (P-256 PKCS#8 PEM).
#include "keyfile.hpp"

#if ASTRALA_MACOS
#include <Security/Security.h>
#endif
#if ASTRALA_WINDOWS
#include "private_file_windows.hpp"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <format>
#include <system_error>

#include "astrala/base/encoding.hpp"
#include "astrala/crypto/der.hpp"
#if ASTRALA_MACOS
#include "astrala/license/cf.hpp"
#else
#include "astrala/crypto/signature.hpp"
#endif
#include "ed25519_sign.hpp"

namespace astrala::buildtools {
namespace stdfs = std::filesystem;
namespace der = crypto::der;
#if ASTRALA_MACOS
using license::CFRef;
#endif

namespace {

void wipe_vec(std::vector<std::byte>& v) noexcept { crypto::secure_wipe(std::span<std::byte>(v)); }
// Zeroes the characters (the string keeps its length, as before).
void wipe_str(std::string& s) noexcept { crypto::secure_wipe(std::as_writable_bytes(std::span(s))); }

std::string_view as_text(crypto::ByteView b) noexcept {
    // Documented boundary: std::byte and char have the same representation.
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}

crypto::ByteView as_bv(license::ByteView b) noexcept {
    return {reinterpret_cast<const std::byte*>(b.data()), b.size()};
}

// The DER of the single PRIVATE KEY block of a PEM text (wiped by the caller).
Result<der::Pem> private_key_pem(crypto::ByteView text) {
    auto pem = der::parse_pem(as_text(text));
    if (!pem) return fail("invalid", "not a PEM private key file");
    if (pem->label != "PRIVATE KEY") {
        wipe_vec(pem->der);
        return fail("invalid", "not an unencrypted PKCS#8 private key (PRIVATE KEY)");
    }
    return pem;
}

}   // namespace

bool inside_tree(const stdfs::path& root, const stdfs::path& path) {
    std::error_code ec;
    const stdfs::path r = stdfs::weakly_canonical(stdfs::absolute(root, ec), ec);
    const stdfs::path p = stdfs::weakly_canonical(stdfs::absolute(path, ec), ec);
    auto ri = r.begin(), pi = p.begin();
    for (; ri != r.end(); ++ri, ++pi) {
        if (ri->empty()) continue;   // trailing separator
        if (pi == p.end() || *ri != *pi) return false;
    }
    return true;
}

#if ASTRALA_WINDOWS
// Windows: the same three functions on file HANDLEs. A mode without group/other bits (0600) is the owner-only DACL;
// another mode (0644) leaves the folder's inherited DACL. No reparse point is followed when writing.
namespace {
std::string win_error(DWORD e) { return std::system_category().message(static_cast<int>(e)); }
}   // namespace

Result<crypto::SecureBytes> read_secret_file(const stdfs::path& path, std::size_t limit) {
    winpriv::Handle h(winpriv::open_private(path, winpriv::Open::kReadFollow));
    if (!h.valid()) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
            return fail("not_found", std::format("{} does not exist", path.string()));
        if (e == ERROR_CANT_ACCESS_FILE) return fail("invalid", std::format("{} is not a regular file", path.string()));
        return fail("io", std::format("{}: {}", path.string(), win_error(e)));
    }
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(h.get(), &size) || size.QuadPart < 0)
        return fail("invalid", std::format("{} is not a regular file", path.string()));
    if (static_cast<std::uint64_t>(size.QuadPart) > limit)
        return fail("too_large", std::format("{} is larger than {} bytes", path.string(), limit));
    crypto::SecureBytes buf(static_cast<std::size_t>(size.QuadPart));
    std::size_t got = 0;
    auto span = buf.span();
    while (got < span.size()) {
        const std::int64_t n = winpriv::read_some(h.get(), span.data() + got, span.size() - got);
        if (n <= 0) return fail("io", std::format("{}: short read", path.string()));
        got += static_cast<std::size_t>(n);
    }
    return buf;
}

Status write_new_file(const stdfs::path& path, crypto::ByteView data, unsigned mode) {
    std::error_code ec;
    if (path.has_parent_path()) {
        stdfs::create_directories(path.parent_path(), ec);
        if (ec) return fail("io", std::format("cannot create {}: {}", path.parent_path().string(), ec.message()));
    }
    // CREATE_NEW with the owner-only DACL; a public mode keeps the inherited DACL (created as new all the same).
    HANDLE raw = INVALID_HANDLE_VALUE;
    if ((mode & 077u) == 0) {
        raw = winpriv::open_private(path, winpriv::Open::kCreateNew);
    } else {
        raw = ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    }
    winpriv::Handle h(raw);
    if (!h.valid()) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS)
            return fail("exists", std::format("{} exists; not overwritten.", path.string()));
        return fail("io", std::format("{}: {}", path.string(), win_error(e)));
    }
    if (!winpriv::write_all(h.get(), data.data(), data.size()) || !::FlushFileBuffers(h.get()))
        return fail("io", std::format("{}: write failed", path.string()));
    return {};
}

Status write_file_mode(const stdfs::path& path, std::string_view data, unsigned mode) {
    winpriv::Handle h(winpriv::open_private(
        path, (mode & 077u) == 0 ? winpriv::Open::kCreateOrTrunc : winpriv::Open::kCreateOrTruncInherit));
    if (!h.valid()) return fail("io", std::format("{}: {}", path.string(), win_error(::GetLastError())));
    if (!winpriv::write_all(h.get(), data.data(), data.size())) return fail("io", std::format("{}: write failed", path.string()));
    return {};
}
#else
Result<crypto::SecureBytes> read_secret_file(const stdfs::path& path, std::size_t limit) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return fail("not_found", std::format("{} does not exist", path.string()));
        return fail("io", std::format("{}: {}", path.string(), std::strerror(errno)));
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return fail("invalid", std::format("{} is not a regular file", path.string()));
    }
    if (st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) > limit) {
        ::close(fd);
        return fail("too_large", std::format("{} is larger than {} bytes", path.string(), limit));
    }
    crypto::SecureBytes buf(static_cast<std::size_t>(st.st_size));
    std::size_t got = 0;
    auto span = buf.span();
    while (got < span.size()) {
        const ssize_t n = ::read(fd, span.data() + got, span.size() - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ::close(fd);
            return fail("io", std::format("{}: short read", path.string()));
        }
        got += static_cast<std::size_t>(n);
    }
    ::close(fd);
    return buf;
}

Status write_new_file(const stdfs::path& path, crypto::ByteView data, unsigned mode) {
    std::error_code ec;
    if (path.has_parent_path()) {
        stdfs::create_directories(path.parent_path(), ec);
        if (ec) return fail("io", std::format("cannot create {}: {}", path.parent_path().string(), ec.message()));
    }
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, static_cast<mode_t>(mode));
    if (fd < 0) {
        if (errno == EEXIST) return fail("exists", std::format("{} exists; not overwritten.", path.string()));
        return fail("io", std::format("{}: {}", path.string(), std::strerror(errno)));
    }
    std::size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ::close(fd);
            return fail("io", std::format("{}: write failed", path.string()));
        }
        done += static_cast<std::size_t>(n);
    }
    (void)::fchmod(fd, static_cast<mode_t>(mode));
    if (::fsync(fd) != 0 || ::close(fd) != 0) return fail("io", std::format("{}: write failed", path.string()));
    return {};
}

Status write_file_mode(const stdfs::path& path, std::string_view data, unsigned mode) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, static_cast<mode_t>(mode));
    if (fd < 0) return fail("io", std::format("{}: {}", path.string(), std::strerror(errno)));
    std::size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ::close(fd);
            return fail("io", std::format("{}: write failed", path.string()));
        }
        done += static_cast<std::size_t>(n);
    }
    (void)::fchmod(fd, static_cast<mode_t>(mode));
    if (::close(fd) != 0) return fail("io", std::format("{}: write failed", path.string()));
    return {};
}
#endif

// ------------------------------------------------------------------------------------------------ Ed25519

Result<crypto::SecureBytes> load_ed25519_seed(const stdfs::path& path) {
    auto text = read_secret_file(path);
    if (!text) return std::unexpected(text.error());
    auto pem = private_key_pem(text->view());
    if (!pem) return fail("invalid", "That is not an Ed25519 private key.");
    auto p8 = der::parse_pkcs8(pem->der);
    Result<crypto::SecureBytes> out = fail("invalid", "That is not an Ed25519 private key.");
    if (p8 && std::ranges::equal(p8->algorithm, der::kOidEd25519) && !p8->parameters) {
        der::Reader inner(p8->private_key);
        auto seed = inner.expect(der::kOctetString);
        if (seed && inner.empty() && seed->value.size() == kEd25519SeedSize) out = crypto::SecureBytes(seed->value);
    }
    wipe_vec(pem->der);
    return out;
}

crypto::SecureBytes ed25519_pkcs8_pem(crypto::ByteView seed) {
    // SEQUENCE { INTEGER 0, SEQUENCE { OID 1.3.101.112 }, OCTET STRING { OCTET STRING seed } }
    static constexpr std::array<std::byte, 16> kHead{std::byte{0x30}, std::byte{0x2E}, std::byte{0x02}, std::byte{0x01},
                                                      std::byte{0x00}, std::byte{0x30}, std::byte{0x05}, std::byte{0x06},
                                                      std::byte{0x03}, std::byte{0x2B}, std::byte{0x65}, std::byte{0x70},
                                                      std::byte{0x04}, std::byte{0x22}, std::byte{0x04}, std::byte{0x20}};
    std::vector<std::byte> d(kHead.begin(), kHead.end());
    d.insert(d.end(), seed.begin(), seed.end());
    std::string pem = der::to_pem("PRIVATE KEY", d);
    wipe_vec(d);
    crypto::SecureBytes out(crypto::as_bytes(pem));
    wipe_str(pem);
    return out;
}

std::string ed25519_public_base64(crypto::ByteView seed) {
    std::array<std::byte, kEd25519SeedSize> s{};
    std::copy_n(seed.begin(), std::min(seed.size(), s.size()), s.begin());
    const auto pub = ed25519_public_key(s);
    crypto::secure_wipe(s);
    return encoding::base64_encode(as_text(pub));
}

// ------------------------------------------------------------------------------------------------ P-256

namespace {

constexpr std::size_t kX963Private = 97;
constexpr std::size_t kScalar = 32;

#if ASTRALA_MACOS
Result<CFRef<SecKeyRef>> sec_key(const P256Key& key) {
    CFRef<CFDataRef> data = license::cf_data(key.x963.view());
    const void* keys[] = {kSecAttrKeyType, kSecAttrKeyClass, kSecAttrKeySizeInBits};
    int bits = 256;
    CFRef<CFNumberRef> nbits(CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits));
    const void* vals[] = {kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPrivate, nbits.get()};
    CFRef<CFDictionaryRef> attrs = license::cf_dict(keys, vals);
    CFRef<CFErrorRef> err;
    CFRef<SecKeyRef> k(SecKeyCreateWithData(data.get(), attrs.get(), err.out()));
    if (!k) return fail("invalid", "not a valid P-256 private key");
    return k;
}

}   // namespace

Result<P256Key> generate_p256() {
    int bits = 256;
    CFRef<CFNumberRef> nbits(CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits));
    const void* keys[] = {kSecAttrKeyType, kSecAttrKeySizeInBits, kSecAttrIsPermanent};
    const void* vals[] = {kSecAttrKeyTypeECSECPrimeRandom, nbits.get(), kCFBooleanFalse};
    CFRef<CFDictionaryRef> attrs = license::cf_dict(keys, vals);
    CFRef<CFErrorRef> err;
    CFRef<SecKeyRef> k(SecKeyCreateRandomKey(attrs.get(), err.out()));
    if (!k) return fail("io", "could not generate a P-256 key");
    CFRef<CFDataRef> ext(SecKeyCopyExternalRepresentation(k.get(), err.out()));
    const auto bytes = license::cf_bytes(ext.get());
    if (bytes.size() != kX963Private || bytes[0] != 0x04) return fail("io", "unexpected key representation");
    P256Key out{license::SecureBytes(bytes), {}};
    std::copy_n(bytes.begin(), out.point.size(), out.point.begin());
    // The CFData copy is released here; Security.framework's own copies cannot be wiped by us.
    return out;
}
#else
// Elsewhere the crypto library (OpenSSL) holds the in-memory key: imported from the PKCS#8 this file writes, which
// checks that the point is on the curve, that D is in range and matches the point, and signs once as a pairwise test.
Result<crypto::EcPrivateKey> sec_key(const P256Key& key);

}   // namespace

Result<P256Key> generate_p256() {
    auto k = crypto::EcPrivateKey::generate_p256();
    if (!k) return fail("io", "could not generate a P-256 key");
    auto p8 = k->pkcs8_der();
    if (!p8) return fail("io", "unexpected key representation");
    auto parsed = der::parse_pkcs8(p8->view());
    if (!parsed) return fail("io", "unexpected key representation");
    auto sec1 = der::parse_sec1(parsed->private_key);
    if (!sec1 || !sec1->public_point || sec1->public_point->size() != 65 || sec1->d.size() > kScalar)
        return fail("io", "unexpected key representation");
    license::SecureBytes x(kX963Private);
    auto s = x.span();
    for (std::size_t i = 0; i < 65; ++i) s[i] = std::to_integer<std::uint8_t>((*sec1->public_point)[i]);
    const std::size_t pad = kScalar - sec1->d.size();
    for (std::size_t i = 0; i < sec1->d.size(); ++i) s[65 + pad + i] = std::to_integer<std::uint8_t>(sec1->d[i]);
    if (s[0] != 0x04) return fail("io", "unexpected key representation");
    P256Key out{std::move(x), {}};
    std::copy_n(out.x963.view().begin(), out.point.size(), out.point.begin());
    return out;
}
#endif

Result<P256Key> load_p256(const stdfs::path& path) {
    auto text = read_secret_file(path);
    if (!text) return std::unexpected(text.error());
    auto pem = private_key_pem(text->view());
    if (!pem) return std::unexpected(pem.error());
    Result<P256Key> out = fail("invalid", "not a P-256 (prime256v1) private key with its public point");
    auto p8 = der::parse_pkcs8(pem->der);
    if (p8 && std::ranges::equal(p8->algorithm, der::kOidEcPublicKey) && p8->parameters &&
        std::ranges::equal(p8->parameters->value, der::kOidP256)) {
        auto sec1 = der::parse_sec1(p8->private_key);
        if (sec1 && sec1->d.size() <= kScalar && sec1->public_point && sec1->public_point->size() == 65 &&
            (*sec1->public_point)[0] == std::byte{0x04}) {
            license::SecureBytes x(kX963Private);
            auto s = x.span();
            for (std::size_t i = 0; i < 65; ++i) s[i] = std::to_integer<std::uint8_t>((*sec1->public_point)[i]);
            const std::size_t pad = kScalar - sec1->d.size();
            for (std::size_t i = 0; i < sec1->d.size(); ++i) s[65 + pad + i] = std::to_integer<std::uint8_t>(sec1->d[i]);
            P256Key key{std::move(x), {}};
            std::copy_n(key.x963.view().begin(), key.point.size(), key.point.begin());
            if (sec_key(key)) out = std::move(key);   // Security.framework checks that D matches the point
        }
    }
    wipe_vec(pem->der);
    return out;
}

license::SecureBytes p256_pkcs8_pem(const P256Key& key) {
    const auto x = key.x963.view();
    const crypto::ByteView point = as_bv(x.first(65));
    const crypto::ByteView d = as_bv(x.subspan(65, kScalar));
    static constexpr std::array<std::byte, 1> kOne{std::byte{1}};
    std::vector<std::byte> bit;
    bit.push_back(std::byte{0});
    bit.insert(bit.end(), point.begin(), point.end());
    auto version = der::tlv(der::kInteger, kOne);
    auto d_oct = der::tlv(der::kOctetString, d);
    auto pub = der::tlv(der::kContext1, der::tlv(der::kBitString, bit));
    auto sec1_body = der::concat({version, d_oct, pub});
    auto sec1 = der::tlv(der::kSequence, sec1_body);
    auto alg = der::tlv(der::kSequence, der::concat({der::tlv(der::kOid, der::kOidEcPublicKey), der::tlv(der::kOid, der::kOidP256)}));
    static constexpr std::array<std::byte, 1> kZero{std::byte{0}};
    auto sec1_oct = der::tlv(der::kOctetString, sec1);
    auto body = der::concat({der::tlv(der::kInteger, kZero), alg, sec1_oct});
    auto whole = der::tlv(der::kSequence, body);
    std::string pem = der::to_pem("PRIVATE KEY", whole);
    for (auto* v : {&d_oct, &sec1_body, &sec1, &sec1_oct, &body, &whole}) wipe_vec(*v);
    license::SecureBytes out(license::as_bytes(pem));
    wipe_str(pem);
    return out;
}

Result<license::Bytes> p256_sign(const P256Key& key, license::ByteView message) {
    auto k = sec_key(key);
    if (!k) return std::unexpected(k.error());
#if ASTRALA_MACOS
    CFRef<CFDataRef> msg = license::cf_data(message);
    CFRef<CFErrorRef> err;
    CFRef<CFDataRef> sig(SecKeyCreateSignature(k->get(), kSecKeyAlgorithmECDSASignatureMessageX962SHA256, msg.get(), err.out()));
    if (!sig) return fail("io", "signing failed");
    return license::normalize_signature_der(license::cf_bytes(sig.get()));
#else
    auto sig = k->sign_ecdsa_sha256(as_bv(message));
    if (!sig) return fail("io", "signing failed");
    const license::ByteView der_sig{reinterpret_cast<const std::uint8_t*>(sig->data()), sig->size()};   // byte views
    return license::normalize_signature_der(der_sig);
#endif
}

}   // namespace astrala::buildtools
#if !ASTRALA_MACOS
namespace astrala::buildtools {
namespace {
Result<crypto::EcPrivateKey> sec_key(const P256Key& key) {
    license::SecureBytes pem = p256_pkcs8_pem(key);
    const auto v = pem.view();
    auto k = crypto::EcPrivateKey::from_pem(std::string_view(reinterpret_cast<const char*>(v.data()), v.size()));
    if (!k) return fail("invalid", "not a valid P-256 private key");
    return k;
}
}   // namespace
}   // namespace astrala::buildtools
#endif
