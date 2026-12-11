// astrala::cdp — finding a Chromium-family browser without downloading or writing anything.
// Python reference: astrala/browser_tool.py _launch (Playwright's bundled Chromium, else channel "chrome", i.e.
// /Applications/Google Chrome.app), tools/build_macapp.py (Playwright is DEV_ONLY: no browser is bundled today).
#if !ASTRALA_WINDOWS
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cwctype>
#include <cstdlib>
#include <format>
#include <string>
#include <system_error>
#include <vector>

#include "astrala/cdp/browser.hpp"

namespace astrala::cdp {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxCacheEntries = 256;   // directory entries looked at in the Playwright cache

bool executable_file(const fs::path& p) {
    if (!p.is_absolute()) return false;
#if ASTRALA_WINDOWS
    std::error_code ec;
    if (!fs::is_regular_file(fs::status(p, ec))) return false;
    std::wstring ext = p.extension().wstring();
    for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    return ext == L".exe";
#else
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) return false;
    return S_ISREG(st.st_mode) && ::access(p.c_str(), X_OK) == 0;
#endif
}

std::string env_or_empty(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

// Chromium app layouts inside one folder (a bundle folder or one Playwright download).
std::vector<fs::path> app_layouts(const fs::path& dir) {
    std::vector<fs::path> out;
    for (const char* sub : {"chrome-mac-arm64", "chrome-mac", "chrome-mac-x64", "."}) {
        const fs::path base = dir / sub;
        out.push_back(base / "Chromium.app/Contents/MacOS/Chromium");
        out.push_back(base / "Google Chrome for Testing.app/Contents/MacOS/Google Chrome for Testing");
    }
    for (const char* sub : {"chrome-headless-shell-mac-arm64", "chrome-headless-shell-mac-x64"}) {
        out.push_back(dir / sub / "chrome-headless-shell");
    }
#if ASTRALA_WINDOWS
    for (const char* sub : {"chrome-win64", "chrome-win"}) out.push_back(dir / sub / "chrome.exe");
    out.push_back(dir / "chrome-headless-shell-win64" / "chrome-headless-shell.exe");
#elif !ASTRALA_MACOS
    for (const char* sub : {"chrome-linux64", "chrome-linux"}) out.push_back(dir / sub / "chrome");
    out.push_back(dir / "chrome-headless-shell-linux64" / "chrome-headless-shell");
#endif
    return out;
}

}   // namespace

Result<FoundBrowser> find_browser(const FindOptions& o) {
    std::vector<std::string> searched;
    if (!o.explicit_path.empty()) {
        if (executable_file(o.explicit_path)) return FoundBrowser{o.explicit_path, "option"};
        return fail("unavailable", std::format("No browser at {}.", o.explicit_path.string()), 503);
    }
    if (o.use_env) {
        const std::string e = env_or_empty("ASTRALA_BROWSER");
        if (!e.empty()) {
            if (executable_file(e)) return FoundBrowser{fs::path(e), "env"};
            searched.push_back("ASTRALA_BROWSER");
        }
    }
    if (!o.bundle_dir.empty()) {
        for (const auto& p : app_layouts(o.bundle_dir)) {
            if (executable_file(p)) return FoundBrowser{p, "bundle"};
        }
        searched.push_back(o.bundle_dir.string());
    }
#if ASTRALA_WINDOWS
    const fs::path home = o.home.empty() ? fs::path(env_or_empty("USERPROFILE")) : o.home;
#else
    const fs::path home = o.home.empty() ? fs::path(env_or_empty("HOME")) : o.home;
#endif
    if (o.use_playwright_cache) {
        std::string root = env_or_empty("PLAYWRIGHT_BROWSERS_PATH");
        fs::path cache = !root.empty() && root != "0" ? fs::path(root)
#if ASTRALA_MACOS
                         : home.is_absolute()        ? home / "Library/Caches/ms-playwright"
#elif ASTRALA_WINDOWS
                         : home.is_absolute()        ? home / "AppData/Local/ms-playwright"
#else
                         : home.is_absolute()        ? home / ".cache/ms-playwright"
#endif
                                                     : fs::path();
        if (!cache.empty()) {
            std::vector<fs::path> dirs;
            std::error_code ec;
            fs::directory_iterator it(cache, fs::directory_options::skip_permission_denied, ec), end;
            for (std::size_t n = 0; !ec && it != end && n < kMaxCacheEntries; it.increment(ec), ++n) {
                const std::string name = it->path().filename().string();
                if (name.starts_with("chromium-") || name.starts_with("chromium_headless_shell-")) {
                    dirs.push_back(it->path());
                }
            }
            // Newest download first (names end in a build number; full Chromium before the headless shell).
            std::ranges::sort(dirs, [](const fs::path& a, const fs::path& b) {
                const std::string an = a.filename().string(), bn = b.filename().string();
                const bool ash = an.starts_with("chromium_headless"), bsh = bn.starts_with("chromium_headless");
                if (ash != bsh) return !ash;
                if (an.size() != bn.size()) return an.size() > bn.size();
                return an > bn;
            });
            for (const auto& d : dirs) {
                for (const auto& p : app_layouts(d)) {
                    if (executable_file(p)) return FoundBrowser{p, "playwright"};
                }
            }
            searched.push_back(cache.string());
        }
    }
    if (o.use_installed) {
#if ASTRALA_MACOS
        std::vector<fs::path> roots{"/Applications"};
        if (home.is_absolute()) roots.push_back(home / "Applications");
        for (const auto& r : roots) {
            for (const char* app : {"Google Chrome.app/Contents/MacOS/Google Chrome", "Chromium.app/Contents/MacOS/Chromium",
                                    "Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
                                    "Brave Browser.app/Contents/MacOS/Brave Browser"}) {
                const fs::path p = r / app;
                if (executable_file(p)) return FoundBrowser{p, "installed"};
            }
            searched.push_back(r.string());
        }
#elif ASTRALA_WINDOWS
        for (const char* var : {"ProgramFiles", "ProgramFiles(x86)", "LOCALAPPDATA"}) {
            const fs::path r(env_or_empty(var));
            if (!r.is_absolute()) continue;
            for (const char* app : {"Google/Chrome/Application/chrome.exe", "Chromium/Application/chrome.exe",
                                    "Microsoft/Edge/Application/msedge.exe",
                                    "BraveSoftware/Brave-Browser/Application/brave.exe"}) {
                const fs::path p = r / app;
                if (executable_file(p)) return FoundBrowser{p, "installed"};
            }
            searched.push_back(r.string());
        }
#else
        // Distribution packages (the snap and flatpak wrappers are scripts that cannot take the debugging pipe).
        for (const char* p : {"/usr/bin/google-chrome", "/usr/bin/google-chrome-stable", "/opt/google/chrome/chrome",
                              "/usr/bin/chromium", "/usr/bin/chromium-browser", "/usr/lib/chromium/chromium",
                              "/usr/bin/microsoft-edge", "/usr/bin/brave-browser"}) {
            if (executable_file(p)) return FoundBrowser{fs::path(p), "installed"};
        }
        searched.emplace_back("/usr/bin, /opt/google/chrome, /usr/lib/chromium");
#endif
    }
    std::string where;
    for (const auto& s : searched) where += (where.empty() ? "" : ", ") + s;
    return fail("unavailable",
                std::format("No Chromium-family browser was found (looked in: {}).", where.empty() ? "nothing" : where),
                503);
}

}   // namespace astrala::cdp
