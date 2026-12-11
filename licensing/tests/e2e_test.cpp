// End-to-end test of astrala-license plus the cross-implementation checks. Port of licensing/tests/e2e_test.py and
// licensing/reference_verify.py (Python `cryptography`), without Python: the second implementation is now
// Security.framework (SecKeyVerifySignature / SecKeyCreateSignature, Apple's own ECDSA P-256), which shares no code
// with the generator's or the app's signature code (cpp/src/license keys.cpp, licensing/src/crypto.cpp).
//
// Run as `test_licensing_e2e <path to astrala-license>` (ctest passes it). Keys and ledgers go to a fresh mkdtemp
// directory under $TMPDIR (0700, outside the repository: the generator refuses key and ledger locations inside a git
// repository); a refusal case uses .test-data/cpp-license/. Everything is removed at the end. Never touches a keychain.
#include <Security/Security.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "astrala/license/cjson.hpp"
#include "astrala/license/codec.hpp"
#include "astrala/license/keys.hpp"
#include "astrala/license/license.hpp"

extern char** environ;

namespace {

namespace stdfs = std::filesystem;
namespace lic = astrala::license;
namespace cj = astrala::license::cjson;

constexpr std::string_view kPass = "correct horse battery staple";
constexpr std::string_view kUuid = "0F1E2D3C-4B5A-6978-8796-A5B4C3D2E1F0";
constexpr std::string_view kLicencePrefix = "ASTRALA-LICENSE-1.";
constexpr std::string_view kRevokedPrefix = "ASTRALA-REVOKED-1.";
// The P-256 group order n (big-endian).
constexpr std::array<std::uint8_t, 32> kOrder = {0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF,
                                                 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xBC, 0xE6, 0xFA, 0xAD, 0xA7, 0x17,
                                                 0x9E, 0x84, 0xF3, 0xB9, 0xCA, 0xC2, 0xFC, 0x63, 0x25, 0x51};

std::string g_tool;
int g_checks = 0, g_failures = 0;

void check(bool cond, const std::string& what) {
    ++g_checks;
    if (!cond) {
        ++g_failures;
        std::fprintf(stderr, "FAIL %s\n", what.c_str());
    }
}

struct Run {
    int code = -1;
    std::string out, err;
};

// Runs the generator with an argument vector (no shell); the passphrase, if any, arrives on fd 3 (--passphrase-fd 3).
Run run(std::vector<std::string> args, const std::string* passphrase = nullptr, const std::string& home = {}) {
    std::vector<std::string> argv{g_tool};
    argv.insert(argv.end(), args.begin(), args.end());
    if (!home.empty()) {
        argv.emplace_back("--home");
        argv.push_back(home);
    }
    int pass_pipe[2] = {-1, -1};
    if (passphrase != nullptr) {
        if (::pipe(pass_pipe) != 0) return {};
        const std::string line = *passphrase + "\n";
        (void)!::write(pass_pipe[1], line.data(), line.size());
        ::close(pass_pipe[1]);
        argv.emplace_back("--passphrase-fd");
        argv.emplace_back("3");
    }
    int out_pipe[2], err_pipe[2];
    if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) return {};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, out_pipe[1], 1);
    posix_spawn_file_actions_adddup2(&fa, err_pipe[1], 2);
    if (passphrase != nullptr) posix_spawn_file_actions_adddup2(&fa, pass_pipe[0], 3);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT);
    std::vector<char*> cargv;
    for (auto& a : argv) cargv.push_back(a.data());
    cargv.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, g_tool.c_str(), &fa, &at, cargv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    if (passphrase != nullptr) ::close(pass_pipe[0]);
    Run r;
    if (rc != 0) {
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        return r;
    }
    std::array<pollfd, 2> p{pollfd{out_pipe[0], POLLIN, 0}, pollfd{err_pipe[0], POLLIN, 0}};
    std::array<char, 8192> buf{};
    int open_fds = 2;
    while (open_fds > 0) {
        if (::poll(p.data(), p.size(), 120'000) <= 0) break;
        for (std::size_t i = 0; i < p.size(); ++i) {
            if (p[i].fd < 0 || p[i].revents == 0) continue;
            const ssize_t n = ::read(p[i].fd, buf.data(), buf.size());
            if (n <= 0) {
                ::close(p[i].fd);
                p[i].fd = -1;
                --open_fds;
                continue;
            }
            (i == 0 ? r.out : r.err).append(buf.data(), static_cast<std::size_t>(n));
        }
    }
    for (auto& x : p)
        if (x.fd >= 0) ::close(x.fd);
    int st = 0;
    ::waitpid(pid, &st, 0);
    r.code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    return r;
}
Run run_p(std::vector<std::string> args, std::string_view pass, const std::string& home) {
    const std::string p(pass);
    return run(std::move(args), &p, home);
}

// The last line of stdout as a JSON object (the generator's --json answers).
cj::Value js(const Run& r) {
    std::string s = r.out;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    const auto nl = s.rfind('\n');
    auto v = cj::parse(nl == std::string::npos ? s : s.substr(nl + 1), {.max_depth = 8, .max_bytes = 1u << 20});
    return v ? *v : cj::Value{};
}
std::string str(const cj::Value& v, std::string_view k) {
    const auto* x = v.find(k);
    return x != nullptr && x->kind == cj::Value::Kind::string ? x->string : std::string();
}
std::int64_t num(const cj::Value& v, std::string_view k, std::int64_t dflt = -1) {
    const auto* x = v.find(k);
    return x != nullptr && x->kind == cj::Value::Kind::integer ? x->integer : dflt;
}
bool flag(const cj::Value& v, std::string_view k) {
    const auto* x = v.find(k);
    return x != nullptr && x->kind == cj::Value::Kind::boolean && x->boolean;
}

std::string read(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
void write(const stdfs::path& p, std::string_view t) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << t;
}
unsigned mode(const stdfs::path& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 ? (st.st_mode & 07777) : 0;
}
bool contains(std::string_view h, std::string_view n) { return h.find(n) != std::string_view::npos; }
std::int64_t now_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------- the independent implementation (Security.framework)
struct CF {
    CFTypeRef ref = nullptr;
    explicit CF(CFTypeRef r = nullptr) : ref(r) {}
    ~CF() {
        if (ref != nullptr) CFRelease(ref);
    }
    CF(const CF&) = delete;
    CF& operator=(const CF&) = delete;
};

CFDataRef data_of(std::span<const std::uint8_t> b) { return CFDataCreate(nullptr, b.data(), static_cast<CFIndex>(b.size())); }

SecKeyRef public_key_ref(const lic::EcPoint& point) {
    CF data(data_of(point));
    const void* keys[] = {kSecAttrKeyType, kSecAttrKeyClass};
    const void* vals[] = {kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPublic};
    CF attrs(CFDictionaryCreate(nullptr, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    return SecKeyCreateWithData(static_cast<CFDataRef>(data.ref), static_cast<CFDictionaryRef>(attrs.ref), nullptr);
}

// Security.framework's ECDSA-SHA256 verdict on `message` and a DER signature (it accepts high-S, unlike the format).
bool sec_verify(const lic::EcPoint& point, std::string_view message, std::span<const std::uint8_t> der) {
    CF key(public_key_ref(point));
    if (key.ref == nullptr) return false;
    CF msg(data_of(lic::as_bytes(message)));
    CF sig(data_of(der));
    return SecKeyVerifySignature(static_cast<SecKeyRef>(const_cast<void*>(key.ref)), kSecKeyAlgorithmECDSASignatureMessageX962SHA256,
                                 static_cast<CFDataRef>(msg.ref), static_cast<CFDataRef>(sig.ref), nullptr);
}

// The reference rules of reference_verify.py's open_envelope, with Security.framework for the signature: envelope,
// strict base64url, canonical JSON, low-S, the key's signature. Returns "ok" or the failure code; payload out.
std::string reference_open(std::string_view text, std::string_view prefix, const lic::EcPoint& point, cj::Value* payload_out,
                           std::size_t max_bytes) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\n' || text.front() == '\r' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\n' || text.back() == '\r' || text.back() == '\t')) text.remove_suffix(1);
    if (text.size() > max_bytes) return "too_large";
    if (!text.starts_with(prefix)) return "malformed";
    const std::string_view body = text.substr(prefix.size());
    const auto dot = body.find('.');
    if (dot == std::string_view::npos || body.find('.', dot + 1) != std::string_view::npos) return "malformed";
    auto pj = lic::base64url_decode(body.substr(0, dot), max_bytes);
    auto sg = lic::base64url_decode(body.substr(dot + 1), 80);
    if (!pj || !sg) return "malformed";
    if (lic::base64url_encode(*pj) != body.substr(0, dot) || lic::base64url_encode(*sg) != body.substr(dot + 1)) return "malformed";
    auto payload = cj::parse_canonical(lic::as_chars(*pj), {.max_depth = 4, .max_bytes = max_bytes});
    if (!payload) return "malformed";
    auto sig = lic::parse_signature_der(*sg);
    if (!sig) return "bad_signature";
    // low-S: s <= n/2  <=>  2s <= n
    std::array<std::uint8_t, 33> two_s{};
    unsigned carry = 0;
    for (int i = 31; i >= 0; --i) {
        const unsigned v = static_cast<unsigned>(sig->s[static_cast<std::size_t>(i)]) * 2 + carry;
        two_s[static_cast<std::size_t>(i) + 1] = static_cast<std::uint8_t>(v & 0xFF);
        carry = v >> 8;
    }
    two_s[0] = static_cast<std::uint8_t>(carry);
    std::array<std::uint8_t, 33> n33{};
    std::copy(kOrder.begin(), kOrder.end(), n33.begin() + 1);
    if (two_s > n33) return "bad_signature";
    if (!sec_verify(point, text.substr(0, prefix.size() + dot), *sg)) return "bad_signature";
    if (payload_out != nullptr) *payload_out = std::move(*payload);
    return "ok";
}

