// Shared helpers of the port-ui1 UI ports (chat_ported_test.cpp, appx_ported_test.cpp, admin_ported_test.cpp,
// agent_entry_ported_test.cpp, appupdate_ported_test.cpp, chatx_ported_test.cpp): what Playwright did that uikit.hpp
// has no call for (keys beyond its table, file inputs, mouse drags, downloads, bounding boxes) done with raw DevTools
// commands, and tests/helpers.py ServerMode (an admin, two builders, two users on a server-mode Astrala).
#pragma once

#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "uikit.hpp"

namespace ui1 {

using namespace uikit;

inline constexpr std::string_view kAdminPw = "admin-password-123456";   // tests/helpers.py ADMIN_PW
inline constexpr std::string_view kUserPw = "user-password-123456";     // tests/helpers.py USER_PW
inline constexpr std::string_view kFake = "ollama::fake-native";        // tests/helpers.py FAKE
inline constexpr std::string_view kFakeTags = "lmstudio::fake-tags";    // tests/helpers.py FAKE_TAGS

inline void report(const std::vector<std::string>& errors) {
    for (const auto& e : errors) std::fputs(std::format("  error: {}\n", e).c_str(), stderr);
}

inline void note(std::string_view s) { std::fputs(std::format("  note: {}\n", s).c_str(), stderr); }

// ASTRALA_ENGINES_DIR pointed at an empty folder inside the scratch data folder (no real engine is ever found).
inline std::vector<std::string> engines_env(const fs::path& data) {
    std::error_code ec;
    fs::create_directories(data / "no-engines", ec);
    return {"ASTRALA_ENGINES_DIR=" + (data / "no-engines").string()};
}

inline bool wait_for(const std::function<bool()>& f, std::chrono::milliseconds timeout = 10s) {   // harness eventually()
    const auto until = std::chrono::steady_clock::now() + uikit::patient(timeout);
    do {
        if (f()) return true;
        std::this_thread::sleep_for(100ms);
    } while (std::chrono::steady_clock::now() < until);
    return false;
}

inline Json J(std::string_view text) {
    auto j = Json::parse(text);
    return j ? *j : Json();
}

inline std::string S(const Json& j) { return std::string(j.string_or("")); }

// keyboard.press for keys uikit's table lacks (ArrowLeft/Right, Space, Meta+/ ...): key, code, virtual key, text.
inline void key(Browser& b, std::string_view k, std::string_view code, int vk, std::string_view text = {}, int modifiers = 0) {
    Json down = Json::object({{"type", "keyDown"}, {"key", k}, {"code", code}, {"windowsVirtualKeyCode", vk}, {"modifiers", modifiers}});
    if (!text.empty()) down.set("text", text);
    (void)b.command("Input.dispatchKeyEvent", down);
    Json up = Json::object({{"type", "keyUp"}, {"key", k}, {"code", code}, {"windowsVirtualKeyCode", vk}, {"modifiers", modifiers}});
    (void)b.command("Input.dispatchKeyEvent", up);
}
inline void arrow_left(Browser& b) { key(b, "ArrowLeft", "ArrowLeft", 37); }
inline void arrow_right(Browser& b) { key(b, "ArrowRight", "ArrowRight", 39); }
inline void space(Browser& b) { key(b, " ", "Space", 32, " "); }

// Element bounding box {x, y, width, height} of the first match of a JavaScript element expression; null when none.
inline Json box(Browser& b, std::string_view element_expression) {
    return b.eval(std::format("(() => {{ const e = {}; if (!e) return null; const r = e.getBoundingClientRect(); "
                              "return {{x: r.x, y: r.y, width: r.width, height: r.height}}; }})()", element_expression));
}

// page.mouse.move/down/move(steps)/up.
inline void mouse(Browser& b, std::string_view type, double x, double y) {
    Json e = Json::object({{"type", type}, {"x", x}, {"y", y}, {"button", type == "mouseMoved" ? "none" : "left"}, {"clickCount", 1}});
    if (type == "mouseMoved") e.set("buttons", 0);
    (void)b.command("Input.dispatchMouseEvent", e);
}
inline void drag(Browser& b, double x0, double y0, double x1, double y1, int steps = 5) {
    mouse(b, "mouseMoved", x0, y0);
    mouse(b, "mousePressed", x0, y0);
    for (int i = 1; i <= steps; ++i) {
        const double x = x0 + (x1 - x0) * i / steps, y = y0 + (y1 - y0) * i / steps;
        (void)b.command("Input.dispatchMouseEvent",
                        Json::object({{"type", "mouseMoved"}, {"x", x}, {"y", y}, {"button", "left"}, {"buttons", 1}}));
    }
    mouse(b, "mouseReleased", x1, y1);
}

// locator.set_input_files: the files (written by the caller) on the first element the expression returns.
inline bool set_files(Browser& b, std::string_view element_expression, const std::vector<fs::path>& files) {
    const Json r = b.command("Runtime.evaluate", Json::object({{"expression", element_expression}, {"returnByValue", false}}));
    const std::string oid = S(r.at_path({"result", "objectId"}));
    if (oid.empty()) return false;
    Json list = Json::array();
    for (const auto& f : files) list.push_back(f.string());
    const Json s = b.command("DOM.setFileInputFiles", Json::object({{"files", list}, {"objectId", oid}}));
    return s.is_object() && !s.contains("__error");
}

// accept_downloads: downloads land in `dir` (browser-wide setting of this Chrome).
inline void downloads_to(Browser& b, const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    (void)b.command("Browser.setDownloadBehavior", Json::object({{"behavior", "allow"}, {"downloadPath", dir.string()}}), true);
}
// The first finished download in dir (Chrome writes *.crdownload until it is done).
inline fs::path wait_download(const fs::path& dir, std::chrono::milliseconds timeout = 15s) {
    fs::path got;
    (void)wait_for([&] {
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(dir, ec))
            if (e.is_regular_file() && e.path().extension() != ".crdownload") { got = e.path(); return true; }
        return false;
    }, timeout);
    return got;
}

