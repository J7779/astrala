// Port of build_macapp.py make_info_plist() / parse_version(); plists through CoreFoundation on macOS (the portable
// reader/writer used elsewhere is plist_portable.cpp).
#include "plist.hpp"

#if ASTRALA_MACOS
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <format>

#if ASTRALA_MACOS
#include "astrala/license/cf.hpp"
#endif
#include "astrala/textlib/regex.hpp"

namespace astrala::buildtools {
#if ASTRALA_MACOS
using license::CFRef;

namespace {

std::span<const std::uint8_t> u8(std::string_view s) noexcept {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};   // C API boundary
}

CFRef<CFPropertyListRef> read_plist(std::string_view text) {
    CFRef<CFDataRef> data = license::cf_data(u8(text));
    if (!data) return {};
    return CFRef<CFPropertyListRef>(CFPropertyListCreateWithData(kCFAllocatorDefault, data.get(),
                                                                 kCFPropertyListMutableContainersAndLeaves, nullptr, nullptr));
}

std::optional<std::string> cf_to_string(CFStringRef s) {
    if (s == nullptr) return std::nullopt;
    const CFIndex len = CFStringGetLength(s);
    const CFIndex max = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    if (max <= 0) return std::nullopt;
    std::string out(static_cast<std::size_t>(max), '\0');
    if (!CFStringGetCString(s, out.data(), max, kCFStringEncodingUTF8)) return std::nullopt;
    out.resize(std::char_traits<char>::length(out.c_str()));
    return out;
}

CFTypeRef lookup(CFPropertyListRef root, std::string_view key) {
    if (root == nullptr || CFGetTypeID(root) != CFDictionaryGetTypeID()) return nullptr;
    CFRef<CFStringRef> k = license::cf_string(key);
    // C API boundary: a dictionary property list is a CFDictionaryRef.
    return CFDictionaryGetValue(static_cast<CFDictionaryRef>(root), k.get());
}

}   // namespace

Result<std::string> make_info_plist(std::string_view template_xml, std::string_view short_version,
                                    std::string_view build_version, std::string_view min_macos) {
    CFRef<CFPropertyListRef> root = read_plist(template_xml);
    if (!root || CFGetTypeID(root.get()) != CFDictionaryGetTypeID()) return fail("invalid", "Info.plist template is not a dictionary");
    // C API boundary: the type id was checked above.
    CFRef<CFMutableDictionaryRef> copy(
        CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, static_cast<CFDictionaryRef>(root.get())));
    if (!copy) return fail("io", "out of memory");
    CFMutableDictionaryRef dict = copy.get();
    auto set_string = [&](std::string_view key, std::string_view value) {
        CFRef<CFStringRef> k = license::cf_string(key), v = license::cf_string(value);
        CFDictionarySetValue(dict, k.get(), v.get());
    };
    set_string("CFBundleIdentifier", kBundleId);
    set_string("CFBundleName", kAppName);
    set_string("CFBundleDisplayName", kAppName);
    set_string("CFBundleExecutable", kAppName);
    set_string("CFBundlePackageType", "APPL");
    set_string("CFBundleShortVersionString", short_version);
    set_string("CFBundleVersion", build_version);
    set_string("CFBundleIconFile", kAppName);
    set_string("LSMinimumSystemVersion", min_macos);
    {
        CFRef<CFStringRef> k = license::cf_string("LSUIElement");
        CFDictionarySetValue(dict, k.get(), kCFBooleanTrue);
    }
    {
        CFRef<CFStringRef> arm = license::cf_string("arm64");
        const void* items[] = {arm.get()};
        CFRef<CFArrayRef> arr(CFArrayCreate(kCFAllocatorDefault, items, 1, &kCFTypeArrayCallBacks));
        CFRef<CFStringRef> k = license::cf_string("LSArchitecturePriority");
        CFDictionarySetValue(dict, k.get(), arr.get());
    }
    CFRef<CFDataRef> out(CFPropertyListCreateData(kCFAllocatorDefault, dict, kCFPropertyListXMLFormat_v1_0, 0, nullptr));
    if (!out) return fail("io", "could not write Info.plist");
    const auto bytes = license::cf_bytes(out.get());
    return std::string(bytes.begin(), bytes.end());
}

std::optional<std::string> plist_string(std::string_view plist, std::string_view key) {
    CFRef<CFPropertyListRef> root = read_plist(plist);
    CFTypeRef v = lookup(root.get(), key);
    if (v == nullptr || CFGetTypeID(v) != CFStringGetTypeID()) return std::nullopt;
    return cf_to_string(static_cast<CFStringRef>(v));   // C API boundary: checked type id
}

std::optional<bool> plist_bool(std::string_view plist, std::string_view key) {
    CFRef<CFPropertyListRef> root = read_plist(plist);
    CFTypeRef v = lookup(root.get(), key);
    if (v == nullptr || CFGetTypeID(v) != CFBooleanGetTypeID()) return std::nullopt;
    return CFBooleanGetValue(static_cast<CFBooleanRef>(v)) != 0;   // C API boundary: checked type id
}

#endif

Result<std::pair<std::string, std::string>> parse_version(std::string_view v) {
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t' || v.front() == '\n' || v.front() == '\r')) v.remove_prefix(1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\n' || v.back() == '\r')) v.remove_suffix(1);
    static const auto re = textlib::Regex::compile(
        R"((\d{1,4})(?:\.(\d{1,4}))?(?:\.(\d{1,4}))?(?:[-.+]?(?:a|b|rc|alpha|beta|dev|pre)\.?(\d{1,4})?)?)");
    if (!re || v.empty()) return fail("invalid", std::format("not a version: '{}' (expected e.g. 3.0.0 or 3.1.0-beta.2)", v));
    auto m = re->fullmatch(v);
    if (!m || !m->has_value()) return fail("invalid", std::format("not a version: '{}' (expected e.g. 3.0.0 or 3.1.0-beta.2)", v));
    const auto& mm = **m;
    auto part = [&](std::size_t i) { return mm.group(i) ? std::string(*mm.group(i)) : std::string("0"); };
    const std::string short_v = std::format("{}.{}.{}", part(1), part(2), part(3));
    return std::pair{short_v, mm.group(4) ? std::format("{}.{}", short_v, *mm.group(4)) : short_v};
}

}   // namespace astrala::buildtools