// A key made by Security.framework (the "other implementation" that signs).
struct ExternalKey {
    CF priv;
    lic::EcPoint point{};
    ExternalKey() {
        int bits = 256;
        CF size(CFNumberCreate(nullptr, kCFNumberIntType, &bits));
        const void* keys[] = {kSecAttrKeyType, kSecAttrKeySizeInBits};
        const void* vals[] = {kSecAttrKeyTypeECSECPrimeRandom, size.ref};
        CF attrs(CFDictionaryCreate(nullptr, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
        priv.ref = SecKeyCreateRandomKey(static_cast<CFDictionaryRef>(attrs.ref), nullptr);   // not stored in a keychain
        CF pub(SecKeyCopyPublicKey(static_cast<SecKeyRef>(const_cast<void*>(priv.ref))));
        CF ext(SecKeyCopyExternalRepresentation(static_cast<SecKeyRef>(const_cast<void*>(pub.ref)), nullptr));
        if (ext.ref != nullptr && CFDataGetLength(static_cast<CFDataRef>(ext.ref)) == 65)
            std::copy_n(CFDataGetBytePtr(static_cast<CFDataRef>(ext.ref)), 65, point.begin());
    }
    // prefix + b64(json) + "." + b64(DER low-S, or its high-S twin)
    std::string sign(std::string_view prefix, std::string_view json, bool high_s = false) const {
        const std::string si = std::string(prefix) + lic::base64url_encode(lic::as_bytes(json));
        CF msg(data_of(lic::as_bytes(si)));
        CF der(SecKeyCreateSignature(static_cast<SecKeyRef>(const_cast<void*>(priv.ref)), kSecKeyAlgorithmECDSASignatureMessageX962SHA256,
                                     static_cast<CFDataRef>(msg.ref), nullptr));
        const auto* p = CFDataGetBytePtr(static_cast<CFDataRef>(der.ref));
        const lic::Bytes raw(p, p + CFDataGetLength(static_cast<CFDataRef>(der.ref)));
        auto low = lic::normalize_signature_der(raw);
        lic::Bytes out = low ? *low : raw;
        if (high_s) {
            auto sig = lic::parse_signature_der(out);
            if (sig) {   // s' = n - s
                int borrow = 0;
                for (int i = 31; i >= 0; --i) {
                    int v = kOrder[static_cast<std::size_t>(i)] - sig->s[static_cast<std::size_t>(i)] - borrow;
                    borrow = v < 0 ? 1 : 0;
                    sig->s[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v + (borrow ? 256 : 0));
                }
                out = lic::encode_signature_der(*sig);
            }
        }
        return si + "." + lic::base64url_encode(out);
    }
};

void body(const stdfs::path& tmp, const stdfs::path& repo) {
    const std::string home = (tmp / "home").string(), keys = (tmp / "keys").string();
    const std::string key1 = keys + "/signing-1.key";
    auto p = run({"selftest", "--json"});
    check(p.code == 0 && flag(js(p), "ok"), "selftest passes");

    // ---- refusals before init
    p = run_p({"init", "--key-file", key1}, "short", home);
    check(p.code == 3, std::format("short passphrase refused (got {})", p.code));
    check(!stdfs::exists(key1), "no key file after a refused init");
    const std::string inrepo = (repo / ".test-data" / "cpp-license" / "e2e-home").string();
    p = run_p({"init", "--key-file", key1}, kPass, inrepo);
    check(p.code == 4 && contains(p.err, "git repository"), std::format("home inside the repository refused (got {}: {})", p.code, p.err));
    check(!stdfs::exists(inrepo), "nothing created inside the repository");
    const stdfs::path open_dir = tmp / "open";
    stdfs::create_directory(open_dir);
    ::chmod(open_dir.c_str(), 0755);
    check(run_p({"init", "--key-file", (open_dir / "k.key").string()}, kPass, home).code == 4, "key file in a world-readable directory refused");
    check(run_p({"init", "--key-file", keys + "/x.key"}, kPass, open_dir.string()).code == 4, "world-readable home refused");
    check(run_p({"init", "--key-file", "relative.key"}, kPass, home).code == 3, "relative key path refused");
    check(run({"init", "--bogus"}, nullptr, home).code == 2, "unknown option is a usage error");
    check(run({"init", "--key-file", key1, "--passphrase", std::string(kPass)}, nullptr, home).code == 2,
          "no --passphrase argument exists (passphrases never on the command line)");

    // ---- init
    p = run_p({"init", "--key-file", key1, "--json"}, kPass, home);
    check(p.code == 0, "init succeeds: " + p.err);
    const cj::Value info = js(p);
    const std::string kid1 = str(info, "key_id");
    check(mode(key1) == 0600, "key file is 0600");
    check(mode(home) == 0700, "home is 0700");
    const std::string key_text = read(key1);
    check(!contains(key_text, "BEGIN") && contains(key_text, "\"ciphertext\"") && contains(key_text, "\"n\":131072"), "key file is encrypted");
    auto pub1 = lic::public_key_from_pem(str(info, "public_key_pem"), std::nullopt);
    check(pub1.has_value(), "public key PEM parses");
    if (!pub1) return;
    // key_id = first 16 hex of SHA-256(SPKI DER), computed here with Security's key export as the second opinion
    {
        CF k(public_key_ref(pub1->point));
        CF ext(k.ref != nullptr ? SecKeyCopyExternalRepresentation(static_cast<SecKeyRef>(const_cast<void*>(k.ref)), nullptr) : nullptr);
        check(ext.ref != nullptr && CFDataGetLength(static_cast<CFDataRef>(ext.ref)) == 65 &&
                  std::equal(pub1->point.begin(), pub1->point.end(), CFDataGetBytePtr(static_cast<CFDataRef>(ext.ref))),
              "Security.framework reads the exported public key");
        check(lic::hex_lower(lic::sha256(lic::spki_der(pub1->point))).substr(0, 16) == kid1, "key_id = first 16 hex of SHA-256(SPKI)");
    }
    check(run_p({"init", "--key-file", keys + "/again.key"}, kPass, home).code == 4, "second init refused");

    // ---- issue
    p = run_p({"issue", "--customer", "Zoë Müller", "--email", "zoe@example.com", "--company", "Ünïcode GmbH", "--edition", "team",
               "--seats", "5", "--days", "365", "--feature", "sso", "--feature", "api", "--feature", "sso", "--note", "first sale",
               "--json"},
              kPass, home);
    check(p.code == 0, "issue succeeds: " + p.err);
    const cj::Value lic1 = js(p);
    const std::string text1 = str(lic1, "license");
    check(mode(str(lic1, "file")) == 0600, "licence file is 0600");
    cj::Value payload;
    check(reference_open(text1, kLicencePrefix, pub1->point, &payload, 8192) == "ok",
          "the independent check (Security.framework signature, canonical JSON, low-S) accepts the generator's licence");
    const std::int64_t issued = num(payload, "issued");
    check(num(payload, "not_before") == issued - 600, "default not_before = issued - 600 s (clock-skew allowance)");
    check(num(payload, "expires") == issued + 365 * 86400, "--days counts from issued");
    const std::array<lic::PublicKey, 1> keyset{*pub1};
    check(lic::verify_license({.text = text1, .keys = keyset, .now = issued - 300}).code == lic::Code::ok, "a customer clock 5 min behind still verifies");
    check(lic::verify_license({.text = text1, .keys = keyset, .now = issued - 601}).code == lic::Code::not_yet_valid, "verifier itself stays strict");
    {
        const auto* f = payload.find("features");
        const auto* c = payload.find("customer");
        check(f != nullptr && f->items.size() == 2 && f->items[0].string == "api" && f->items[1].string == "sso" &&
                  num(payload, "seats") == 5 && c != nullptr && str(*c, "name") == "Zoë Müller",
              "payload fields as requested (features sorted, deduplicated)");
    }
    p = run({"verify", str(lic1, "file"), "--json"}, nullptr, home);
    check(p.code == 0 && str(js(p), "code") == "ok", "verify: ok");
    p = run({"show", str(lic1, "file")}, nullptr, home);
    check(p.code == 0 && contains(p.out, "Zoë Müller") && contains(p.out, "VALID"), "show prints contents");
    check(run_p({"issue", "--customer", "Later Start", "--not-before", "2099-01-01", "--days", "10", "--json"}, kPass, home).code == 3,
          "--days from issued that ends before an explicit later --not-before is refused");
    p = run_p({"issue", "--customer", "Explicit Start", "--not-before", "2026-01-01", "--days", "3650", "--json"}, kPass, home);
    check(p.code == 0, "explicit --not-before: " + p.err);
    if (p.code == 0) {
        cj::Value pe;
        (void)reference_open(str(js(p), "license"), kLicencePrefix, pub1->point, &pe, 8192);
        check(num(pe, "not_before") == 1767225600 && num(pe, "expires") == num(pe, "issued") + 3650 * 86400,
              "explicit --not-before used as given; --days still from issued");
    }
    p = run_p({"issue", "--customer", "X", "--days", "10"}, "wrong passphrase!!", home);
    check(p.code == 5, std::format("wrong passphrase refused with exit 5 (got {})", p.code));

    // machine binding + expiry
    p = run_p({"issue", "--customer", "Bound Customer", "--expires", "2099-12-31", "--machine", std::string(kUuid), "--updates-until",
               "2099-01-01", "--edition", "enterprise", "--json"},
              kPass, home);
    check(p.code == 0, "machine-bound issue: " + p.err);
    const cj::Value lic2 = js(p);
    std::string lower(kUuid);
    for (auto& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    check(run({"verify", str(lic2, "file"), "--machine", lower}, nullptr, home).code == 0, "bound: right machine");
    p = run({"verify", str(lic2, "file"), "--machine", "1" + std::string(kUuid.substr(1)), "--json"}, nullptr, home);
    check(p.code == 1 && str(js(p), "code") == "wrong_machine", "bound: wrong machine");
    {
        cj::Value pb;
        check(reference_open(str(lic2, "license"), kLicencePrefix, pub1->point, &pb, 8192) == "ok" &&
                  str(pb, "machine") == lic::hex_lower(lic::sha256(lic::as_bytes("astrala-machine-v1:" + std::string(kUuid)))),
              "machine fingerprint = SHA-256(\"astrala-machine-v1:\" + UUID) (reference rule)");
    }
    p = run({"verify", str(lic2, "file"), "--machine", std::string(kUuid), "--release-date", "2099-06-01", "--json"}, nullptr, home);
    check(p.code == 0 && str(js(p), "code") == "updates_ended" && !flag(js(p), "updates_covered"), "updates_ended status");
    p = run({"verify", str(lic1, "file"), "--at", "2099-01-01", "--json"}, nullptr, home);
    check(p.code == 1 && str(js(p), "code") == "expired", "expired at a later date");

    // ---- input validation
    const std::vector<std::pair<std::vector<std::string>, std::string>> bad = {
        {{"--customer", "X", "--days", "10", "--seats", "0"}, "seats 0"},
        {{"--customer", std::string(201, 'X'), "--days", "10"}, "customer name > 200"},
        {{"--customer", "X"}, "no term"},
        {{"--customer", "X", "--days", "10", "--perpetual"}, "two terms"},
        {{"--customer", "X", "--days", "10", "--email", "not-an-email"}, "bad email"},
        {{"--customer", "X", "--days", "10", "--edition", "gold"}, "bad edition"},
        {{"--customer", "X", "--days", "10", "--machine", "nope"}, "bad machine uuid"},
        {{"--customer", "X", "--days", "10", "--feature", "Bad Feature"}, "bad feature"},
        {{"--customer", "X\x01", "--days", "10"}, "control character"},
        {{"--customer", "X", "--expires", "2001-01-01"}, "already expired"},
        {{"--customer", "X", "--perpetual", "--trial"}, "perpetual trial"},
        {{"--customer", "X", "--days", "10", "--note", std::string(501, 'n')}, "note > 500"},
    };
    for (const auto& [args, what] : bad) {
        std::vector<std::string> a{"issue"};
        a.insert(a.end(), args.begin(), args.end());
        p = run_p(a, kPass, home);
        check(p.code == 3, std::format("issue refuses {} (got {}: {})", what, p.code, p.err));
    }
    check(run({"issue", "--customer", std::string(3000, 'x'), "--days", "1"}, nullptr, home).code == 2,
          "over-long argument refused before anything else");

    // ---- list, revoke
    p = run({"list", "--json"}, nullptr, home);
    {
        const cj::Value listed = js(p);
        const auto* rows = listed.find("licenses");
        check(p.code == 0 && rows != nullptr && rows->items.size() == 3, "list shows the three licences: " + p.out.substr(0, 300));
    }
    check(run_p({"revoke", str(lic1, "id"), "--reason", "refund"}, kPass, home).code == 0, "revoke");
    const stdfs::path revoked_path = stdfs::path(home) / "revoked.txt";
    p = run({"verify", str(lic1, "file"), "--json"}, nullptr, home);
    check(p.code == 1 && str(js(p), "code") == "revoked", "revoked licence no longer verifies");
    {
        cj::Value rl;
        const bool ok = reference_open(read(revoked_path), kRevokedPrefix, pub1->point, &rl, 1u << 20) == "ok";
        const auto* list = rl.find("revoked");
        check(ok && list != nullptr && list->items.size() == 1 && str(list->items[0], "id") == str(lic1, "id"),
              "the independent check verifies the signed revocation list");
    }
    p = run_p({"revoke", str(lic1, "id"), "--reason", "refund", "--json"}, kPass, home);
    check(p.code == 0 && flag(js(p), "already"), "revoking twice re-signs only");
    {
        bool any = false;
        const cj::Value listed = js(run({"list", "--json"}, nullptr, home));
        if (const auto* rows = listed.find("licenses"))
            for (const auto& r : rows->items) any = any || flag(r, "revoked");
        check(any, "list marks revoked");
    }
    check(run_p({"revoke", "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "--reason", "x"}, kPass, home).code == 3, "revoking an unknown id refused");

    // ---- ledger tamper detection
    const stdfs::path ledger = stdfs::path(home) / "ledger.jsonl";
    p = run({"ledger", "verify", "--json"}, nullptr, home);
    check(p.code == 0 && num(js(p), "entries") == 5, "ledger verify ok (" + p.out + ")");
    const std::string original = read(ledger);
    {
        std::string t = original;
        if (const auto at = t.find("\"seats\":5"); at != std::string::npos) t.replace(at, 9, "\"seats\":50");
        write(ledger, t);
    }
    check(run({"ledger", "verify"}, nullptr, home).code == 6, "edited ledger line detected");
    check(run_p({"issue", "--customer", "X", "--days", "10"}, kPass, home).code == 6, "no issuing onto a broken ledger");
    {
        std::vector<std::string> lines;
        std::size_t i = 0;
        while (i < original.size()) {
            const auto nl = original.find('\n', i);
            const auto end = nl == std::string::npos ? original.size() : nl + 1;
            lines.push_back(original.substr(i, end - i));
            i = end;
        }
        if (lines.size() >= 3) std::swap(lines[1], lines[2]);
        std::string t;
        for (const auto& l : lines) t += l;
        write(ledger, t);
    }
    check(run({"ledger", "verify"}, nullptr, home).code == 6, "reordered ledger detected");
    write(ledger, original);
    const std::string lic_text = read(str(lic2, "file"));
    {
        std::string t = lic_text;
        if (const auto at = t.find('A'); at != std::string::npos) t[at] = 'B';
        write(str(lic2, "file"), t);
    }
    check(run({"ledger", "verify"}, nullptr, home).code == 6, "altered licence file detected by ledger verify");
    write(str(lic2, "file"), lic_text);
    check(run({"ledger", "verify"}, nullptr, home).code == 0, "ledger verify ok after restore");
    ::chmod(home.c_str(), 0755);
    check(run({"list"}, nullptr, home).code == 4, "home with group/other access refused");
    ::chmod(home.c_str(), 0700);
    ::chmod(key1.c_str(), 0644);
    check(run_p({"issue", "--customer", "X", "--days", "1"}, kPass, home).code == 4, "world-readable key file refused");
    ::chmod(key1.c_str(), 0600);

    // ---- rotate
    const std::string pass2 = std::string(kPass) + "2";
    p = run_p({"rotate", "--key-file", keys + "/signing-2.key", "--json"}, pass2, home);
    check(p.code == 0, "rotate: " + p.err);
    const std::string kid2 = str(js(p), "key_id");
    check(kid2 != kid1, "rotate makes a new key");
    p = run_p({"issue", "--customer", "After Rotation", "--days", "30", "--json"}, pass2, home);
    check(p.code == 0, "issue with the new key: " + p.err);
    const cj::Value lic3 = js(p);
    check(run({"verify", str(lic2, "file"), "--machine", std::string(kUuid)}, nullptr, home).code == 0, "old licence still valid");
    p = run({"export-public"}, nullptr, home);
    auto exported = cj::parse(p.out, {.max_depth = 8, .max_bytes = 1u << 20});
    const auto* ek = exported ? exported->find("keys") : nullptr;
    check(ek != nullptr && ek->items.size() == 2 && !ek->items[0].find("retired_after")->is_null() &&
              ek->items[1].find("retired_after")->is_null() && ek->items[0].find("location") == nullptr,
          "export-public: both keys, old one retired, no storage details");
    const stdfs::path pubfile = tmp / "public.json";
    write(pubfile, p.out);
    check(run({"verify", str(lic3, "file"), "--public-keys", pubfile.string()}).code == 0, "verify with exported keys only");
    check(contains(run({"export-public", "--format", "cpp"}, nullptr, home).out, "kKeys"), "export-public --format cpp");
    if (ek != nullptr && ek->items.size() == 2) {
        auto pub2 = lic::public_key_from_pem(str(ek->items[1], "public_key_pem"), std::nullopt);
        cj::Value p3;
        check(pub2 && reference_open(str(lic3, "license"), kLicencePrefix, pub2->point, &p3, 8192) == "ok" && str(p3, "key_id") == kid2,
              "the independent check verifies the post-rotation licence under the new key");
        check(pub2 && reference_open(read(revoked_path), kRevokedPrefix, pub2->point, nullptr, 1u << 20) == "ok",
              "revocation list re-signed with the new key");
    }
    check(run({"ledger", "verify"}, nullptr, home).code == 0, "ledger intact after rotation");

    // ---- cross-implementation: Security.framework signs, the generator (C++) verifies
    ExternalKey ext;
    const std::string pkid = lic::key_id_of(ext.point);
    const stdfs::path extfile = tmp / "ext-keys.json";
    write(extfile, std::format(R"({{"v":1,"keys":[{{"key_id":"{}","public_key_pem":{},"retired_after":null}}]}})", pkid,
                               cj::dump_canonical(cj::string(lic::spki_pem(ext.point)))));
    const std::int64_t now = now_s();
    const std::string canonical = std::format(
        R"({{"customer":{{"company":"Ω","name":"東京 Customer ✓"}},"edition":"personal","expires":null,"features":[],"id":"11111111-2222-4333-8444-555555555555","issued":{},"key_id":"{}","machine":null,"not_before":{},"note":"tab\there \"quoted\" \\ \u0007","product":"astrala","seats":1,"trial":false,"updates_until":null,"v":1,"x_future":{{"k":[1,2]}}}})",
        now, pkid, now - 10);
    auto cpp_code = [&](const std::string& text) {
        write(tmp / "ext.lic", text + "\n");
        const Run r = run({"verify", (tmp / "ext.lic").string(), "--public-keys", extfile.string(), "--json"});
        return r.out.empty() ? std::format("exit {}", r.code) : str(js(r), "code");
    };
    check(cj::parse_canonical(canonical, {.max_depth = 4, .max_bytes = 8192}).has_value(), "test payload is canonical");
    const std::string good = ext.sign(kLicencePrefix, canonical);
    check(cpp_code(good) == "ok", "C++ verifies a Security.framework-signed licence (non-ASCII, escapes, unknown field)");
    check(reference_open(good, kLicencePrefix, ext.point, nullptr, 8192) == "ok", "the independent check accepts it too");
    const std::string high = ext.sign(kLicencePrefix, canonical, true);
    check(sec_verify(ext.point, high.substr(0, high.rfind('.')), *lic::base64url_decode(high.substr(high.rfind('.') + 1), 80)),
          "the high-S twin is a mathematically valid signature");
    check(cpp_code(high) == "bad_signature", "C++ refuses the high-S twin");
    check(reference_open(high, kLicencePrefix, ext.point, nullptr, 8192) == "bad_signature", "the independent check refuses it");
    std::string spaced = canonical;
    spaced.replace(spaced.find("\":"), 2, "\": ");
    check(cpp_code(ext.sign(kLicencePrefix, spaced)) == "malformed", "C++: non-canonical");
    std::string escaped = canonical;
    escaped.replace(escaped.find("東京"), std::string_view("東京").size(), "\\u6771\\u4eac");
    check(cpp_code(ext.sign(kLicencePrefix, escaped)) == "malformed", "C++: \\u-escaped");
    const std::string dup = canonical.substr(0, canonical.size() - 1) + ",\"v\":1}";
    check(cpp_code(ext.sign(kLicencePrefix, dup)) == "malformed", "C++: duplicate key");

    // Mutations: 150 one- or two-character changes; a mutated licence is accepted only if it is identical, and the
    // generator and the independent check agree on every one.
    std::mt19937 rnd(1234);
    constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.";
    int agree = 0;
    for (int k = 0; k < 150; ++k) {
        std::string m = good;
        const int changes = 1 + static_cast<int>(rnd() % 2);
        for (int c = 0; c < changes; ++c) m[rnd() % m.size()] = kAlphabet[rnd() % kAlphabet.size()];
        const std::string c = cpp_code(m);
        const std::string r = reference_open(m, kLicencePrefix, ext.point, nullptr, 8192);
        agree += (c == "ok") == (r == "ok") ? 1 : 0;
        if (c == "ok") check(m == good, "a mutated licence accepted only if identical");
    }
    check(agree == 150, std::format("C++ and the independent check agree on all 150 mutations ({})", agree));
}

}   // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fputs("usage: test_licensing_e2e <path to astrala-license>\n", stderr);
        return 2;
    }
    g_tool = argv[1];
    const stdfs::path repo = stdfs::weakly_canonical(stdfs::path(ASTRALA_REPO_ROOT));
    const char* t = std::getenv("TMPDIR");
    std::string templ = (stdfs::path((t != nullptr && *t != '\0') ? t : "/tmp") / "astrala-license-e2e-XXXXXX").string();
    if (::mkdtemp(templ.data()) == nullptr) return 2;
    const stdfs::path tmp = stdfs::canonical(templ);
    ::chmod(tmp.c_str(), 0700);
    body(tmp, repo);
    std::error_code ec;
    stdfs::remove_all(tmp, ec);
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
