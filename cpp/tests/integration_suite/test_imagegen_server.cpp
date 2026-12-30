// Port of tests/integration/test_imagegen_server.py: image generation against a real server process in server mode
// with a fake stable-diffusion.cpp binary and a fake Hugging Face cache holding the Qwen-Image 2.1 Turbo bundle (tiny
// files): jobs, progress, gallery, per-account isolation, /v1/images/generations and /v1/images/edits served by the
// local engine, admin-only setup.
//
// The fake sd-cli is this executable: started through a symlink named "sd-cli" it runs fake_sd_cli() below, the C++
// port of FAKE_CLI in tests/unit/test_imagegen.py (same output, same PNG with the command line in a tEXt chunk).
#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "i2_common.hpp"
#include "programs.hpp"

using namespace i2;

namespace {

// ------------------------------------------------------------------ the fake engine (FAKE_CLI)

std::string chunk(std::string_view type, std::string_view data) {
    std::string td = std::string(type) + std::string(data);
    std::string out;
    const auto n = static_cast<std::uint32_t>(data.size());
    out += static_cast<char>(n >> 24); out += static_cast<char>((n >> 16) & 0xff);
    out += static_cast<char>((n >> 8) & 0xff); out += static_cast<char>(n & 0xff);
    out += td;
    const auto c = static_cast<std::uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(td.data()), static_cast<uInt>(td.size())));
    out += static_cast<char>(c >> 24); out += static_cast<char>((c >> 16) & 0xff);
    out += static_cast<char>((c >> 8) & 0xff); out += static_cast<char>(c & 0xff);
    return out;
}

std::string be(std::uint32_t v) {
    return {static_cast<char>(v >> 24), static_cast<char>((v >> 16) & 0xff), static_cast<char>((v >> 8) & 0xff), static_cast<char>(v & 0xff)};
}

// Python "pattern % i" for the -o pattern (%d with optional zero flag and width).
std::string percent_d(const std::string& pat, int i) {
    std::string out;
    for (std::size_t k = 0; k < pat.size(); ++k) {
        if (pat[k] != '%') { out += pat[k]; continue; }
        if (k + 1 < pat.size() && pat[k + 1] == '%') { out += '%'; ++k; continue; }
        std::size_t p = k + 1;
        const bool zero = p < pat.size() && pat[p] == '0';
        while (p < pat.size() && std::isdigit(static_cast<unsigned char>(pat[p]))) ++p;
        const int width = p > k + 1 ? std::atoi(pat.substr(k + 1, p - k - 1).c_str()) : 0;
        if (p >= pat.size() || pat[p] != 'd') throw std::runtime_error("unsupported format");
        std::string num = std::to_string(i);
        while (static_cast<int>(num.size()) < width) num.insert(0, 1, zero ? '0' : ' ');
        out += num;
        k = p;
    }
    return out;
}

