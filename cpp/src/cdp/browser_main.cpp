// The `browser` helper program (protocol v1, NP-02 helperkit): port of cpp/helpers/browser.py, same helper name,
// same methods and messages. Long-lived, at most 2 renders at once (browser.py: Helper("browser", max_workers=2)).
// Not wrapped in sandbox-exec by the host (feat_helpers kSelfSandboxedHelpers): Chromium applies its own sandbox,
// which is never switched off. It makes no network request of its own: every page request is asked of the core.
//
// Where the browser is looked for: ASTRALA_BROWSER (absolute path), a Chromium bundled next to this program
// (<dir>/chromium or <dir>/../Resources/chromium), Playwright's cache (read only), /Applications and ~/Applications.
#if ASTRALA_MACOS
#include <mach-o/dyld.h>
#endif

#include <filesystem>
#include <string>

#include "astrala/cdp/render.hpp"
#include "astrala/helperkit/helper.hpp"

namespace {

std::filesystem::path program_dir() {
#if ASTRALA_MACOS
    std::uint32_t size = 0;
    (void)_NSGetExecutablePath(nullptr, &size);
    std::string buf(size, '\0');
    if (size == 0 || _NSGetExecutablePath(buf.data(), &size) != 0) return {};
    buf.resize(buf.find('\0') == std::string::npos ? buf.size() : buf.find('\0'));
#else
    const std::string buf = "/proc/self/exe";   // canonical() below resolves the link
#endif
    std::error_code ec;
    auto p = std::filesystem::canonical(buf, ec);
    return ec ? std::filesystem::path() : p.parent_path();
}

astrala::cdp::FindOptions find_options() {
    astrala::cdp::FindOptions f;
    const auto dir = program_dir();
    if (!dir.empty()) {
        std::error_code ec;
        if (std::filesystem::is_directory(dir / "chromium", ec)) f.bundle_dir = dir / "chromium";
        else f.bundle_dir = dir.parent_path() / "Resources" / "chromium";
    }
    return f;
}

}   // namespace

int main() {
    using namespace astrala;
    helperkit::Helper helper({.name = "browser", .max_workers = 2});
    const cdp::FindOptions find = find_options();
    (void)helper.method("available", [find](helperkit::Request&) -> Result<Json> { return cdp::render::available(find); });
    (void)helper.method("render", [find](helperkit::Request& req) -> Result<Json> {
        cdp::render::Host host;
        host.tmpdir = req.tmpdir();
        host.stop = req.stop_token();
        host.find = find;
        host.ask = [&req](std::string_view q, const Json& data, std::chrono::milliseconds t) {
            return req.ask(q, data, t);
        };
        return cdp::render::render(host, req.params());
    });
    return helper.run();
}
