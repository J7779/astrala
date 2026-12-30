// Port of tests/ui/test_ui_chat.py (Playwright) onto the C++ CDP kit: the Chat page in local mode with the fake
// models -- branching by editing survives a reload, sidebar organisation through the per-chat menu and the filters,
// temporary chats store nothing, Continue appends to the same reply, advanced options reach the backend, an attached
// CSV reaches the prompt, code blocks get a Preview button, Share downloads HTML, no console errors at 1440 / 390 px.
//
// The fake Ollama is the http_suite kit's port of tests/fake_openai_server.py (kit/fake_openai.hpp): its BODIES record
// every request body without "messages" (as Python's fake.BODIES), plus "_user_text" (the last user message's text)
// and "_system"; the Python test recorded full bodies by patching the handler, this port reads those two fields.
// Deliberate differences: "Read aloud" is not checked (text-to-speech was removed with MLX speech: the C++ server has
// no media_tts_model), the page's own fetch() is wrapped to see PUT requests (page.on("request") in Python).
#ifdef UI_HAVE_KIT
#include <algorithm>
#include <regex>

#include "kit/fake_openai.hpp"
#include "port_ui1_kit.hpp"
#include "test.hpp"

using namespace ui1;
namespace fake = astrala::kit::fake;

namespace {

constexpr std::string_view kReply = "Hello from fake-native on ollama";

struct ChatSite {
    std::unique_ptr<astrala::kit::FakeHttpServer> ollama, lmstudio;
    std::unique_ptr<Server> srv;
    bool ok = false;
    ChatSite() {
        ollama = fake::start("ollama", 0);
        lmstudio = fake::start("lmstudio", 0);
        const auto data = make_data("chatui-main", Json::object({{"default_model", kFake}, {"tools_enabled", false}, {"preload_on_open", false},
                                                                 {"media_stt_model", "ollama::whisper-1"}, {"media_tts_model", "ollama::tts-1"},
                                                                 {"media_image_model", "ollama::img"}}),
                                    fake_provider_config(ollama->port(), lmstudio->port()));
        srv = std::make_unique<Server>(data, std::vector<std::string>{}, engines_env(data));
        ok = srv->start();
    }
};

ChatSite& site() {
    static ChatSite s;
    return s;
}

std::string base() { return site().srv->base(); }
std::uint16_t port() { return site().srv->port(); }

bool open_page(Browser& b, std::string_view url, int width = 1440, int height = 900) {
    if (!b.ok() || !b.new_page({.width = width, .height = height, .nosplash_script = false})) return false;
    if (!b.goto_url(url)) return false;
    return b.wait_visible("#composer-input", 10s);
}

void send(Browser& b, std::string_view text) {
    (void)b.fill("#composer-input", text);
    b.press("Enter");
}

bool wait_idle(Browser& b, std::chrono::milliseconds timeout = 20s) {
    const bool ok = b.wait_detached("#page-chat .streaming", timeout);
    b.wait_ms(400);
    return ok;
}

// get_by_text(label, exact=True).first inside ".menu .mi .h"
bool menu_item(Browser& b, std::string_view label) {
    return b.click_js(std::format("[...document.querySelectorAll('.menu .mi .h')].find((e) => e.textContent.trim() === {})", js(label)));
}

// The first element with an own text node equal to text (get_by_text(text, exact=True).first).
std::string exact_text_js(std::string_view text) {
    return std::format("[...document.querySelectorAll('body *')].find((e) => e.offsetParent && [...e.childNodes].some((n) => "
                       "n.nodeType === 3 && n.textContent.trim() === {}))", js(text));
}

int count_has(Browser& b, std::string_view css, std::string_view text) {
    return static_cast<int>(b.eval(std::format("[...document.querySelectorAll({})].filter((e) => e.innerText.includes({})).length",
                                               js(css), js(text))).int_or(-1));
}

bool wait_has(Browser& b, std::string_view css, std::string_view text, std::chrono::milliseconds timeout) {
    return b.wait_js(std::format("[...document.querySelectorAll({})].some((e) => e.offsetParent && e.innerText.includes({}))", js(css), js(text)), timeout);
}

Json chats() { return http(port(), "GET", "/api/chats").json()["chats"]; }

// The stored chat whose title starts with `title` (new chats keep the #/chat URL); null unless exactly one.
Json current_chat(std::string_view title) {
    std::vector<Json> rows;
    for (const auto& c : chats().items())
        if (S(c["title"]).starts_with(title)) rows.push_back(c);
    if (rows.size() != 1) {
        note(std::format("{} chats titled {}", rows.size(), title));
        return Json();
    }
    return http(port(), "GET", "/api/chats/" + S(rows[0]["id"])).json();
}

// The fake Ollama's /api/chat bodies since n0 whose last user message contains `user_text` (title and other
// background calls the server makes meanwhile are left out).
std::vector<Json> ollama_chats(std::size_t n0, std::string_view user_text = {}) {
    std::vector<Json> out;
    for (auto& b : fake::bodies_since(n0))
        if (S(b["kind"]) == "ollama" && S(b["path"]) == "/api/chat" && S(b["_user_text"]).contains(user_text)) out.push_back(b);
    return out;
}

std::vector<std::string> all_texts(Browser& b, std::string_view css) {
    std::vector<std::string> out;
    for (const auto& t : b.eval(std::format("[...document.querySelectorAll({})].map((e) => e.innerText)", js(css))).items()) out.push_back(S(t));
    return out;
}

void hover(Browser& b, std::string_view element_expression) {
    const Json bx = box(b, element_expression);
    if (bx.is_object()) mouse(b, "mouseMoved", bx["x"].double_or(0) + bx["width"].double_or(0) / 2, bx["y"].double_or(0) + bx["height"].double_or(0) / 2);
}

}   // namespace