int fake_sd_cli(int argc, char** argv) {
    std::vector<std::string> a(argv + 1, argv + argc);
    auto opt = [&](std::string_view k, std::optional<std::string> d = std::nullopt) -> std::optional<std::string> {
        for (std::size_t i = 0; i < a.size(); ++i)
            if (a[i] == k) return i + 1 < a.size() ? std::optional(a[i + 1]) : std::nullopt;
        return d;
    };
    auto say = [](std::string_view s) { std::fwrite(s.data(), 1, s.size(), stdout); std::fflush(stdout); };
    if (const char* sec = std::getenv("SECRET_FOR_TEST"); sec && *sec) say("leaked env\n");
    const int steps = std::stoi(opt("--steps", "4").value());
    const std::string out = opt("-o").value();
    const int n = std::stoi(opt("-b", "1").value());
    const int w = std::stoi(opt("-W").value()), h = std::stoi(opt("-H").value());
    write_file(stdfs::path(out).parent_path() / "pid", std::to_string(getpid()));
    say("loading model from '" + opt("--diffusion-model", "None").value() + "'\n");
    say("get_learned_condition completed\n");
    say(std::format("sampling started: method=euler, steps={}\n", steps));
    say("\r  |#####   | 17/265 - 347.41MB/s\x1b[K\r  |########| 265/265 - 1.39GB/s\x1b[K\n");
    const std::string prompt = opt("-p", "").value();
    const char* fd = std::getenv("FAKE_DELAY");
    double fake_delay = 0;
    try { fake_delay = std::stod(opt("--fake-delay", "0").value()); } catch (...) { fake_delay = 0; }
    const double pause = prompt.find("hang") == std::string::npos ? (fake_delay != 0 ? fake_delay : 0.02) : 0.5;
    for (int i = 1; i <= steps; ++i) {
        say(std::format("\r  |=====>     | {}/{} - {:.2f}s/it", i, steps, fd ? std::atof(fd) : 0.01));
        sleep_s(pause);
    }
    say("\ndecode_first_stage completed\n");
    if (prompt.find("fail") != std::string::npos) {
        say("error: out of memory\n");
        return 3;
    }
    auto png = [&](int pw, int ph) {
        std::string raw;
        for (int y = 0; y < ph; ++y) {
            raw += '\0';
            for (int x = 0; x < pw; ++x) raw += "\x10\x20\x30";
        }
        uLongf zlen = compressBound(static_cast<uLong>(raw.size()));
        std::string z(zlen, '\0');
        compress2(reinterpret_cast<Bytef*>(z.data()), &zlen, reinterpret_cast<const Bytef*>(raw.data()), static_cast<uLong>(raw.size()), 6);
        z.resize(zlen);
        Json args = Json::array();
        for (const auto& s : a) args.push_back(s);
        std::string ihdr = be(static_cast<std::uint32_t>(pw)) + be(static_cast<std::uint32_t>(ph));
        ihdr += std::string("\x08\x02\x00\x00\x00", 5);
        return PNG_SIG + chunk("IHDR", ihdr) + chunk("tEXt", std::string("sdargs\0", 7) + dumps(args)) + chunk("IDAT", z) + chunk("IEND", "");
    };
    for (int i = 0; i < n; ++i) write_file(percent_d(out, i), png(w / 16, h / 16));
    return 0;
}

// ------------------------------------------------------------------ fake Hugging Face cache

const std::vector<std::pair<std::string, std::string>> BUNDLE{
    {"unsloth/Qwen-Image-2.1-Turbo-GGUF", "qwen-image-2.1-turbo-Q8_0.gguf"},
    {"Comfy-Org/Qwen-Image-2.1", "vae/qwen_image_2.1_vae_bf16.safetensors"},
    {"Qwen/Qwen3-VL-8B-Instruct-GGUF", "Qwen3VL-8B-Instruct-Q8_0.gguf"},
    {"Qwen/Qwen3-VL-8B-Instruct-GGUF", "mmproj-Qwen3VL-8B-Instruct-F16.gguf"},
    // other families (their pinned bundles, tiny fake files)
    {"leejet/Z-Image-Turbo-GGUF", "z_image_turbo-Q3_K.gguf"},
    {"unsloth/Qwen3-4B-GGUF", "Qwen3-4B-Q4_K_M.gguf"},
    {"Comfy-Org/z_image_turbo", "split_files/vae/ae.safetensors"},
    {"leejet/FLUX.2-klein-4B-GGUF", "flux-2-klein-4b-Q4_0.gguf"},
    {"Comfy-Org/flux2-klein-4B", "split_files/vae/flux2-vae.safetensors"},
    {"stabilityai/stable-diffusion-xl-base-1.0", "sd_xl_base_1.0.safetensors"},
    {"madebyollin/sdxl-vae-fp16-fix", "sdxl_vae.safetensors"},
    {"ByteDance/SDXL-Lightning", "sdxl_lightning_4step_lora.safetensors"},
    {"stable-diffusion-v1-5/stable-diffusion-v1-5", "v1-5-pruned-emaonly.safetensors"},
    {"leejet/FLUX.1-schnell-gguf", "flux1-schnell-q4_k.gguf"},           // T5-XXL / CLIP-L missing: not ready
    {"QuantStack/FLUX.1-Kontext-dev-GGUF", "flux1-kontext-dev-Q4_K_M.gguf"},
    // Qwen-Image v1: a recipe from the engine docs, not tested here
    {"QuantStack/Qwen-Image-GGUF", "Qwen_Image-Q4_K_M.gguf"},
    {"Comfy-Org/Qwen-Image_ComfyUI", "split_files/vae/qwen_image_vae.safetensors"},
    {"unsloth/Qwen2.5-VL-7B-Instruct-GGUF", "Qwen2.5-VL-7B-Instruct-Q4_K_M.gguf"}};

