// Shared helpers of the port-ui2 UI tests (cpp/tests/PORTED_UNIT_UI.md (ledger of port-ui2)): the C++ ports of tests/ui/test_ui_code,
// create, create_video, create_audio, modelsx, studiotest, flows, license, publish, selftools, workbench,
// chat_audio, actions, media and mcpx. Header only; every test file that includes it is built only with the HTTP
// kit (UI_HAVE_KIT): its fakes (kit/fake_openai.hpp, FakeHttpServer) and its standalone engines (ASTRALA_KIT_TOOLS).
//
// Data-folder safety: every server runs on a make_data() folder under the suite's scratch root (.test-data/...),
// with ASTRALA_ENGINES_DIR pointed at a scratch folder (empty unless a test puts a fake engine there).
#pragma once

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <set>
#include <span>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <format>
#include <fstream>
#include <numbers>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/crypto/codec.hpp"
#include "test.hpp"
#include "uikit.hpp"

namespace ui2 {

using namespace uikit;

inline std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\n' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
    std::size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\n' || s[a] == '\t' || s[a] == '\r')) ++a;
    return s.substr(a);
}

// A JSON string value as std::string ("" for anything else).
inline std::string jstr(const Json& v) { return std::string(v.string_or("")); }

inline bool report(const std::vector<std::string>& errors) {
    for (const auto& e : errors) std::fputs(std::format("  error: {}\n", e).c_str(), stderr);
    return errors.empty();
}

inline fs::path shot(std::string_view name) { return scratch_root() / "shots" / std::string(name); }

// An empty engines folder for one server (ASTRALA_ENGINES_DIR): no engine at all unless the test copies one in.
inline fs::path engines_dir(std::string_view name) {
    const fs::path d = scratch_root() / "engines" / std::string(name);
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d, ec);
    return d;
}
inline std::vector<std::string> engines_env(const fs::path& dir) { return {"ASTRALA_ENGINES_DIR=" + dir.string()}; }

// A standalone fake of the HTTP kit: <build>/src/http_suite/astrala-<name>.
inline fs::path kit_tool(std::string_view name) { return fs::path(ASTRALA_KIT_TOOLS) / std::format("astrala-{}", name); }

// Copies `program` into `dir` as a regular executable named `as` (platform::engine_program refuses symlinks).
inline bool install_exe(const fs::path& program, const fs::path& dir, std::string_view as) {
    std::error_code ec;
    const fs::path to = dir / std::string(as);
    fs::remove(to, ec);
    if (!fs::copy_file(program, to, ec) || ec) return false;
    fs::permissions(to, fs::perms::owner_all, ec);
    return !ec;
}

inline void write_text(const fs::path& p, std::string_view text) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream(p, std::ios::binary) << text;
}

inline std::string read_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// A Hugging Face hub entry: blobs + snapshot symlinks + refs/main (as huggingface_hub writes it).
inline void hub_files(const fs::path& hub, std::string_view repo, const std::vector<std::string>& files, std::string_view content_prefix,
                      std::string_view snapshot = {}) {
    std::string dashed(repo);
    for (std::size_t p; (p = dashed.find('/')) != std::string::npos;) dashed.replace(p, 1, "--");
    const fs::path base = hub / ("models--" + dashed);
    const std::string snapid = snapshot.empty() ? std::string(40, 'a') : std::string(snapshot);
    std::error_code ec;
    for (std::size_t i = 0; i < files.size(); ++i) {
        const fs::path blob = base / "blobs" / std::format("{:040d}", i);
        write_text(blob, std::string(content_prefix) + files[i]);
        const fs::path target = base / "snapshots" / snapid / files[i];
        fs::create_directories(target.parent_path(), ec);
        if (!fs::exists(fs::symlink_status(target))) fs::create_symlink(fs::relative(blob, target.parent_path()), target, ec);
    }
    write_text(base / "refs" / "main", snapid);
}

// Runs a program (argument vector, no shell) and waits up to 60 s; returns the exit status, output in `out`.
inline int run(const std::vector<std::string>& argv, std::string* out = nullptr, std::vector<std::string> env = {}) {
    static int serial = 0;
    const fs::path log = scratch_root() / std::format("run-{}-{}.log", ::getpid(), serial++);
    if (env.empty()) env = {"PATH=/usr/bin:/bin:/usr/local/bin:/opt/homebrew/bin", "HOME=" + (scratch_root() / "githome").string(),
                            "GIT_CONFIG_NOSYSTEM=1"};
    Child c;
    if (!c.start(argv, env, log)) return -1;
    const int rc = c.wait_exit(60s);
    if (out != nullptr) *out = read_text(log);
    std::error_code ec;
    fs::remove(log, ec);
    return rc;
}

// A 16-bit mono PCM WAV of a sine tone (numpy + wave in the Python tests).
inline std::string wav(double seconds, int rate, double freq, double amplitude, double tremolo = 0) {
    const auto n = static_cast<std::uint32_t>(seconds * rate);
    std::string o;
    auto le = [&](std::uint32_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) o.push_back(static_cast<char>((v >> (8 * i)) & 0xFFU));
    };
    o += "RIFF";
    le(36 + n * 2, 4);
    o += "WAVEfmt ";
    le(16, 4);
    le(1, 2);
    le(1, 2);
    le(static_cast<std::uint32_t>(rate), 4);
    le(static_cast<std::uint32_t>(rate) * 2, 4);
    le(2, 2);
    le(16, 2);
    o += "data";
    le(n * 2, 4);
    for (std::uint32_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / rate;
        double a = amplitude * std::sin(2 * std::numbers::pi * freq * t);
        if (tremolo > 0) a *= 0.6 + 0.4 * std::sin(2 * std::numbers::pi * tremolo * t);
        const auto s = static_cast<std::int16_t>(std::lround(std::clamp(a, -1.0, 1.0) * 32767.0));
        le(static_cast<std::uint16_t>(s), 2);
    }
    return o;
}

