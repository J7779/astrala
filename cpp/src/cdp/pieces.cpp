// astrala::cdp — pure pieces: pipe framing, message classification, key names, launch arguments.
// Python reference: Playwright's chromium launcher arguments as used by astrala/browser_tool.py _launch
// (--force-webrtc-ip-handling-policy, --disable-background-networking, --no-first-run, proxy 127.0.0.1:9).
#include <algorithm>
#include <cctype>
#include <format>
#include <string>
#include <vector>

#include "astrala/cdp/browser.hpp"

namespace astrala::cdp {

Result<std::vector<std::string>> FrameSplitter::feed(std::string_view bytes) {
    std::vector<std::string> out;
    while (!bytes.empty()) {
        const auto nul = bytes.find('\0');
        const std::string_view part = bytes.substr(0, nul);
        if (buf_.size() + part.size() > max_) {
            buf_.clear();
            return fail("too_large", std::format("A message from the browser exceeds {} bytes.", max_));
        }
        buf_.append(part);
        if (nul == std::string_view::npos) break;
        out.push_back(std::move(buf_));
        buf_.clear();
        bytes.remove_prefix(nul + 1);
    }
    return out;
}

Incoming parse_incoming(std::string_view frame) {
    Incoming in;
    auto parsed = Json::parse(frame);
    if (!parsed || !parsed->is_object()) return in;
    const Json& j = *parsed;
    if (const Json* sid = j.find("sessionId")) {
        if (!sid->is_string() || sid->size() > 256) return in;
        in.session_id = sid->str();
    }
    if (const Json* id = j.find("id")) {
        if (!id->is_int() || id->int_or(0) <= 0) return in;
        in.id = id->int_or(0);
        if (const Json* err = j.find("error")) {
            if (!err->is_object()) return in;
            std::string msg(err->operator[]("message").string_or("error"));
            if (msg.size() > 2000) msg.resize(2000);
            in.error = Error{"cdp", std::move(msg), 0};
        } else {
            const Json* res = j.find("result");
            if (res && !res->is_object()) return in;
            in.params = res ? *res : Json::object();
        }
        in.kind = Incoming::Kind::reply;
        return in;
    }
    const Json* m = j.find("method");
    if (!m || !m->is_string() || m->size() == 0 || m->size() > 128) return in;
    in.method = m->str();
    if (const Json* p = j.find("params")) {
        if (!p->is_object()) return in;
        in.params = *p;
    } else {
        in.params = Json::object();
    }
    in.kind = Incoming::Kind::event;
    return in;
}

std::optional<KeySpec> parse_key(std::string_view key) {
    KeySpec k;
    // Modifier prefixes; a lone "+" is the plus key.
    while (key.size() > 1) {
        const auto plus = key.find('+');
        if (plus == std::string_view::npos || plus == 0 || plus + 1 >= key.size()) break;
        const std::string_view mod = key.substr(0, plus);
        if (mod == "Alt") k.modifiers |= 1;
        else if (mod == "Control") k.modifiers |= 2;
        else if (mod == "Meta") k.modifiers |= 4;
        else if (mod == "Shift") k.modifiers |= 8;
        else return std::nullopt;
        key.remove_prefix(plus + 1);
    }
    struct Named {
        std::string_view name;
        int code;
        std::string_view text;
    };
    static constexpr Named kNamed[] = {
        {"Enter", 13, "\r"}, {"Tab", 9, ""},        {"Escape", 27, ""},   {"Backspace", 8, ""},
        {"Delete", 46, ""},  {"ArrowLeft", 37, ""}, {"ArrowUp", 38, ""},  {"ArrowRight", 39, ""},
        {"ArrowDown", 40, ""}, {"Home", 36, ""},    {"End", 35, ""},      {"PageUp", 33, ""},
        {"PageDown", 34, ""}, {"Space", 32, " "},
    };
    for (const auto& n : kNamed) {
        if (key == n.name) {
            k.key = n.name == "Space" ? " " : std::string(n.name);
            k.code = std::string(n.name);
            k.key_code = n.code;
            if ((k.modifiers & 7) == 0) k.text = std::string(n.text);
            return k;
        }
    }
    // One character (one UTF-8 code point).
    if (key.empty() || key.size() > 4) return std::nullopt;
    const auto lead = static_cast<unsigned char>(key[0]);
    const std::size_t len = lead < 0x80 ? 1 : (lead >> 5) == 6 ? 2 : (lead >> 4) == 14 ? 3 : (lead >> 3) == 30 ? 4 : 0;
    if (len == 0 || len != key.size()) return std::nullopt;
    for (std::size_t i = 1; i < len; ++i) {
        if ((static_cast<unsigned char>(key[i]) & 0xC0) != 0x80) return std::nullopt;
    }
    if (len == 1 && (lead < 0x20 || lead == 0x7F)) return std::nullopt;
    k.key = std::string(key);
    if (len == 1 && std::isalpha(lead)) {
        const char up = static_cast<char>(std::toupper(lead));
        k.code = std::string("Key") + up;
        k.key_code = up;
    } else if (len == 1 && std::isdigit(lead)) {
        k.code = std::string("Digit") + static_cast<char>(lead);
        k.key_code = lead;
    }
    if ((k.modifiers & 7) == 0) k.text = k.key;
    return k;
}

bool navigable_url(std::string_view url) noexcept {
    auto starts = [&](std::string_view p) {
        if (url.size() < p.size()) return false;
        for (std::size_t i = 0; i < p.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(url[i])) != p[i]) return false;
        }
        return true;
    };
    if (url.empty() || url.size() > 2 * 1024 * 1024) return false;
    for (char c : url) {
        if (static_cast<unsigned char>(c) < 0x20) return false;
    }
    return starts("http://") || starts("https://") || starts("data:") || url == "about:blank";
}