// A Hugging Face cache layout (blobs + snapshot symlinks + refs).
stdfs::path fake_hub(const stdfs::path& root, std::size_t skip = SIZE_MAX) {
    const std::string snapid(40, 'a');
    for (std::size_t i = 0; i < BUNDLE.size(); ++i) {
        if (i == skip) continue;
        const auto& [repo, rel] = BUNDLE[i];
        std::string dashed = repo;
        for (std::size_t p; (p = dashed.find('/')) != std::string::npos;) dashed.replace(p, 1, "--");
        const auto base = root / ("models--" + dashed);
        const auto blob = base / "blobs" / std::format("{:040d}", i);
        stdfs::create_directories(blob.parent_path());
        write_file(blob, "fake weights " + rel);
        const auto snap = base / "snapshots" / snapid;
        const auto target = snap / rel;
        stdfs::create_directories(target.parent_path());
        if (!stdfs::exists(target)) stdfs::create_symlink(stdfs::relative(blob, target.parent_path()), target);
        stdfs::create_directories(base / "refs");
        write_file(base / "refs" / "main", snapid);
    }
    return root;
}

std::string self_exe() {
    const std::string self = astrala::kit::self_executable();
    if (self.empty()) throw std::runtime_error("self_executable");
    return stdfs::canonical(self).string();
}

ServerMode& sm() {
    return fixture<ServerMode>("sm", [] {
        const auto tmp = run_dir("imagegen-tmp");
        // The engine is `astrala-engine sd-cli ...`, found by platform::engine_command("sd-cli") (ASTRALA_SDCPP_BIN is gone):
        // a regular, non-symlink executable named astrala-engine in $ASTRALA_ENGINES_DIR, the first place searched.
        const auto engines = tmp / "engines";
        stdfs::create_directories(engines);
        (void)astrala::testing::copy_program(self_exe(), engines / "astrala-engine");
        auto s = std::make_shared<ServerMode>("imagegen-iso");
        s->server.env().emplace_back("ASTRALA_ENGINES_DIR", engines.string());
        // The Hugging Face cache is now the app's own <data>/models/hub (platform::hf_hub_dir(), NOPY.md); the Python
        // test pointed HF_HUB_CACHE at its fake hub instead.
        (void)fake_hub(s->data / "models" / "hub");
        s->start();
        return s;
    });
}

Json wait_job(Api& api, const std::string& jid, double timeout = 30) {
    const double t0 = now_s();
    while (now_s() - t0 < timeout) {
        Json j = api.r("GET", "/api/imagegen/jobs/" + jid).json();
        const auto st = j["status"].str();
        if (st == "done" || st == "error" || st == "cancelled") return j;
        sleep_s(0.1);
    }
    fail("job did not finish");
}

// The fake engine writes its command line into a tEXt chunk of the PNG it returns.
std::vector<std::string> sdargs(const std::string& png) {
    std::size_t i = 8;
    while (i + 8 <= png.size()) {
        const std::size_t n = be32(png, i);
        if (png.compare(i + 4, 4, "tEXt") == 0 && png.compare(i + 8, 7, std::string("sdargs\0", 7)) == 0) {
            const Json a = J(png.substr(i + 15, n - 7));
            std::vector<std::string> v;
            for (const auto& x : a.items()) v.push_back(x.str());
            return v;
        }
        i += 12 + n;
    }
    fail("no sdargs chunk");
}

std::string after(const std::vector<std::string>& a, std::string_view k) {
    for (std::size_t i = 0; i + 1 < a.size(); ++i)
        if (a[i] == k) return a[i + 1];
    fail(std::format("ValueError: {} is not in list", k));
}

