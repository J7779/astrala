// Security behaviour of feat_imagegen. Each test fails when the check it names is removed:
// G2 (<lora:...> refused / stripped), safe weights only, G8 (input picture size from the header), G4 (time limit and
// cancel stop the whole process group; admin list / cancel), G5 (daily quota survives deleting), X8 (storage cap),
// X4 (usage charged to the caller's principal), G10 (sandbox: no writes outside the job folder, no network; children
// recorded), G11 (engine lines for admins only), output containment (links, non-images), ownership on every route.
#if !ASTRALA_WINDOWS
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#endif
#include "http/tsock.hpp"

#include <atomic>
#include <ctime>
#include <print>

#include "http/testenv.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/platform/paths.hpp"
#include "common.hpp"
#include "engine.hpp"
#include "families.hpp"
#include "igsupport.hpp"
#include "requests.hpp"
#include "service.hpp"

namespace {
using namespace igt;

std::string png_header(std::uint32_t w, std::uint32_t h) {   // enough for the bounded header probe
    std::string s = "\x89PNG\r\n\x1a\n";
    s += std::string("\0\0\0\x0dIHDR", 8);
    for (std::uint32_t v : {w, h})
        for (int i = 3; i >= 0; --i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
    s += std::string("\x08\x02\0\0\0", 5) + std::string(4, '\0') + std::string("\0\0\0\x01IDAT\0\0\0\0\0", 13) +
         std::string("\0\0\0\0IEND\xae\x42\x60\x82", 12);
    return s;
}

Json sd1_model(const std::string& path) {
    return Json::object({{"id", Json("local::x")}, {"family", Json("sd1")}, {"path", Json(path)}, {"ready", Json(true)},
                         {"defaults", IG::defaults_for(*IG::image_family_for("sd1"), false)}, {"edit", Json(true)}});
}

std::string submit(Harness& h, std::string_view who, std::string_view prompt, std::string_view extra = {}) {
    const auto r = h.post(who, "/api/imagegen/jobs", std::format(R"({{"prompt": "{}"{}}})", prompt, extra));
    return r.status == 200 ? r.json()["id"].str() : std::format("!{} {}", r.status, r.body);
}

bool pid_gone(pid_t pid) {
    for (int i = 0; i < 200; ++i) {
        if (test_kill0(pid) != 0) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

struct CountingRecorder final : astrala::feat_audio3d::UsageRecorder {
    std::mutex mu;
    std::vector<std::tuple<std::string, std::string, Json>> calls;
    void record(const app::Principal& p, std::string_view model, const Json& stats, std::int64_t) noexcept override {
        std::lock_guard lock(mu);
        calls.emplace_back(p.id + "/" + (p.via == app::Via::api_key ? "key" : "session"), std::string(model), stats);
    }
};
}   // namespace

TEST(g2_lora_tags_are_refused_in_requests_and_stripped_from_argv) {
    auto bad = IG::parse_image_request(Json::object({{"prompt", Json("a cat < LORA :evil:1>")}}));
    REQUIRE(!bad.has_value());
    CHECK_EQ(bad.error().message, std::string("Prompts cannot contain <lora:...> tags."));
    CHECK(!IG::parse_video_request(Json::object({{"prompt", Json("x")}, {"negative_prompt", Json("<lora:z:1>")}})).has_value());
    // a request that got past parsing (e.g. an older job) still never carries a user tag to the engine
    const std::string w = scratch() + "/g2/m.safetensors";
    write_file(w, "w");
    IG::ImageRequest req;
    req.prompt = "cat <lora:../../etc/x:1>";
    req.negative = "<lora:y:1> blur";
    req.cfg = 7.0;
    auto a = IG::image_args("/x/sd-cli", sd1_model(w), req, "/t/o.png", 1, "", "");
    REQUIRE(a.has_value());
    for (const auto& s : *a) CHECK(s.find("<lora") == std::string::npos);
    // only the app's own installed LoRA (allow-list: found by the family's patterns) gets a tag
    Json m = sd1_model(w);
    m.set("lora", Json(scratch() + "/g2/sdxl_lightning_4step_lora.safetensors"));
    write_file(m["lora"].str(), "w");
    auto b = IG::image_args("/x/sd-cli", m, req, "/t/o.png", 1, "", "");
    REQUIRE(b.has_value());
    int tags = 0;
    for (const auto& s : *b) tags += s.find("<lora:sdxl_lightning_4step_lora:1>") != std::string::npos ? 1 : 0;
    CHECK_EQ(tags, 1);
}

TEST(weights_must_be_safetensors_or_gguf_without_pickle) {
    const std::string dir = scratch() + "/safe";
    write_file(dir + "/m.ckpt", "w");
    write_file(dir + "/p.safetensors", std::string("\x80\x04\x95", 3) + std::string(64, 'x') + ".");   // pickle content
    write_file(dir + "/ok.safetensors", "w");
    IG::ImageRequest req;
    req.prompt = "x";
    for (const char* f : {"/m.ckpt", "/p.safetensors"}) {
        auto a = IG::image_args("/x/sd-cli", sd1_model(dir + f), req, "/t/o.png", 1, "", "");
        CHECK(!a.has_value());
        if (!a) CHECK_EQ(a.error().status, 422);
    }
    Json m = sd1_model(dir + "/ok.safetensors");
    m.set("parts", Json::object({{"vae", Json(dir + "/m.ckpt")}}));   // a companion file is checked too
    CHECK(!IG::image_args("/x/sd-cli", m, req, "/t/o.png", 1, "", "").has_value());
    Json v = Json::object({{"path", Json(dir + "/ok.safetensors")}, {"vae", Json(dir + "/ok.safetensors")}, {"t5", Json(dir + "/m.ckpt")},
                           {"family", Json("wan-2.1-t2v-1.3b")}});
    CHECK(!IG::video_args("/x/sd-cli", v, IG::VideoRequest{}, Json::object(), "/t/c.webm", 1, "").has_value());
}

TEST(g8_input_pictures_are_capped_from_the_header) {
    auto big = IG::parse_image_request(Json::object({{"prompt", Json("x")}}), png_header(4097, 16));
    REQUIRE(!big.has_value());
    CHECK_EQ(big.error().status, 400);
    CHECK(IG::parse_image_request(Json::object({{"prompt", Json("x")}}), png_header(4096, 4096)).has_value());
    CHECK(!IG::parse_video_request(Json::object({{"prompt", Json("x")}}), png_header(16, 5000)).has_value());
    auto junk = IG::parse_image_request(Json::object({{"prompt", Json("x")}}), std::string("GIF89a....."));
    CHECK(!junk.has_value());
}

TEST(generate_end_to_end_with_the_fake_engine_and_gallery) {
    Harness h("e2e");
    const std::string jid = submit(h, "alice", "a cat", R"(, "n": 2, "seed": 5)");
    REQUIRE(jid[0] != '!');
    const Json j = wait_job(h, "alice", "/api/imagegen/jobs/" + jid);
    CHECK_EQ(j["status"].str(), std::string("done"));
    CHECK_EQ(j["images"].items().size(), std::size_t{2});
    CHECK(!j.contains("error_detail"));
    const Json list = h.get("alice", "/api/imagegen/images").json();
    CHECK_EQ(list["total"].int_or(0), 2);
    const Json img = list["images"].items().front();
    CHECK(img["url"].str().starts_with("/api/media/files/"));
    CHECK_EQ(img["width"].int_or(0), 64);   // probed from the stored PNG, not the request
    auto hit = IG::find_file(h.data(), "alice", img["file_id"].str());
    REQUIRE(hit.has_value());
    CHECK_EQ(hit->second, std::string("image/png"));
    // the job folder is gone and the child is no longer recorded
    std::error_code ec;
    int left = 0;
    for (auto it = stdfs::directory_iterator(stdfs::path(h.data()) / "runtime" / "sdcpp", ec); !ec && it != stdfs::directory_iterator();
         it.increment(ec))
        ++left;
    CHECK_EQ(left, 0);
    CHECK(stdfs::is_empty(stdfs::path(h.data()) / "runtime" / "gen", ec) || !stdfs::exists(stdfs::path(h.data()) / "runtime" / "gen"));
}

TEST(ownership_two_accounts_every_route) {
    Harness h("own", [] {
        Json lib = sd1_library();
        for (const auto& [k, v] : wan_library().members()) lib.set(k, v);
        return lib;
    }());
    const std::string jid = submit(h, "alice", "a cat");
    REQUIRE(jid[0] != '!');
    CHECK_EQ(wait_job(h, "alice", "/api/imagegen/jobs/" + jid)["status"].str(), std::string("done"));
    const std::string iid = h.get("alice", "/api/imagegen/images").json()["images"].items().front()["id"].str();
    const auto vr = h.post("alice", "/api/videogen/jobs", R"({"prompt": "a boat", "frames": 9, "steps": 2})");
    REQUIRE(vr.status == 200);
    const std::string vjid = vr.json()["id"].str();
    CHECK_EQ(wait_job(h, "alice", "/api/videogen/jobs/" + vjid)["status"].str(), std::string("done"));
    const Json vids = h.get("alice", "/api/videogen/videos").json();
    REQUIRE(vids["videos"].items().size() == 1);
    const std::string vid = vids["videos"].items().front()["id"].str();
    CHECK(vids["videos"].items().front()["poster"].is_string());
    struct Case {
        std::string method, url, body;
    };
    const std::vector<Case> cases = {
        {"GET", "/api/imagegen/jobs/" + jid, ""},           {"GET", "/api/imagegen/jobs/" + jid + "/preview", ""},
        {"POST", "/api/imagegen/jobs/" + jid + "/cancel", "{}"}, {"GET", "/api/imagegen/images/" + iid, ""},
        {"DELETE", "/api/imagegen/images/" + iid, ""},      {"GET", "/api/videogen/jobs/" + vjid, ""},
        {"POST", "/api/videogen/jobs/" + vjid + "/cancel", "{}"}, {"GET", "/api/videogen/videos/" + vid, ""},
        {"DELETE", "/api/videogen/videos/" + vid, ""},
        {"POST", "/api/imagegen/jobs", std::format(R"({{"prompt": "x", "source_image": "{}"}})", iid)},
        {"POST", "/api/videogen/jobs", std::format(R"({{"prompt": "x", "source_image": "{}"}})", iid)},
    };
    for (const auto& c : cases) {
        const auto r = c.method == "GET" ? h.get("bob", c.url) : c.method == "DELETE" ? h.del("bob", c.url) : h.post("bob", c.url, c.body);
        CHECK_EQ(r.status, 404);
        if (r.status != 404) std::println("  route {} {} answered {}", c.method, c.url, r.status);
    }
    CHECK_EQ(h.get("bob", "/api/imagegen/images").json()["total"].int_or(-1), 0);
    CHECK(h.get("bob", "/api/imagegen/jobs").json()["jobs"].items().empty());
    CHECK(h.get("bob", "/api/videogen/jobs").json()["jobs"].items().empty());
    // ids are validated before any path is built
    CHECK_EQ(h.post("alice", "/api/videogen/jobs", R"({"prompt": "x", "source_image": "../../etc"})").status, 400);
    CHECK(!IG::find_file(h.data(), "alice", "../../../etc/hosts").has_value());
    // the owner still sees everything
    CHECK_EQ(h.get("alice", "/api/imagegen/images/" + iid).status, 200);
    CHECK_EQ(h.del("alice", "/api/videogen/videos/" + vid).status, 200);
}

TEST(g4_cancel_and_time_limit_stop_the_process_group) {
    // the time limit, through the engine runner directly: the grandchild dies with the child
    Harness h("g4");
    auto work = IG::make_work_dir(h.data(), "t-");
    REQUIRE(work.has_value());
    IG::EngineRun run;
    run.argv = {ASTRALA_IG_FAKE_SDCLI, "-p", "grandchild", "-o", work->path.string() + "/out_%02d.png"};
    run.limit_seconds = 1.0;
    std::atomic<pid_t> grand{0};
    run.on_line = [&](std::string_view line) {
        if (line.starts_with("grandchild ")) grand = static_cast<pid_t>(std::atoi(std::string(line.substr(11)).c_str()));
    };
    auto out = IG::run_engine(h.svc(), *work, run, {});
    REQUIRE(out.has_value());
    CHECK(out->timed_out);
    REQUIRE(grand.load() > 0);
    CHECK(pid_gone(grand.load()));
    // cancel through the route
    const std::string jid = submit(h, "alice", "hang");
    REQUIRE(jid[0] != '!');
    pid_t pid = 0;
    for (int i = 0; i < 200 && pid == 0; ++i) {
        if (auto j = h.state()->image->get("alice", jid)) pid = j->pid;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(pid > 0);
    CHECK_EQ(h.post("alice", "/api/imagegen/jobs/" + jid + "/cancel", "{}").status, 200);
    CHECK_EQ(wait_job(h, "alice", "/api/imagegen/jobs/" + jid)["status"].str(), std::string("cancelled"));
    CHECK(pid_gone(pid));
    // a per-kind limit from the settings ends a job with the Python text
    h.set_setting("generation_max_seconds_image", Json(1));
    const std::string slow = submit(h, "alice", "hang");
    const Json j = wait_job(h, "alice", "/api/imagegen/jobs/" + slow);
    CHECK_EQ(j["status"].str(), std::string("error"));
    CHECK_EQ(j["error"].str(), IG::timeout_message(1));
}

TEST(g4_admin_lists_and_cancels_every_account_job) {
    Harness h("admin");
    const std::string jid = submit(h, "alice", "hang secret prompt");
    REQUIRE(jid[0] != '!');
    CHECK_EQ(h.get("bob", "/api/admin/generation/jobs").status, 403);
    const auto list = h.get("admin", "/api/admin/generation/jobs");
    REQUIRE(list.status == 200);
    CHECK(list.body.find("secret prompt") == std::string::npos);   // never the prompt
    bool found = false;
    for (const Json& r : list.json()["jobs"].items()) found = found || (r["id"].str() == jid && r["user"].str() == "alice" && r["kind"].str() == "image");
    CHECK(found);
    CHECK_EQ(h.post("bob", "/api/admin/generation/jobs/image/" + jid + "/cancel", "{}").status, 403);
    CHECK_EQ(h.post("admin", "/api/admin/generation/jobs/image/" + jid + "/cancel", "{}").status, 200);
    CHECK_EQ(wait_job(h, "alice", "/api/imagegen/jobs/" + jid)["status"].str(), std::string("cancelled"));
    CHECK_EQ(h.post("admin", "/api/admin/generation/jobs/image/" + jid + "/cancel", "{}").status, 409);
    CHECK_EQ(h.post("admin", "/api/admin/generation/jobs/image/nope/cancel", "{}").status, 404);
    CHECK_EQ(h.post("admin", "/api/admin/generation/jobs/3d/nope/cancel", "{}").status, 404);
}

TEST(g5_daily_quota_survives_deleting_images) {
    Harness h("quota");
    h.set_setting("imagegen_daily_images", Json(1));
    const std::string jid = submit(h, "alice", "a cat");
    REQUIRE(jid[0] != '!');
    CHECK_EQ(wait_job(h, "alice", "/api/imagegen/jobs/" + jid)["status"].str(), std::string("done"));
    for (const Json& img : h.get("alice", "/api/imagegen/images").json()["images"].items())
        CHECK_EQ(h.del("alice", "/api/imagegen/images/" + img["id"].str()).status, 200);
    (void)h.svc().db().execute("DELETE FROM imagegen_images WHERE user_id=?", {astrala::db::Value(std::string("alice"))});
    const auto again = h.post("alice", "/api/imagegen/jobs", R"({"prompt": "another"})");
    CHECK_EQ(again.status, 429);
    CHECK(again.body.find("daily image quota (1)") != std::string::npos);
    CHECK_EQ(h.post("bob", "/api/imagegen/jobs", R"({"prompt": "mine"})").status, 200);
    // videos: counted from videogen_usage, which deleting a video does not touch
    Harness v("vquota", wan_library());
    v.set_setting("videogen_daily_videos", Json(1));
    const auto first = v.post("alice", "/api/videogen/jobs", R"({"prompt": "a boat", "frames": 9, "steps": 1})");
    REQUIRE(first.status == 200);
    CHECK_EQ(wait_job(v, "alice", "/api/videogen/jobs/" + first.json()["id"].str())["status"].str(), std::string("done"));
    for (const Json& x : v.get("alice", "/api/videogen/videos").json()["videos"].items()) (void)v.del("alice", "/api/videogen/videos/" + x["id"].str());
    CHECK_EQ(v.post("alice", "/api/videogen/jobs", R"({"prompt": "a boat"})").status, 429);
}

TEST(x8_storage_cap_and_x4_usage_charged_to_the_caller) {
    Harness h("cap");
    h.set_setting("media_storage_mb", Json(1));
    write_file(stdfs::path(h.data()) / "media" / "alice" / "big0123456789abcdef.png", std::string(1100 * 1024, 'x'));
    const auto r = h.post("alice", "/api/imagegen/jobs", R"({"prompt": "x"})");
    CHECK_EQ(r.status, 507);
    CHECK_EQ(h.post("bob", "/api/imagegen/jobs", R"({"prompt": "x"})").status, 200);
    // X4: the ImageMaker / v1 path charges the principal it was given (a personal key's caller)
    auto rec = std::make_shared<CountingRecorder>();
    REQUIRE(h.svc().provide<astrala::feat_audio3d::UsageRecorder>(rec).has_value());
    auto maker = h.svc().find<astrala::feat_audio3d::ImageMaker>();
    REQUIRE(maker != nullptr);
    app::Principal key = person("carol");
    key.via = app::Via::api_key;
    auto img = maker->generate(key, "a key picture", "", 3, {});
    REQUIRE(img.has_value());
    CHECK(maker->image_row("carol", (*img)["id"].str()).has_value());
    CHECK(!maker->image_row("alice", (*img)["id"].str()).has_value());
    std::lock_guard lock(rec->mu);
    bool charged = false;
    for (const auto& [who, model, stats] : rec->calls) charged = charged || (who == "carol/key" && stats["output_tokens"].int_or(0) == 1000);
    CHECK(charged);
}

TEST(g11_engine_lines_reach_admins_only) {
    Harness h("g11");
    const std::string jid = submit(h, "alice", "crash");
    const auto r = h.get("alice", "/api/imagegen/jobs/" + jid);
    const Json j = wait_job(h, "alice", "/api/imagegen/jobs/" + jid);
    CHECK_EQ(j["status"].str(), std::string("error"));
    CHECK(j["error"].str().find("ran out of memory") != std::string::npos);
    const std::string user_view = h.get("alice", "/api/imagegen/jobs/" + jid).body;
    CHECK(user_view.find("/Users/someone") == std::string::npos);
    CHECK(user_view.find("error_detail") == std::string::npos);
    const std::string admin_view = h.get("admin", "/api/admin/generation/jobs").body;
    CHECK(admin_view.find("secret/model.gguf") != std::string::npos);
    (void)r;
}

TEST(g10_sandbox_blocks_writes_outside_and_network) {
    Harness h("g10");
    const int srv = tsock::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(srv >= 0);
    int one = 1;
#if ASTRALA_WINDOWS
    (void)tsock::setsockopt(srv, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);
#else
    (void)tsock::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_port = htons(19461);
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool listening = tsock::bind(srv, reinterpret_cast<const sockaddr*>(&at), sizeof at) == 0 && tsock::listen(srv, 4) == 0;   // NOLINT
    auto work = IG::make_work_dir(h.data(), "t-");
    REQUIRE(work.has_value());
    const std::string outside = scratch() + "/g10-outside";
    (void)astrala::fs::create_directories(outside, 0700);
    IG::EngineRun run;
    run.argv = {ASTRALA_IG_FAKE_SDCLI, "-p", "escape network", "-o", work->path.string() + "/out_%02d.png"};
    std::vector<std::string> lines;
    run.on_line = [&](std::string_view l) { lines.emplace_back(l); };
    {
        std::error_code gone;   // a probe left by an earlier run (or a mutant) must not decide this one
        stdfs::remove("/tmp/astrala-wp21-escape", gone);
    }
    ::setenv("ESCAPE_DIR", outside.c_str(), 1);   // not passed: the engine environment is minimal
    auto out = IG::run_engine(h.svc(), *work, run, {});
    ::unsetenv("ESCAPE_DIR");
    REQUIRE(out.has_value());
    auto said = [&](std::string_view s) { return std::ranges::find(lines, std::string(s)) != lines.end(); };
    CHECK(said("escape-up refused"));
#if ASTRALA_MACOS
    CHECK(said("escape-tmp refused"));
#else
    // Linux (bubblewrap): /tmp is a fresh empty tmpfs of the sandbox, so the write may succeed there; what matters is
    // that the real /tmp is untouched (checked below).
    CHECK(said("escape-tmp refused") || said("escape-tmp wrote"));
#endif
    CHECK(!said("escape-dir wrote"));
    CHECK(said("network refused"));
    CHECK(!stdfs::exists(outside + "/escape"));
    CHECK(!stdfs::exists("/tmp/astrala-wp21-escape"));
    if (listening) {
#if ASTRALA_WINDOWS
        (void)tsock::set_nonblocking(srv);
#else
        (void)::fcntl(srv, F_SETFL, O_NONBLOCK);
#endif
        CHECK(tsock::accept(srv, nullptr, nullptr) < 0);
    }
    tsock::close(srv);
    // the profile itself: no network, writes only below the job folder
    const std::string prof = IG::sdcpp_sandbox_profile(work->path);
    CHECK(prof.find("(deny network*)") != std::string::npos);
    CHECK(prof.find("(deny file-write*)") != std::string::npos);
}

TEST(outputs_only_regular_images_from_the_job_folder) {
    Harness h("outputs");
    const std::string a = submit(h, "alice", "symlink");
    const Json ja = wait_job(h, "alice", "/api/imagegen/jobs/" + a);
    CHECK_EQ(ja["status"].str(), std::string("error"));
    CHECK_EQ(ja["error"].str(), std::string("The image engine finished but wrote no image."));
    const std::string b = submit(h, "alice", "garbage");
    const Json jb = wait_job(h, "alice", "/api/imagegen/jobs/" + b);
    CHECK_EQ(jb["status"].str(), std::string("error"));
    CHECK(jb["error"].str().find("not a PNG, JPEG or WebP") != std::string::npos);
    CHECK_EQ(h.get("alice", "/api/imagegen/images").json()["total"].int_or(-1), 0);
    // a folder swapped after the run is refused
    auto work = IG::make_work_dir(h.data(), "t-");
    REQUIRE(work.has_value());
    const stdfs::path moved = work->path.string() + "-old";
    write_file(work->path / "out_00.png", png_header(8, 8));
    CHECK(IG::collect_outputs(*work, "out_", ".png").has_value());     // control: the real folder is read
    stdfs::rename(work->path, moved);
    (void)astrala::fs::create_directories(work->path, 0700);
    write_file(work->path / "out_00.png", png_header(8, 8));           // same name, same content, another folder
    CHECK(!IG::collect_outputs(*work, "out_", ".png").has_value());
    std::error_code ec;
    stdfs::remove_all(moved, ec);
}

TEST(flooding_output_is_bounded_and_the_job_completes) {
    Harness h("flood");
    const std::string jid = submit(h, "alice", "flood");
    CHECK_EQ(wait_job(h, "alice", "/api/imagegen/jobs/" + jid, 30000)["status"].str(), std::string("done"));
}

TEST(python_written_rows_are_served_and_cpp_rows_have_pythons_columns) {
    Harness h("compat");
    write_file(stdfs::path(h.data()) / "media" / "alice" / "PyFileId0123456789.png", std::string("\x89PNG\r\n\x1a\n", 8) + "x");
    // created = now: a row older than the retention window could be purged by maintenance mid-test
    const double created = static_cast<double>(std::time(nullptr)) + 0.5;
    REQUIRE(h.svc().db().execute("INSERT INTO imagegen_images (id, user_id, file_id, created, prompt, negative, model, kind, width, "
                                 "height, steps, cfg, seed, seconds, bytes, source_id) VALUES "
                                 "('pyimg01', 'alice', 'PyFileId0123456789', ?, 'old', NULL, 'local::a:b', 'generate', "
                                 "512, 512, 20, 7.0, 42, 3.25, 9, NULL)", {astrala::db::Value(created)}).has_value());
    const Json img = h.get("alice", "/api/imagegen/images/pyimg01").json();
    CHECK_EQ(img["url"].str(), std::string("/api/media/files/PyFileId0123456789"));
    CHECK_EQ(img["seed"].int_or(0), 42);
    CHECK_EQ(h.del("alice", "/api/imagegen/images/pyimg01").status, 200);
    CHECK(!IG::find_file(h.data(), "alice", "PyFileId0123456789").has_value());
    auto cols = h.svc().db().query("PRAGMA table_info(videogen_videos)");
    REQUIRE(cols.has_value());
    bool audio = false, audio_id = false;
    for (const auto& r : *cols) {
        auto j = astrala::db::to_json(r, astrala::db::BlobPolicy::null);
        if (j && (*j)["name"].str() == "audio") audio = true;
        if (j && (*j)["name"].str() == "audio_id") audio_id = true;
    }
    CHECK(audio && audio_id);
}

// Lead decision (bundled only): the Create page never downloads, clones or builds the engine.
TEST(engine_setup_follows_the_update_policy_first) {
    // server mode without [updates] allow: Python's 403 and text before anything else (sup7)
    Harness s("enginepol");
    CHECK_EQ(s.post("bob", "/api/imagegen/setup", R"({"what":"engine"})").status, 403);
    const auto r = s.post("admin", "/api/imagegen/setup", R"({"what":"engine"})");
    CHECK_EQ(r.status, 403);
    CHECK(r.body.find("[updates] allow = true") != std::string::npos);
    const Json st = Json::parse(s.get("admin", "/api/imagegen/status").body).value_or(Json());
    CHECK(!st["can_install_engine"].truthy());
    CHECK(st["engine_install_note"].str().find("updating and restarting are off") != std::string::npos);
    CHECK(!Json::parse(s.get("bob", "/api/imagegen/status").body).value_or(Json()).contains("can_install_engine"));
    auto S = s.state();
    std::lock_guard lock(S->setup_mu);
    CHECK(S->setup["state"].str() != std::string("running"));
}

TEST(engine_is_bundled_only_and_setup_starts_nothing) {
    Harness h("admin", sd1_library(), Json::object(), "local");   // the update policy allows: the bundled-only answer
    const stdfs::path engines = astrala::platform::data_dir() / "engines";   // under the scratch ASTRALA_DATA
    std::error_code ec;
    stdfs::create_directories(engines, ec);
    auto count = [&] {
        std::size_t n = 0;
        for (auto it = stdfs::recursive_directory_iterator(engines, ec); !ec && it != stdfs::recursive_directory_iterator(); it.increment(ec)) ++n;
        return n;
    };
    const std::size_t before = count();
    const std::string engines_dir = std::getenv("ASTRALA_ENGINES_DIR") ? std::getenv("ASTRALA_ENGINES_DIR") : "";
    ::setenv("ASTRALA_ENGINES_DIR", (engines / "none").string().c_str(), 1);   // set and empty: the only place, so no engine
    const bool dev_engine = astrala::platform::engine_command("sd-cli").has_value();
    CHECK(!dev_engine);   // never a real engine from the build folder or engines/build/bin
    const auto r = h.post("admin", "/api/imagegen/setup", R"({"what":"engine"})");
    CHECK_EQ(r.status, 200);
    const Json j = Json::parse(r.body).value_or(Json());
    if (!dev_engine) {
        CHECK_EQ(j["setup"]["state"].str(), std::string("error"));
        CHECK(j["setup"]["detail"].str().find("ships with Astrala") != std::string::npos);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    {
        auto S = h.state();
        std::lock_guard lock(S->setup_mu);
        CHECK(S->setup["state"].str() != std::string("running"));   // nothing started in the background
        if (!dev_engine) CHECK_EQ(S->setup["state"].str(), std::string("error"));
    }
    CHECK_EQ(count(), before);                                            // nothing written under engines/
    const Json st = Json::parse(h.get("admin", "/api/imagegen/status").body).value_or(Json());
    CHECK(!st["can_install_engine"].truthy());
    CHECK_EQ(st["engine"]["installed"].truthy(), dev_engine);
    CHECK(st["engine_install_note"].str().find("ships with Astrala") != std::string::npos);
    ::setenv("ASTRALA_ENGINES_DIR", engines_dir.c_str(), 1);
    const Json ok = Json::parse(h.post("admin", "/api/imagegen/setup", R"({"what":"engine"})").body).value_or(Json());
    CHECK_EQ(ok["setup"]["state"].str(), std::string("done"));
}

// Item 31: a background run (Via::run) is its account: same daily quota, storage cap and per-account files, never more.
TEST(via_run_is_treated_as_its_account) {
    Harness h("viarun");
    h.set_setting("imagegen_daily_images", Json(1));
    auto maker = h.svc().find<astrala::feat_audio3d::ImageMaker>();
    REQUIRE(maker != nullptr);
    app::Principal run = person("alice");
    run.via = app::Via::run;
    auto img = maker->generate(run, "a run picture", "", 3, {});
    REQUIRE(img.has_value());
    CHECK(maker->image_row("alice", (*img)["id"].str()).has_value());   // stored in the account's own files
    CHECK(!maker->image_row("bob", (*img)["id"].str()).has_value());
    auto again = maker->generate(run, "another", "", 4, {});            // the account's quota is spent
    REQUIRE(!again.has_value());
    CHECK_EQ(again.error().status, 429);
    CHECK_EQ(h.post("alice", "/api/imagegen/jobs", R"({"prompt": "x"})").status, 429);   // and the session sees the same count
    Harness c("viaruncap");
    c.set_setting("media_storage_mb", Json(1));
    write_file(stdfs::path(c.data()) / "media" / "alice" / "big0123456789abcdef.png", std::string(1100 * 1024, 'x'));
    auto m2 = c.svc().find<astrala::feat_audio3d::ImageMaker>();
    REQUIRE(m2 != nullptr);
    auto capped = m2->generate(run, "x", "", 5, {});
    REQUIRE(!capped.has_value());
    CHECK_EQ(capped.error().status, 507);
}