bool refused_argument(std::string_view arg) noexcept {
    if (!arg.starts_with("--") || arg.size() < 3) return true;
    std::string lower;
    for (char c : arg) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    for (std::string_view bad : {"sandbox", "remote-debugging", "user-data-dir", "web-security", "proxy", "extension",
                                 "single-process", "zygote", "insecure", "ignore-certificate", "allow-file-access",
                                 "remote-allow-origins", "enable-automation", "disable-site-isolation",
                                 "site-per-process", "renderer-cmd-prefix", "utility-cmd-prefix", "gpu-launcher",
                                 "browser-subprocess-path", "crash-dumps-dir", "enable-logging", "log-file",
                                 "disk-cache-dir", "download"}) {
        if (lower.find(bad) != std::string::npos) return true;
    }
    for (char c : arg) {
        if (static_cast<unsigned char>(c) < 0x20) return true;
    }
    return false;
}

std::vector<std::string> launch_arguments(const LaunchOptions& o, const std::filesystem::path& profile) {
    std::vector<std::string> a{
        "--remote-debugging-pipe",
        "--user-data-dir=" + profile.string(),
        "--no-first-run",
        "--no-default-browser-check",
        "--disable-background-networking",
        "--disable-component-update",
        "--disable-sync",
        "--disable-extensions",
        "--disable-default-apps",
        "--disable-breakpad",
        "--disable-crash-reporter",
        "--disable-domain-reliability",
        "--disable-client-side-phishing-detection",
        "--disable-background-timer-throttling",
        "--disable-renderer-backgrounding",
        "--use-mock-keychain",
        "--password-store=basic",
        "--metrics-recording-only",
        "--mute-audio",
        "--hide-scrollbars",
        "--force-webrtc-ip-handling-policy=disable_non_proxied_udp",
        "--disable-features=Translate,MediaRouter,OptimizationHints,DialMediaRouteProvider,"
        "AutofillServerCommunication,CertificateTransparencyComponentUpdater,InterestFeedContentSuggestions,"
        "PrivacySandboxSettings4,SafeBrowsingEnhancedProtection",
        std::format("--window-size={},{}", o.width, o.height),
    };
    if (o.headless) a.emplace_back("--headless");
    if (!o.proxy_server.empty()) {
        a.push_back("--proxy-server=" + o.proxy_server);
        a.emplace_back("--proxy-bypass-list=<-loopback>");
    }
    for (const auto& e : o.extra_args) a.push_back(e);
    return a;
}

}   // namespace astrala::cdp