std::string id_suffix(const std::string& id) {   // m["id"].split(":", 3)[-1]
    std::size_t p = 0;
    for (int k = 0; k < 3; ++k) {
        const auto q = id.find(':', p);
        if (q == std::string::npos) break;
        p = q + 1;
    }
    return id.substr(p);
}

}   // namespace

TEST(test_status_lists_local_model) {
    auto& s = sm();
    const Json st0 = s.admin->r("GET", "/api/status").json();
    const Json feats = st0["features"].truthy() ? st0["features"] : Json::object();
    ASSERT_MSG(contains(feats["loaded"], Json("imagegen")) && !feats["errors"].contains("imagegen"), feats.dump());
    const Json st = s.user_a->r("GET", "/api/imagegen/status").json();
    REQUIRE(st["engine"]["installed"].truthy() && !st["engine"].contains("binary"));   // no server paths for non-admins
    const Json m = st["models"][0];
    REQUIRE(m["id"] == Json("local::unsloth/Qwen-Image-2.1-Turbo-GGUF:qwen-image-2.1-turbo-Q8_0.gguf"));
    REQUIRE(m["ready"].truthy() && m["turbo"].truthy() && m["edit"].truthy() && !m.contains("path") && !m.contains("llm"));
    REQUIRE(st["default"] == m["id"] && !st["can_setup"].truthy() && !st.contains("bundle"));
    const Json adm = s.admin->r("GET", "/api/imagegen/status").json();
    std::map<std::string, std::vector<bool>> by;
    for (const auto& b : adm["bundle"].items()) by[b["family"].str()].push_back(b["installed"].truthy());
    auto all = [&](const std::string& f) {
        for (bool x : by[f])
            if (!x) return false;
        return true;
    };
    REQUIRE(adm["can_setup"].truthy() && all("qwen-image-2.1") && all("z-image") && all("flux2-klein") && all("sdxl"));
    REQUIRE(all("sd1") && by["flux1-schnell"] == (std::vector<bool>{true, false, false, true}));   // model + shared ae on disk, encoders not
    std::set<std::string> fam;
    for (const auto& f : adm["families"].items()) fam.insert(f["id"].str());
    for (const char* f : {"qwen-image-2.1", "z-image", "flux1-schnell", "flux2-klein", "sdxl", "sd1"}) REQUIRE(fam.contains(f));
    const int an = s.anon->r("GET", "/api/imagegen/status").status_code;
    REQUIRE(an == 401 || an == 403);
    const Json lib = s.admin->r("GET", "/api/models").json();
    const std::string flat = py_str(lib);
    REQUIRE(flat.find("Qwen-Image-2.1-Turbo-GGUF") == std::string::npos || flat.find("'task': 'image'") != std::string::npos);   // never listed as a chat model
}