TEST(ui_chat__edit_creates_a_branch_that_survives_reload) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash#/chat"));
    send(b, "first question");
    REQUIRE(b.wait_text(kReply, 20s));
    CHECK(wait_idle(b));
    hover(b, "document.querySelector('.msg.user')");
    CHECK(b.click_js("document.querySelector('.msg.user').querySelector(\"button[title^='Edit and resend']\")"));
    CHECK(b.fill_js("[...document.querySelectorAll('textarea.input')].at(-1)", "second question"));
    CHECK(b.click_role("button", "Resend", true));
    CHECK(wait_has(b, ".msg.user", "second question", 10s));
    CHECK(wait_idle(b));
    CHECK_EQ(b.inner_text(".cx-branch-pos"), std::string("2/2"));
    CHECK(b.click(".cx-branch-nav button[title='Previous branch']"));
    CHECK(wait_has(b, ".msg.user", "first question", 5s));
    CHECK_EQ(b.inner_text(".cx-branch-pos"), std::string("1/2"));
    CHECK_EQ(count_has(b, ".msg.user", "second question"), 0);
    b.wait_ms(600);
    const Json chat = current_chat("first question");
    REQUIRE(chat.is_object());
    std::vector<std::string> users;
    bool all_ids = true;
    for (const auto& m : chat["messages"].items()) {
        if (S(m["role"]) == "user") users.push_back(S(m["content"]));
        all_ids = all_ids && m["id"].truthy();
    }
    CHECK(users == std::vector<std::string>({"first question"}));
    CHECK(all_ids);
    CHECK(chat.at_path({"tree", "forks"}).truthy());
    REQUIRE(b.goto_url(base() + "/?nosplash#/chat/" + S(chat["id"])));
    b.reload();
    CHECK(wait_has(b, ".msg.user", "first question", 10s));
    CHECK_EQ(b.inner_text(".cx-branch-pos"), std::string("1/2"));
    CHECK(b.click(".cx-branch-nav button[title='Next branch']"));
    CHECK(wait_has(b, ".msg.user", "second question", 5s));
    // the overview lists both branches
    CHECK(b.click(".cx-branch-nav button[title='All branches']"));
    CHECK(b.wait_js("document.querySelectorAll('.cx-branch-row').length > 0", 5s));
    CHECK(uikit::count_is([&] { return b.count(".cx-branch-row"); }, 2));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_chat__sidebar_pin_folder_tags_archive_and_filters) {
    REQUIRE(site().ok);
    for (const auto& [cid, title] : {std::pair{"org-a", "Alpha chat"}, std::pair{"org-b", "Beta chat"}}) {
        const Json body = Json::object({{"title", title}, {"model", kFake},
                                        {"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", title}})})}});
        CHECK(http(port(), "PUT", std::format("/api/chats/{}", cid), body.dump(), "Content-Type: application/json\r\n").status == 200);
    }
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash#/chat"));
    int serial = 0;
    auto row_menu = [&](std::string_view title) {
        const std::string tag = std::format("row{}", ++serial);
        if (!b.tag(".chat-side .side-item", title, tag)) return false;
        hover(b, std::format("document.querySelector('[data-uitest={}]')", tag));
        return b.click(std::format("[data-uitest={}] .cx-chat-menu", tag));
    };
    CHECK(row_menu("Alpha chat"));
    CHECK(menu_item(b, "Pin"));
    CHECK(wait_has(b, ".chat-side .side-group", "Pinned", 5s));
    CHECK(row_menu("Alpha chat"));
    CHECK(menu_item(b, "Move to folder…"));
    CHECK(menu_item(b, "New folder…"));
    CHECK(b.fill_js("[...document.querySelectorAll('label.field input[type=text]')].at(-1)", "Work"));
    CHECK(b.click_role("button", "Move", true));
    b.wait_ms(500);
    CHECK(row_menu("Alpha chat"));
    CHECK(menu_item(b, "Edit tags…"));
    CHECK(b.fill_js("[...document.querySelectorAll('label.field input[type=text]')].at(-1)", "alpha, beta"));
    CHECK(b.click_role("button", "Save", true));
    b.wait_ms(500);
    CHECK(row_menu("Beta chat"));
    CHECK(menu_item(b, "Archive"));
    b.wait_ms(600);
    Json a, bee;
    for (const auto& c : http(port(), "GET", "/api/chatlist?archived=0").json()["chats"].items()) {
        if (S(c["id"]) == "org-a") a = c;
        if (S(c["id"]) == "org-b") bee = c;
    }
    REQUIRE(a.is_object());
    std::vector<std::string> tags;
    for (const auto& t : a["tags"].items()) tags.push_back(S(t));
    std::ranges::sort(tags);
    CHECK(a["pinned"].truthy());
    CHECK_EQ(S(a["folder"]), std::string("Work"));
    CHECK(tags == std::vector<std::string>({"alpha", "beta"}));
    CHECK(bee.is_null());
    CHECK_EQ(count_has(b, ".chat-side .side-item", "Beta chat"), 0);
    // filters: the Archived view, then a folder
    CHECK(b.click(".chat-side .cx-side-filters .chip", "Archived"));
    CHECK(wait_has(b, ".chat-side .side-item", "Beta chat", 5s));
    CHECK_EQ(count_has(b, ".chat-side .side-item", "Alpha chat"), 0);
    CHECK(b.click(".chat-side .cx-side-filters .chip", "Archived"));
    CHECK(wait_has(b, ".chat-side .side-item", "Alpha chat", 5s));
    CHECK(b.click(".chat-side .cx-side-filters .chip", "Folder"));
    CHECK(menu_item(b, "Work"));
    b.wait_ms(600);
    auto titles = all_texts(b, ".chat-side .side-item .h");
    CHECK(std::ranges::any_of(titles, [](const std::string& t) { return t.contains("Alpha chat"); }));
    CHECK(std::ranges::none_of(titles, [](const std::string& t) { return t.contains("first question"); }));
    CHECK(b.click(".chat-side .cx-side-filters .chip", "Work"));
    CHECK(menu_item(b, "All folders"));
    CHECK(b.click(".chat-side .cx-side-filters .chip", "Tag"));
    CHECK(menu_item(b, "alpha"));
    b.wait_ms(600);
    titles = all_texts(b, ".chat-side .side-item .h");
    CHECK(std::ranges::all_of(titles, [](const std::string& t) { return t.contains("Alpha chat"); }));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_chat__temporary_chat_is_not_stored) {
    REQUIRE(site().ok);
    std::vector<std::string> before;
    for (const auto& c : chats().items()) before.push_back(S(c["id"]));
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = 1440, .height = 900, .nosplash_script = false}));
    // page.on("request") for PUT .../api/chats/...: the page's fetch() records them
    (void)b.command("Page.addScriptToEvaluateOnNewDocument", Json::object({{"source",
        "window.__puts = []; const __f = window.fetch; window.fetch = function (i, o) { try { const m = ((o && o.method) || (i && i.method) || 'GET').toUpperCase();"
        " const u = typeof i === 'string' ? i : (i && i.url) || String(i); if (m === 'PUT' && u.includes('/api/chats/')) window.__puts.push(u); } catch (e) {}"
        " return __f.apply(this, arguments); };"}}));
    REQUIRE(b.goto_url(base() + "/?nosplash#/chat"));
    REQUIRE(b.wait_visible("#composer-input", 10s));
    CHECK(b.click("#temp-toggle"));
    CHECK(wait_has(b, ".cx-banner", "Temporary chat", 5s));
    send(b, "a secret temporary question");
    CHECK(b.wait_text(kReply, 20s));
    CHECK(wait_idle(b));
    std::vector<std::string> after;
    bool secret_title = false;
    for (const auto& c : chats().items()) {
        after.push_back(S(c["id"]));
        secret_title = secret_title || S(c["title"]).contains("secret");
    }
    std::ranges::sort(before);
    std::ranges::sort(after);
    CHECK(after == before);
    CHECK(!secret_title);
    const Json puts = b.eval("window.__puts");
    if (puts.size()) note(puts.dump());
    CHECK(puts.is_array() && puts.size() == 0);
    b.reload();
    CHECK(b.wait_visible("#composer-input", 10s));
    b.wait_ms(500);
    CHECK_EQ(count_has(b, ".msg.user", "secret"), 0);
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_chat__stop_then_continue_appends_to_the_same_reply) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash#/chat"));
    fake::set_delay(0.12);
    send(b, "please answer slowly");
    const bool streaming = b.wait_visible(".msg.assistant .content", 20s);
    b.wait_ms(500);
    CHECK(b.click(".send-btn"));   // stop
    const bool cont = b.wait_visible(".cx-continue", 10s);
    fake::set_delay(0.01);
    REQUIRE(streaming);
    REQUIRE(cont);
    const Json first = current_chat("please answer slowly");
    REQUIRE(first.is_object());
    std::vector<Json> before;
    for (const auto& m : first["messages"].items()) if (S(m["role"]) == "assistant") before.push_back(m);
    REQUIRE(before.size() == 1);
    CHECK(before[0]["stopped"].truthy());
    const std::size_t n0 = fake::bodies_size();
    CHECK(b.click(".cx-continue"));
    b.wait_ms(300);
    CHECK(wait_idle(b));
    const Json chat = current_chat("please answer slowly");
    REQUIRE(chat.is_object());
    std::vector<Json> replies;
    for (const auto& m : chat["messages"].items()) if (S(m["role"]) == "assistant") replies.push_back(m);
    REQUIRE(replies.size() == 1);
    const std::string was = S(before[0]["content"]), now = S(replies[0]["content"]);
    CHECK(now.starts_with(was));
    CHECK(now.size() > was.size());
    CHECK(!replies[0]["stopped"].truthy());
    CHECK(!ollama_chats(n0).empty());   // continue reached the backend
    CHECK(uikit::count_is([&] { return b.count(".msg.assistant"); }, 1));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_chat__advanced_options_reach_the_backend) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash#/chat"));
    CHECK(b.click("#composer-adv"));
    // the dialog focuses its first field on the next frame; wait for that so typing cannot land in the wrong field
    CHECK(b.wait_js("!!document.activeElement && !!document.activeElement.closest('.cx-adv')", 5s));
    b.wait_ms(200);
    CHECK(b.fill("input[aria-label='Seed']", "7"));
    CHECK(b.fill_js("document.querySelectorAll('.cx-adv textarea')[1]", "END"));
    // an invalid schema is refused in the dialog
    CHECK(b.click_js(exact_text_js("JSON schema")));
    CHECK(b.fill(".cx-adv-schema textarea", "{not json"));
    CHECK(b.click_role("button", "Apply", true));
    CHECK(b.wait_js("(document.querySelector('.cx-adv-err') || {}).innerText?.includes('not valid JSON')", 5s));
    CHECK(b.click_js(exact_text_js("Text")));
    CHECK(b.click_role("button", "Apply", true));
    b.wait_ms(300);
    CHECK(b.inner_text("#composer-adv").contains("seed 7"));
    const std::size_t n0 = fake::bodies_size();
    send(b, "options test");
    CHECK(b.wait_text(kReply, 20s));
    CHECK(wait_idle(b));
    const auto bodies = ollama_chats(n0, "options test");
    REQUIRE(!bodies.empty());
    const Json& body = bodies.back();
    CHECK_EQ(body.at_path({"options", "seed"}).int_or(-1), 7);
    CHECK_EQ(body.at_path({"options", "stop"}).dump(), std::string("[\"END\"]"));
    const Json chat = current_chat("options test");
    CHECK_EQ(chat.at_path({"options", "seed"}).int_or(-1), 7);
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_chat__attached_csv_reaches_the_prompt) {
    REQUIRE(site().ok);
    const fs::path dir = scratch_root() / "chatui-files";
    fs::create_directories(dir);
    std::ofstream(dir / "cities.csv") << "city,population\nOslo,709000\nBergen,291000\n";
    {
        std::ofstream bin(dir / "x.bin", std::ios::binary);
        bin.write("\0\1", 2);
    }
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash#/chat"));
    REQUIRE(set_files(b, "document.querySelector('#page-chat input[type=file]')", {dir / "cities.csv"}));
    CHECK(wait_has(b, ".cx-file-chip", "cities.csv", 10s));
    // the remove button appears once the text is extracted (the chip is re-rendered, so it is looked up again)
    CHECK(b.wait_js("[...document.querySelectorAll('.cx-file-chip')].some((c) => c.innerText.includes('cities.csv') && c.querySelector('button'))", 10s));
    const std::size_t n0 = fake::bodies_size();
    send(b, "What is in the file?");
    CHECK(b.wait_text(kReply, 20s));
    CHECK(wait_idle(b));
    const auto bodies = ollama_chats(n0, "What is in the file?");
    REQUIRE(!bodies.empty());
    const std::string prompt = S(bodies.back()["_user_text"]) + " " + S(bodies.back()["_system"]);
    if (!prompt.contains("Oslo")) note(bodies.back().dump().substr(0, 600));
    CHECK(prompt.contains("Oslo"));
    CHECK(prompt.contains("709000"));
    CHECK(wait_has(b, ".msg.user .cx-file", "cities.csv", 5s));
    // files that cannot be read are refused by the server with the reason, shown in a toast
    CHECK(set_files(b, "document.querySelector('#page-chat input[type=file]')", {dir / "x.bin"}));
    CHECK(b.wait_text("This looks like binary data, which cannot be read as text.", 10s));
    auto errors = b.errors();
    std::erase_if(errors, [](const auto& e) { return std::string(e).contains("status of 415") && std::string(e).contains("/api/attachments/extract"); });
    report(errors);
    CHECK(errors.empty());
}