inline std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// ---- tests/helpers.py ServerMode -------------------------------------------------------------------------------
// A signed-in API client (helpers.Api): cookies kept, CSRF header sent with every request.
struct Api {
    std::unique_ptr<Client> c;
    std::string hdr;   // "X-CSRF-Token: ...\r\n"
    std::string id;
    Reply r(std::string_view method, std::string_view target, const Json& body = Json()) {
        const std::string b = body.is_null() ? std::string() : body.dump();
        return c->send(method, target, b, hdr + (b.empty() ? "" : "Content-Type: application/json\r\n") + "Accept: application/json\r\n");
    }
};

class ServerMode {
public:
    ServerMode(std::string_view name, const Json& providers, Json settings = Json::object(),
               AccountMode accounts = AccountMode::advanced)
        : accounts_(accounts) {
        Json s = Json::object({{"default_model", kFake}});
        for (const auto& [k, v] : settings.members()) s.set(k, v);
        data_ = make_data(name, s, providers);
        port_ = free_port();
        toml_ = data_ / "astrala.toml";
        std::ofstream(toml_) << std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\n"
                                            "[scheduler]\nrequests_per_minute = 0\nper_user_concurrent = 4\nmax_concurrent_per_model = 4\n", port_);
    }
    bool start() {
        auto env = base_env(data_);
        env.push_back(std::format("ASTRALA_ADMIN_PASSWORD={}", kAdminPw));
        for (auto& e : engines_env(data_)) env.push_back(e);
        std::string out;
        if (run_server_once({"--config", toml_.string(), "--create-admin", "admin@example.com"}, env, out) != 0) {
            std::fputs(out.c_str(), stderr);
            return false;
        }
        srv_ = std::make_unique<Server>(data_, std::vector<std::string>{"--config", toml_.string()}, engines_env(data_), port_);
        srv_->set_accounts(accounts_);
        if (!srv_->start()) return false;
        if (!login("admin@example.com", kAdminPw, admin)) return false;
        const std::pair<const char*, const char*> roles[] = {{"builder", "builder"}, {"builder-b", "builder"}, {"user-a", "user"}, {"user-b", "user"}};
        Api* apis[] = {&builder, &builder_b, &user_a, &user_b};
        for (std::size_t i = 0; i < 4; ++i) {
            const std::string email = std::format("{}@example.com", roles[i].first);
            const Reply r = admin.r("POST", "/api/admin/users", Json::object({{"email", email}, {"password", kUserPw}, {"role", roles[i].second}}));
            if (r.status != 200 && r.status != 201) { std::fputs(r.body.c_str(), stderr); return false; }
            if (!login(email, kUserPw, *apis[i])) return false;
        }
        return true;
    }
    bool login(std::string_view email, std::string_view password, Api& api) {
        api.c = std::make_unique<Client>(port_);
        const Reply r = api.c->post("/auth/login", Json::object({{"email", email}, {"password", password}}));
        if (r.status != 200) { std::fputs(r.body.c_str(), stderr); return false; }
        const Json me = api.c->get("/api/me").json();
        api.hdr = "X-CSRF-Token: " + S(me["csrf"]) + "\r\n";
        api.id = me["id"].is_string() ? S(me["id"]) : S(me.at_path({"user", "id"}));
        return true;
    }
    [[nodiscard]] std::string base() const { return std::format("http://127.0.0.1:{}", port_); }
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    [[nodiscard]] const fs::path& data() const noexcept { return data_; }
    void stop() { if (srv_) srv_->stop(); }
    Api admin, builder, builder_b, user_a, user_b;

private:
    fs::path data_, toml_;
    std::uint16_t port_ = 0;
    AccountMode accounts_;
    std::unique_ptr<Server> srv_;
};

// Sign in through the login page (tests/ui/test_ui_admin.py signed_in).
inline bool sign_in(Browser& b, std::string_view base, std::string_view email, std::string_view password) {
    if (!b.goto_url(std::string(base) + "/?nosplash")) return false;
    if (!b.wait_js("location.pathname.includes('/login') && !!document.querySelector('input[name=email]')")) return false;
    if (!b.fill("input[name=email]", email) || !b.fill("input[name=password]", password)) return false;
    if (!b.click("form button[type=submit], form input[type=submit]")) return false;
    if (!b.wait_visible("#app", 10s)) return false;
    b.wait_ms(500);
    return true;
}

}   // namespace ui1