TEST(test_job_gallery_and_isolation) {
    auto& s = sm();
    auto& a = *s.user_a;
    auto& b = *s.user_b;
    auto r = a.r("POST", "/api/imagegen/jobs", J(R"({"prompt": "a lighthouse at dusk", "size": "512x512", "seed": 11, "n": 2})"));
    ASSERT_MSG(r.status_code == 200, r.text);
    const std::string jid = r.json()["id"].str();
    const Json j = wait_job(a, jid);
    ASSERT_MSG(j["status"] == Json("done"), j.dump());
    REQUIRE(j["steps"] == Json(8) && j["step"] == Json(8) && j["images"].size() == 2);
    const Json img = j["images"][0];
    REQUIRE(img["seed"] == Json(11) && img["prompt"] == Json("a lighthouse at dusk"));
    const std::string url = img["url"].str(), iid = to_text(img["id"]);
    auto got = a.r("GET", url);
    REQUIRE(got.status_code == 200 && got.text.substr(0, 4) == "\x89PNG");
    const Json gal = a.r("GET", "/api/imagegen/images?limit=1").json();
    REQUIRE(gal["total"] == Json(2) && gal["images"].size() == 1);
    // user B sees nothing of A's
    REQUIRE(b.r("GET", "/api/imagegen/jobs/" + jid).status_code == 404);
    REQUIRE(b.r("POST", "/api/imagegen/jobs/" + jid + "/cancel").status_code == 404);
    REQUIRE(b.r("GET", "/api/imagegen/images/" + iid).status_code == 404);
    REQUIRE(b.r("DELETE", "/api/imagegen/images/" + iid).status_code == 404);
    REQUIRE(b.r("GET", url).status_code == 404);
    REQUIRE(b.r("GET", "/api/imagegen/images").json()["total"] == Json(0));
    REQUIRE(b.r("POST", "/api/imagegen/jobs", obj({{"prompt", "edit"}, {"source_image", img["id"]}})).status_code == 404);
    const int nc = s.without_csrf(a)->r("POST", "/api/imagegen/jobs", J(R"({"prompt": "x"})")).status_code;
    REQUIRE(nc == 401 || nc == 403);
    // A edits own image, then deletes it
    auto e = a.r("POST", "/api/imagegen/jobs", obj({{"prompt", "make it night"}, {"source_image", img["id"]}, {"size", "512x512"}}));
    ASSERT_MSG(e.status_code == 200, e.text);
    REQUIRE(wait_job(a, e.json()["id"].str())["images"][0]["kind"] == Json("edit"));
    REQUIRE(a.r("DELETE", "/api/imagegen/images/" + iid).status_code == 200);
    REQUIRE(a.r("GET", url).status_code == 404);
}

TEST(test_cancel_and_bad_input) {
    auto& s = sm();
    auto& a = *s.user_a;
    auto r = a.r("POST", "/api/imagegen/jobs", J(R"({"prompt": "hang please", "size": "256x256"})"));
    const std::string jid = r.json()["id"].str();
    for (int i = 0; i < 100; ++i) {
        if (a.r("GET", "/api/imagegen/jobs/" + jid).json()["step"].int_or(0) >= 1) break;
        sleep_s(0.05);
    }
    REQUIRE(a.r("POST", "/api/imagegen/jobs/" + jid + "/cancel").status_code == 200);
    REQUIRE(wait_job(a, jid)["status"] == Json("cancelled"));
    for (const char* body : {R"({"prompt": ""})", R"({"prompt": "x", "size": "99999x1"})", R"({"prompt": "x", "n": 50})",
                             R"({"prompt": "x", "model": "local::nope:x"})"}) {
        const int st = a.r("POST", "/api/imagegen/jobs", J(body)).status_code;
        ASSERT_MSG(st == 400 || st == 503, body);
    }
}

TEST(test_v1_generation_and_edit_use_local_engine) {
    auto& s = sm();
    auto r = s.user_b->r("POST", "/v1/images/generations", J(R"({"prompt": "a red bicycle", "size": "512x512", "response_format": "b64_json"})"));
    ASSERT_MSG(r.status_code == 200, r.text);
    const std::string png = b64decode(r.json()["data"][0]["b64_json"].str());
    REQUIRE(png.substr(0, 4) == "\x89PNG");
    auto& h = s.user_b->http();
    auto e = h.post("/v1/images/edits", {.data = {{"prompt", "paint it blue"}, {"size", "512x512"}},
                                         .files = {{"image", "in.png", png, "image/png"}}});
    ASSERT_MSG(e.status_code == 200, e.text);
    const std::string url = e.json()["data"][0]["url"].str();
    const auto at = url.find("/api/media/files/");
    REQUIRE(at != std::string::npos && at + std::string_view("/api/media/files/").size() < url.size());
    REQUIRE(s.anon->r("POST", "/v1/images/generations", J(R"({"prompt": "x"})")).status_code == 401);
    // the b64_json result is returned and not kept; the edit (url) stays so its URL works (round 6, X8)
    REQUIRE(s.user_b->r("GET", "/api/imagegen/images").json()["total"] == Json(1));
}