// Pictures inside a document reach the model (as images for a model that sees, or as their text), and a video gives
// frames (taken in the page) plus a soundtrack clip. The fake model's vision capability decides which; both
// outcomes carry the picture's content to the backend.
TEST(ui_chat__pictures_inside_files_and_video_frames) {
    REQUIRE(site().ok);
    const fs::path more = fs::path(__FILE__).parent_path().parent_path() / "docs" / "fixtures" / "more";
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash#/chat"));
    REQUIRE(set_files(b, "document.querySelector('#page-chat input[type=file]')", {more / "dogspic.docx"}));
    CHECK(b.wait_js("[...document.querySelectorAll('.cx-file-chip')].some((c) => c.innerText.includes('dogspic.docx') && c.querySelector('button'))", 60s));
    const bool sees = b.eval("document.querySelectorAll('#page-chat .thumb img').length").int_or(0) >= 1;
    note(sees ? "the model sees: pictures go as images" : "the model cannot see: the text in the pictures goes instead");
    const std::size_t n0 = fake::bodies_size();
    send(b, "Describe the attached paper");
    CHECK(b.wait_text(kReply, 30s));
    CHECK(wait_idle(b));
    const auto bodies = ollama_chats(n0, "Describe the attached paper");
    REQUIRE(!bodies.empty());
    const std::string sent = bodies.back().dump();
    CHECK(sent.contains("Dogs Paper"));
    if (sees) CHECK(sent.contains("\"images\""));
    else CHECK(sent.contains("Dogs are loyal companions."));   // the text recognised in the picture
    // A video made in the page (canvas -> MediaRecorder), dropped on the composer: frames and a sound clip.
    const Json made = b.eval(R"((async () => {
        const c = document.createElement('canvas'); c.width = 320; c.height = 240;
        const g = c.getContext('2d');
        const stream = c.captureStream(15);
        const type = ['video/mp4', 'video/webm'].find((t) => window.MediaRecorder && MediaRecorder.isTypeSupported(t));
        if (!type) return 'no-recorder';
        const rec = new MediaRecorder(stream, { mimeType: type }); const parts = [];
        rec.ondataavailable = (e) => e.data.size && parts.push(e.data);
        const done = new Promise((r) => { rec.onstop = r; });
        rec.start(200);
        for (let i = 0; i < 20; i++) { g.fillStyle = '#fff'; g.fillRect(0, 0, 320, 240); g.fillStyle = '#000'; g.font = '28px sans-serif'; g.fillText('FRAME ' + i, 40, 120); await new Promise((r) => setTimeout(r, 100)); }
        rec.stop(); await done;
        const file = new File(parts, type === 'video/mp4' ? 'clip.mp4' : 'clip.webm', { type });
        const dt = new DataTransfer(); dt.items.add(file);
        document.querySelector('#page-chat textarea').dispatchEvent(new DragEvent('drop', { dataTransfer: dt, bubbles: true, cancelable: true }));
        return file.size > 0 ? 'ok' : 'empty';
    })())", 60s);
    if (S(made) == "no-recorder") {
        note("this browser cannot record a video: the video path is not exercised");
    } else {
        CHECK_EQ(S(made), "ok");
        const bool chip = b.wait_js("[...document.querySelectorAll('.cx-file-chip')].some((c) => /clip\\.(mp4|webm)/.test(c.innerText) && c.querySelector('button'))", 60s);
        if (!chip) note(S(b.eval("[...document.querySelectorAll('.toast, .cx-file-chip, .ai-chip')].map((e) => e.className + ': ' + e.innerText).join(' | ')")));
        CHECK(chip);
        const std::size_t n1 = fake::bodies_size();
        send(b, "What is in the video?");
        CHECK(b.wait_text(kReply, 30s));
        CHECK(wait_idle(b));
        const auto vb = ollama_chats(n1, "What is in the video?");
        REQUIRE(!vb.empty());
        const std::string vsent = vb.back().dump();
        CHECK(vsent.contains("Video clip."));
        if (sees) CHECK(vsent.contains("\"images\""));
        else CHECK(vsent.contains("FRAME"));   // the text recognised in the frames
    }
    auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_chat__code_preview_button_and_share_html) {
    REQUIRE(site().ok);
    const Json body = Json::object({{"title", "Code chat"}, {"model", kFake}, {"messages", Json(Json::Array{
        Json::object({{"role", "user"}, {"content", "make a page"}}),
        Json::object({{"role", "assistant"}, {"content", "Here:\n\n```html\n<p>Hi there</p>\n```\n"}})})}});
    CHECK(http(port(), "PUT", "/api/chats/ui-code", body.dump(), "Content-Type: application/json\r\n").status == 200);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash#/chat/ui-code"));
    const fs::path dl = scratch_root() / "chatui-downloads";
    downloads_to(b, dl);
    CHECK(b.wait_visible(".cx-preview-btn", 10s));
    CHECK(b.click("button[title='Export this task']"));
    CHECK(menu_item(b, "Share as HTML"));
    const fs::path file = wait_download(dl);
    REQUIRE(!file.empty());
    const std::string html = slurp(file);
    CHECK(std::regex_search(html, std::regex("<html|<!doctype", std::regex::icase)));
    CHECK(html.contains("make a page"));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_chat__media_controls_voice_read_aloud_and_image) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash#/chat"));
    CHECK(b.wait_visible(".cx-mic button", 10s));   // voice input (an STT model is set)
    send(b, "hello for media");
    CHECK(b.wait_text(kReply, 20s));
    CHECK(wait_idle(b));
    // "Read aloud" is not checked: text-to-speech was removed with MLX speech (no media_tts_model in the C++ server).
    CHECK(b.fill("#composer-input", "/image a red square"));
    b.press("Escape");
    b.press("Enter");
    CHECK(b.wait_visible(".msg.assistant .cx-picture img", 20s));
    b.wait_ms(500);
    const Json chat = current_chat("hello for media");
    REQUIRE(chat.is_object());
    const auto& msgs = chat["messages"].items();
    REQUIRE(!msgs.empty());
    const Json& last = msgs.back();
    CHECK_EQ(S(last["role"]), std::string("assistant"));
    CHECK(S(last["pictures"][0]["url"]).starts_with("/"));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

namespace {
void no_console_errors(int width, int height) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash#/chat", width, height));
    b.wait_ms(800);
    CHECK(b.click("#composer-more"));
    b.wait_ms(200);
    if (width > 600) {
        b.press("Escape");
        CHECK(b.click("#composer-adv"));
    } else {   // on a phone Advanced lives in the + menu
        CHECK(menu_item(b, "Advanced options"));
    }
    CHECK(b.wait_visible(".cx-adv", 5s));
    b.wait_ms(200);
    b.press("Escape");
    send(b, "hello at this width");
    CHECK(b.wait_text(kReply, 20s));
    CHECK(wait_idle(b));
    (void)b.screenshot(scratch_root() / std::format("chatui-{}.png", width));
    CHECK(b.fill("#composer-input", "/branches"));
    b.press("Enter");
    b.wait_ms(300);
    b.press("Escape");
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}
}   // namespace

TEST(ui_chat__no_console_errors_1440) { no_console_errors(1440, 900); }
TEST(ui_chat__no_console_errors_390) { no_console_errors(390, 844); }

#endif   // UI_HAVE_KIT