inline std::string b64(std::string_view bytes) { return astrala::crypto::codec::base64_encode(std::as_bytes(std::span(bytes))); }

// Playwright set_input_files with an in-memory file: a DataTransfer assigned to the first input matching css, then
// "input" and "change" events (what the browser fires when the user picks a file).
inline bool set_file(Browser& b, std::string_view css, std::string_view name, std::string_view mime, std::string_view bytes) {
    const std::string expr = std::format(
        "(() => {{ const el = document.querySelector({}); if (!el) return false;"
        " const raw = atob({}); const u = new Uint8Array(raw.length); for (let i = 0; i < raw.length; i++) u[i] = raw.charCodeAt(i);"
        " const dt = new DataTransfer(); dt.items.add(new File([u], {}, {{type: {}}})); el.files = dt.files;"
        " el.dispatchEvent(new Event('input', {{bubbles: true}})); el.dispatchEvent(new Event('change', {{bubbles: true}})); return true; }})()",
        js(css), js(b64(bytes)), js(name), js(mime));
    return b.wait_js(std::format("document.querySelector({})", js(css)), 10s) && b.eval(expr).truthy();
}

// The first frame (Page.getFrameTree) whose URL contains `part`: evaluates `expression` in an isolated world of it
// (Playwright frame_locator / frame.evaluate). Null when there is no such frame or it cannot be reached.
inline Json eval_in_frame(Browser& b, std::string_view part, std::string_view expression) {
    const Json tree = b.command("Page.getFrameTree");
    std::string frame_id;
    std::vector<Json> stack{tree["frameTree"]};
    while (!stack.empty() && frame_id.empty()) {
        const Json n = stack.back();
        stack.pop_back();
        if (n["frame"]["url"].str().contains(part) && n["frame"]["parentId"].is_string()) frame_id = n["frame"]["id"].str();
        for (const auto& c : n["childFrames"].items()) stack.push_back(c);
    }
    if (frame_id.empty()) return Json();
    const Json w = b.command("Page.createIsolatedWorld", Json::object({{"frameId", frame_id}, {"worldName", "ui2"}}));
    if (!w["executionContextId"].is_number()) return Json();
    const Json r = b.command("Runtime.evaluate", Json::object({{"expression", std::string(expression)}, {"contextId", w["executionContextId"]},
                                                              {"returnByValue", true}, {"awaitPromise", true}}));
    return r["result"]["value"];
}

inline bool wait_in_frame(Browser& b, std::string_view part, std::string_view expression, std::chrono::milliseconds timeout = 15s) {
    const auto until = std::chrono::steady_clock::now() + uikit::patient(timeout);
    while (std::chrono::steady_clock::now() < until) {
        if (eval_in_frame(b, part, expression).truthy()) return true;
        std::this_thread::sleep_for(150ms);
    }
    return false;
}

// Text of the first element matching css whose text contains has_text ("" if none): locator(css, has_text=...).inner_text().
inline std::string text_of(Browser& b, std::string_view css, std::string_view has_text = {}) {
    return jstr(b.eval(std::format("(() => {{ const e = [...document.querySelectorAll({})].find((x) => x.innerText.includes({})); return e ? e.innerText : ''; }})()",
                              js(css), js(has_text))));
}

// Waits until an element matching css whose innerText contains has_text is visible.
inline bool wait_has_text(Browser& b, std::string_view css, std::string_view has_text, std::chrono::milliseconds timeout = 15s) {
    return b.wait_js(std::format("[...document.querySelectorAll({})].some((x) => x.innerText.includes({}) && x.getClientRects().length)",
                                 js(css), js(has_text)),
                     timeout);
}

// get_by_text(text).first.wait_for(): case-insensitive (CSS text-transform changes innerText), visible text only.
inline bool wait_text_ci(Browser& b, std::string_view text, std::chrono::milliseconds timeout = 15s) {
    std::string low(text);
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return b.wait_js(std::format("document.body && document.body.innerText.toLowerCase().includes({})", js(low)), timeout);
}

inline bool no_horizontal_overflow(Browser& b) {
    return b.eval("document.documentElement.scrollWidth <= window.innerWidth + 1").truthy();
}

// A local-mode server on a fresh data folder, with an empty engines folder.
struct Local {
    fs::path engines;
    Server srv;
    bool started = false;
    Local(std::string_view name, const Json& settings, const Json& providers = Json(), std::vector<std::string> env = {})
        : engines(engines_dir(name)), srv(make_data(name, settings, providers), {}, with_engines(std::move(env), engines)) {}
    static std::vector<std::string> with_engines(std::vector<std::string> env, const fs::path& e) {
        env.push_back("ASTRALA_ENGINES_DIR=" + e.string());
        return env;
    }
    bool start() { return started = srv.start(); }
};

inline Json fake_settings(bool tools = false) {
    return Json::object({{"default_model", "ollama::fake-native"}, {"tools_enabled", tools}, {"preload_on_open", false}});
}

}   // namespace ui2