TEST(test_setup_is_admin_only) {
    auto& s = sm();
    REQUIRE(s.user_a->r("POST", "/api/imagegen/setup", J(R"({"what": "models"})")).status_code == 403);
    auto r = s.admin->r("POST", "/api/imagegen/setup", J(R"({"what": "models"})"));
    REQUIRE(r.status_code == 200 && r.json()["downloads"] == J("[]"));   // the bundle is already in the (fake) cache
    REQUIRE(s.admin->r("POST", "/api/imagegen/setup", J(R"({"what": "https://evil"})")).status_code == 400);
}

TEST(test_model_picker_lists_every_family) {
    auto& s = sm();
    const Json st = s.user_a->r("GET", "/api/imagegen/status").json();
    std::map<std::string, Json> ms;
    for (const auto& m : st["models"].items()) ms[id_suffix(m["id"].str())] = m;
    std::set<std::string> ready;
    for (const auto& [k, m] : ms)
        if (m["ready"].truthy()) ready.insert(k);
    for (const char* k : {"qwen-image-2.1-turbo-Q8_0.gguf", "z_image_turbo-Q3_K.gguf", "flux-2-klein-4b-Q4_0.gguf",
                          "sd_xl_base_1.0.safetensors", "sd_xl_base_1.0.safetensors#lightning-4step", "v1-5-pruned-emaonly.safetensors"})
        ASSERT_MSG(ready.contains(k), k);
    const Json fs = ms["flux1-schnell-q4_k.gguf"];
    std::set<std::string> missing;
    for (const auto& x : fs["missing"].items()) missing.insert(x.str());
    REQUIRE(!fs["ready"].truthy() && missing == (std::set<std::string>{"CLIP-L", "T5-XXL"}));
    const Json kon = ms["flux1-kontext-dev-Q4_K_M.gguf"];
    REQUIRE(kon["family_label"] == Json("FLUX.1 Kontext") && kon["tested"] == Json(false) && kon["edit_only"].truthy());
    REQUIRE(ms["z_image_turbo-Q3_K.gguf"]["family_label"] == Json("Z-Image") && ms["z_image_turbo-Q3_K.gguf"]["tested"] == Json(true));
    const Json q1 = ms["Qwen_Image-Q4_K_M.gguf"];
    REQUIRE(q1["ready"].truthy() && q1["family"] == Json("qwen-image") && q1["tested"] == Json(false) && q1["edit_mode"] == Json("img2img"));
    for (const auto& m : st["models"].items())
        for (const char* k : {"path", "vae", "llm", "llm_vision", "parts", "lora"}) ASSERT_MSG(!m.contains(k), k);
    // a not-ready model is refused with the reason
    auto r = s.user_a->r("POST", "/api/imagegen/jobs", obj({{"prompt", "x"}, {"model", fs["id"]}}));
    REQUIRE(r.status_code == 503 || wait_job(*s.user_a, r.json()["id"].str())["status"] == Json("error"));
}

TEST(test_each_family_runs_with_its_recipe) {
    auto& s = sm();
    auto& b = *s.user_b;
    const Json st = b.r("GET", "/api/imagegen/status").json();
    std::map<std::string, std::string> mid;
    for (const auto& m : st["models"].items()) mid[id_suffix(m["id"].str())] = m["id"].str();

    auto run = [&](const Json& body) -> std::pair<Json, std::vector<std::string>> {
        auto r = b.r("POST", "/api/imagegen/jobs", body);
        ASSERT_MSG(r.status_code == 200, r.text);
        const Json j = wait_job(b, r.json()["id"].str());
        ASSERT_MSG(j["status"] == Json("done"), j.dump());
        return {j, sdargs(b.r("GET", j["images"][0]["url"].str()).text)};
    };

    auto [j, a] = run(obj({{"prompt", "a sign that says HELLO"}, {"model", mid["z_image_turbo-Q3_K.gguf"]}, {"size", "512x512"}}));
    REQUIRE(a.size() > 5);
    REQUIRE(a[0] == "--diffusion-model" && ends_with(a[1], "z_image_turbo-Q3_K.gguf") && a[2] == "--vae" && ends_with(a[3], "ae.safetensors"));
    REQUIRE(a[4] == "--llm" && ends_with(a[5], "Qwen3-4B-Q4_K_M.gguf") && after(a, "--steps") == "8");
    REQUIRE(after(a, "--scheduler") == "discrete" && j["steps"] == Json(8));
    a = run(obj({{"prompt", "a cat"}, {"model", mid["sd_xl_base_1.0.safetensors#lightning-4step"]}, {"size", "512x512"}, {"steps", 30}})).second;
    REQUIRE(a[0] == "-m" && after(a, "--steps") == "4" && after(a, "-p") == "a cat <lora:sdxl_lightning_4step_lora:1>");
    REQUIRE(ends_with(std::filesystem::path(after(a, "--lora-model-dir")).generic_string(), "snapshots/" + std::string(40, 'a')));
    auto [img, a3] = run(obj({{"prompt", "a dog"}, {"model", mid["v1-5-pruned-emaonly.safetensors"]}, {"size", "512x512"}}));
    REQUIRE(a3[0] == "-m" && after(a3, "--sampling-method") == "euler_a" && after(a3, "--cfg-scale") == "7");
    // image to image (SD 1.5: -i with --strength) and reference editing (FLUX.2 klein: -r)
    const Json src = img["images"][0]["id"];
    a = run(obj({{"prompt", "make it a painting"}, {"model", mid["v1-5-pruned-emaonly.safetensors"]}, {"size", "512x512"},
                 {"source_image", src}, {"strength", 0.35}})).second;
    REQUIRE(after(a, "--strength") == "0.35" && has(a, "-i") && !has(a, "-r"));
    a = run(obj({{"prompt", "make it night"}, {"model", mid["flux-2-klein-4b-Q4_0.gguf"]}, {"size", "512x512"}, {"source_image", src}})).second;
    REQUIRE(has(a, "-r") && !has(a, "-i") && after(a, "--scheduler") == "flux2");
    // Kontext edits only
    REQUIRE(b.r("POST", "/api/imagegen/jobs", obj({{"prompt", "x"}, {"model", mid["flux1-kontext-dev-Q4_K_M.gguf"]}})).status_code == 400);
    REQUIRE(b.r("POST", "/api/imagegen/jobs", J(R"({"prompt": "x", "strength": 5})")).status_code == 400);
}

// The Models page downloads the quant the person picked from a repo, then asks for the family's companions only: the
// pinned diffusion model (missing here) is not fetched again, the companions (all present) start nothing.
ServerMode& sm_no_main() {
    return fixture<ServerMode>("sm_no_main", [] {
        auto s = std::make_shared<ServerMode>("imagegen-nomain");
        (void)fake_hub(s->data / "models" / "hub", 0);   // everything but qwen-image-2.1-turbo-Q8_0.gguf
        s->start();
        return s;
    });
}

TEST(test_setup_companions_only) {
    auto& s = sm_no_main();
    const Json st = s.admin->r("GET", "/api/imagegen/status").json();
    bool main_missing = false;
    for (const Json& b : st["bundle"].items())
        if (b["path"] == Json("qwen-image-2.1-turbo-Q8_0.gguf")) main_missing = !b["installed"].truthy();
    REQUIRE(main_missing);
    REQUIRE(s.user_a->r("POST", "/api/imagegen/setup", J(R"({"what": "models", "family": "qwen-image-2.1", "companions_only": true})")).status_code == 403);
    auto r = s.admin->r("POST", "/api/imagegen/setup", J(R"({"what": "models", "family": "qwen-image-2.1", "companions_only": true})"));
    REQUIRE(r.status_code == 200 && r.json()["downloads"] == J("[]"));
}

TEST(test_setup_per_family) {
    auto& s = sm();
    REQUIRE(s.user_a->r("POST", "/api/imagegen/setup", J(R"({"what": "models", "family": "z-image"})")).status_code == 403);
    auto r = s.admin->r("POST", "/api/imagegen/setup", J(R"({"what": "models", "family": "z-image"})"));
    REQUIRE(r.status_code == 200 && r.json()["downloads"] == J("[]") && r.json()["family"] == Json("z-image"));
    for (const Json& bad : {Json("flux1-dev"), Json("../x"), Json(5), Json("sd3")})   // no bundle (gated or untested): nothing to download
        ASSERT_MSG(s.admin->r("POST", "/api/imagegen/setup", obj({{"what", "models"}, {"family", bad}})).status_code == 400, bad.dump());
}


// /v1/rerank through the local GGUF reranker (features/imagegen.py v1_rerank + imagegen.Reranker; finalize 2026-12-10).
// The engine is the feat_localmodels fake llama-server (--rerank: score = len(doc) / 100 + 0.5 when the query occurs in
// the document), installed as <ASTRALA_ENGINES_DIR>/astrala-engine; the reranker GGUF is a tiny file with GGUF magic.
#ifdef I2_FAKE_LLAMA
ServerMode& rerank_server() {
    return fixture<ServerMode>("rerank", [] {
        const auto tmp = run_dir("rerank-tmp");
        const auto engines = tmp / "engines";
        stdfs::create_directories(engines);
        (void)astrala::testing::copy_program(I2_FAKE_LLAMA, engines / "astrala-engine");
        auto s = std::make_shared<ServerMode>("imagegen-rerank");
        s->server.env().emplace_back("ASTRALA_ENGINES_DIR", engines.string());
        const auto snap = s->data / "models" / "hub" / "models--ggml-org--Qwen3-Reranker-0.6B-Q8_0-GGUF";
        stdfs::create_directories(snap / "snapshots" / std::string(40, 'b'));
        stdfs::create_directories(snap / "refs");
        write_file(snap / "refs" / "main", std::string(40, 'b'));
        write_file(snap / "snapshots" / std::string(40, 'b') / "qwen3-reranker-0.6b-q8_0.gguf", "GGUF" + std::string(64, '\0'));
        s->start();
        return s;
    });
}

TEST(test_v1_rerank_through_the_local_reranker) {
    auto& s = rerank_server();
    const Json docs = J(R"(["a cat sat", "dog", "x"])");
    auto r = s.user_a->r("POST", "/v1/rerank", obj({{"query", "cat"}, {"documents", docs}, {"top_n", 2}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json body = r.json();
    REQUIRE(body["object"] == Json("list"));
    REQUIRE(body["model"].str().find("Qwen3-Reranker-0.6B-Q8_0-GGUF") != std::string::npos);
    const Json res = body["results"];
    ASSERT_MSG(res.size() == 2, body.dump());
    REQUIRE(res[0]["index"] == Json(0) && res[1]["index"] == Json(1));
    REQUIRE(std::abs(res[0]["relevance_score"].double_or(0) - 0.59) < 1e-9);
    REQUIRE(std::abs(res[1]["relevance_score"].double_or(0) - 0.03) < 1e-9);
    REQUIRE(res[0]["document"]["text"] == Json("a cat sat"));
    // return_documents false: indices and scores only; {"text": ...} documents are accepted
    r = s.user_a->r("POST", "/v1/rerank", obj({{"query", "dog"}, {"documents", J(R"([{"text": "x"}, {"text": "dog"}])")},
                                              {"return_documents", false}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json res2 = r.json()["results"];
    REQUIRE(res2.size() == 2 && res2[0]["index"] == Json(1) && !res2[0].contains("document"));
    // validation and the model lookup still answer first
    REQUIRE(s.user_a->r("POST", "/v1/rerank", J(R"({"query": "x", "documents": []})")).status_code == 400);
    REQUIRE(s.user_a->r("POST", "/v1/rerank", J(R"({"query": "x", "documents": ["a"], "model": "nope"})")).status_code == 404);
    REQUIRE(s.anon->r("POST", "/v1/rerank", J(R"({"query": "x", "documents": ["a"]})")).status_code == 401);
}
#endif

int main(int argc, char** argv) {
    // Installed as <ASTRALA_ENGINES_DIR>/astrala-engine, the server runs `astrala-engine sd-cli args...` (engine1).
    if (argc > 1 && std::string_view(argv[1]) == "sd-cli") return fake_sd_cli(argc - 1, argv + 1);
    return run_main(argc, argv);
}
