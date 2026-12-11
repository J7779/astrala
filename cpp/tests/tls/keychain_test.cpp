// Owner's rule: nothing in any keychain is created, modified or read. The library archive and this test binary must
// not import any keychain function (checked with /usr/bin/nm -u).
#if ASTRALA_MACOS
#include <mach-o/dyld.h>
#endif

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "support.hpp"
#include "test.hpp"

using namespace astrala::tls::testing;

#if ASTRALA_MACOS
namespace {

constexpr std::array<std::string_view, 12> kForbidden{
    "_SecKeychain",                     // every SecKeychain* function
    "_SecItemAdd", "_SecItemCopyMatching", "_SecItemUpdate", "_SecItemDelete", "_SecItemImport", "_SecItemExport",
    "_SecIdentityCreateWithCertificate",   // searches keychains
    "_kSecImportExportKeychain", "_kSecUseDataProtectionKeychain", "_kSecUseKeychain",
    "_SecPKCS12Import",                 // not needed by the chosen route; imports into a keychain without kSecImportToMemoryOnly
};

std::string self_path() {
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> buf(size + 1, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return {};
    return std::string(buf.data());
}

std::vector<std::string> undefined_symbols(const std::string& file) {
    auto r = run({"/usr/bin/nm", "-u", "-j", file});
    REQUIRE(r.exit_code == 0);
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < r.output.size()) {
        auto nl = r.output.find('\n', start);
        if (nl == std::string::npos) nl = r.output.size();
        out.emplace_back(r.output.substr(start, nl - start));
        start = nl + 1;
    }
    return out;
}

void check_file(const std::string& file, bool expect_identity_calls) {
    const auto syms = undefined_symbols(file);
    bool saw_identity_create = false, saw_key_create = false;
    for (const auto& s : syms) {
        for (auto bad : kForbidden)
            if (s.starts_with(bad)) {
                std::fputs(std::format("forbidden keychain symbol {} in {}\n", s, file).c_str(), stderr);
                CHECK(false);
            }
        if (s == "_SecIdentityCreate") saw_identity_create = true;
        if (s == "_SecKeyCreateWithData") saw_key_create = true;
    }
    if (expect_identity_calls) CHECK(saw_identity_create && saw_key_create);   // nm really listed the imports
}

}   // namespace

TEST(keychain_no_keychain_symbols_in_library_or_binary) {
    check_file(ASTRALA_TLS_ARCHIVE, false);   // archive members may be LTO bitcode in Release; still listed
    check_file(self_path(), true);
}
#else
// Linux and other OpenSSL builds have no keychain: the identity lives in OpenSSL objects in memory only.
TEST(keychain_no_keychain_symbols_in_library_or_binary) {
    std::fputs("SKIPPED keychain_no_keychain_symbols_in_library_or_binary: macOS only (no keychain on this OS)\n", stderr);
}
#endif
