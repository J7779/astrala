// Replays cpp/tests/feat_imagegen/fixtures/python.json (written by gen_fixtures.py from the Python modules):
// classification, local models, bundles, request parsing, resolved video settings, sd-cli argument vectors,
// progress parsing, engine failure texts and time-limit texts must equal Python's output.
#include <cstdio>
#include "astrala/base/json.hpp"
#include "common.hpp"
#include "families.hpp"
#include "igsupport.hpp"
#include "requests.hpp"

namespace {
using namespace igt;
using astrala::python_json_dumps;

std::string dump(const Json& j) { return python_json_dumps(j, {.sort_keys = true}); }

std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    for (std::size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + to.size())) s.replace(p, from.size(), to);
    return s;
}
Json with_root(const Json& j, const std::string& root) {
    auto r = Json::parse(replace_all(dump(j), "{ROOT}", root));
    return r ? *r : Json();
}
// The Python fixture library ({ROOT}/img|vid/models--A--B/snapshots/abc/<files>, content "w").
std::string py_root() {
    static const std::string root = [] {
        const stdfs::path r = stdfs::path(scratch()) / "pylib";
        std::error_code ec;
        stdfs::remove_all(r, ec);
        for (auto [kind, key] : {std::pair{"img", "image_library"}, std::pair{"vid", "video_library"}})
            for (const auto& [repo, files] : python()[key].members()) {
                std::string dir = "models--" + repo;
                for (std::size_t p = dir.find('/'); p != std::string::npos; p = dir.find('/')) dir.replace(p, 1, "--");
                for (const Json& f : files.items()) write_file(r / kind / dir / "snapshots" / "abc" / f.str(), "w");
            }
        return r.generic_string();   // it goes into JSON text, where a backslash is an escape
    }();
    return root;
}

Json parse_out(const IG::ImageRequest& r) {
    auto o = [](const auto& v) { return v ? Json(*v) : Json(); };
    return Json::object({{"cfg", o(r.cfg)}, {"height", Json(static_cast<long long>(r.height))}, {"model", Json(r.model)},
                         {"n", Json(static_cast<long long>(r.n))}, {"negative", Json(r.negative)}, {"prompt", Json(r.prompt)},
                         {"seed", Json(static_cast<long long>(r.seed))}, {"size_given", Json(r.size_given)},
                         {"steps", r.steps ? Json(static_cast<long long>(*r.steps)) : Json()}, {"strength", o(r.strength)},
                         {"width", Json(static_cast<long long>(r.width))}});
}
Json parse_out(const IG::VideoRequest& r) {
    auto oi = [](const std::optional<std::int64_t>& v) { return v ? Json(static_cast<long long>(*v)) : Json(); };
    auto od = [](const std::optional<double>& v) { return v ? Json(*v) : Json(); };
    return Json::object({{"cfg", od(r.cfg)}, {"flow_shift", od(r.flow_shift)}, {"fps", oi(r.fps)}, {"frames", oi(r.frames)},
                         {"height", oi(r.height)}, {"model", Json(r.model)}, {"negative", Json(r.negative)}, {"prompt", Json(r.prompt)},
                         {"seed", Json(static_cast<long long>(r.seed))}, {"source_id", r.source_id ? Json(*r.source_id) : Json()},
                         {"steps", oi(r.steps)}, {"width", oi(r.width)}});
}
Json sorted(const Json& o) {   // key order independent comparison of objects
    auto r = Json::parse(python_json_dumps(o, {.sort_keys = true}));
    return r ? *r : Json();
}
}   // namespace

TEST(fixture_classification_matches_python) {
    REQUIRE(python().is_object());
    int n = 0;
    for (const Json& c : python()["classify"].items()) {
        std::vector<std::string> files, tags;
        for (const Json& f : c["files"].items()) files.push_back(f.str());
        const Json& meta = c["meta"];
        for (const Json& t : meta["tags"].items()) tags.push_back(t.str());
        std::optional<std::string> lib, pipe;
        if (meta["library"].is_string()) lib = meta["library"].str();
        if (meta["pipeline"].is_string()) pipe = meta["pipeline"].str();
        const Json got = IG::classify_image(files, meta["config"], tags, lib, pipe, c["repo"].str());
        CHECK_EQ(dump(sorted(got)), dump(sorted(c["out"])));
        ++n;
    }
    CHECK(n >= 10);
}

TEST(fixture_local_models_and_bundles_match_python) {
    const std::string root = py_root();
    const Json items = with_root(python()["image_items"], root);
    CHECK_EQ(dump(IG::image_local_models(items)), dump(with_root(python()["image_models"], root)));
    CHECK_EQ(dump(IG::image_bundle_status(items, "")), dump(python()["image_bundle_status"]));
    CHECK_EQ(dump(IG::image_bundle_families()), dump(python()["image_bundle_families"]));
    const Json vitems = with_root(python()["video_items"], root);
    CHECK_EQ(dump(IG::video_local_models(vitems, root + "/no-converted")), dump(with_root(python()["video_models"], root)));
    CHECK_EQ(dump(IG::video_bundle_status(vitems)), dump(python()["video_bundle_status"]));
}

TEST(fixture_request_parsing_matches_python) {
    for (const Json& c : python()["image_parse"].items()) {
        auto r = IG::parse_image_request(c["body"]);
        if (c.contains("ok")) {
            CHECK(r.has_value());
            if (r) CHECK_EQ(dump(sorted(parse_out(*r))), dump(sorted(c["ok"])));
        } else {
            CHECK(!r.has_value());
            if (!r) {
                CHECK_EQ(r.error().message, c["error"].str());
                CHECK_EQ(r.error().status, static_cast<int>(c["status"].int_or(0)));
            }
        }
    }
    for (const Json& c : python()["video_parse"].items()) {
        auto r = IG::parse_video_request(c["body"]);
        if (c.contains("ok")) {
            if (!r) std::fprintf(stderr, "video_parse %s: %s\n", dump(c["body"]).c_str(), r.error().message.c_str());
            CHECK(r.has_value());
            if (r) CHECK_EQ(dump(sorted(parse_out(*r))), dump(sorted(c["ok"])));
        } else {
            CHECK(!r.has_value());
            if (!r) {
                CHECK_EQ(r.error().message, c["error"].str());
                CHECK_EQ(r.error().status, static_cast<int>(c["status"].int_or(0)));
            }
        }
    }
}

TEST(fixture_video_settings_and_argv_match_python) {
    const std::string root = py_root();
    const Json models = IG::video_local_models(with_root(python()["video_items"], root), root + "/no-converted");
    auto model = [&](std::string_view id) {
        for (const Json& m : models.items())
            if (m["id"].str() == id) return m;
        return Json();
    };
    for (const Json& c : python()["video_resolved"].items()) {
        auto r = IG::parse_video_request(c["body"]);
        REQUIRE(r.has_value());
        CHECK_EQ(dump(sorted(IG::resolve_video(*r, model(c["model"].str())))), dump(sorted(c["settings"])));
    }
    for (const Json& c : python()["video_args"].items()) {
        auto r = IG::parse_video_request(c["body"]);
        REQUIRE(r.has_value());
        const Json m = model(c["model"].str());
        const std::string out = m["audio_vae"].truthy() ? "/t/clip.avi" : "/t/clip.webm";
        auto a = IG::video_args("/x/sd-cli", m, *r, IG::resolve_video(*r, m), out, 5, c["init"].truthy() ? "/t/first.png" : "");
        REQUIRE(a.has_value());
        Json got = Json::array();
        for (const auto& s : *a) got.push_back(Json(s));
        CHECK_EQ(dump(got), dump(with_root(c["args"], root)));
    }
}

TEST(fixture_image_argv_matches_python) {
    const std::string root = py_root();
    const Json models = IG::image_local_models(with_root(python()["image_items"], root));
    int n = 0;
    for (const Json& c : python()["image_args"].items()) {
        Json m;
        for (const Json& x : models.items())
            if (x["id"].str() == c["model"].str()) m = x;
        REQUIRE(m.is_object());
        auto r = IG::parse_image_request(c["body"]);
        REQUIRE(r.has_value());
        auto a = IG::image_args("/x/sd-cli", m, *r, "/t/out_%02d.png", 7, "/t/preview.png", c["ref"].truthy() ? "/t/ref.png" : "");
        if (c.contains("error")) {
            CHECK(!a.has_value());
            if (!a) {
                CHECK_EQ(a.error().message, c["error"].str());
                CHECK_EQ(a.error().status, static_cast<int>(c["status"].int_or(0)));
            }
            continue;
        }
        REQUIRE(a.has_value());
        Json got = Json::array();
        for (const auto& s : *a) got.push_back(Json(s));
        CHECK_EQ(dump(got), dump(with_root(c["args"], root)));
        ++n;
    }
    CHECK(n >= 40);
}

TEST(fixture_progress_parsing_matches_python) {
    const Json& p = python()["progress"];
    std::string data;
    for (const Json& l : p["lines"].items()) data += (data.empty() ? "" : "\r") + l.str();
    data += "\n";
    for (int n : {1, 2}) {
        IG::ImageProgress pr;
        pr.n = n;
        Json states = Json::array();
        IG::LineSplitter split;
        split.feed(data, [&](std::string_view raw) {
            const std::string line = IG::clean_line(raw);
            if (line.empty()) return;
            IG::image_progress_line(pr, line);
            states.push_back(arr({Json(pr.phase), Json(static_cast<long long>(pr.step)), Json(static_cast<long long>(pr.steps)),
                                          Json(static_cast<long long>(pr.index))}));
        });
        const Json& want = p[n == 1 ? "image_n1" : "image_n2"];
        CHECK_EQ(dump(states), dump(want["states"]));
    }
    IG::VideoProgress v;
    v.settings_steps = 4;
    double t = 1000;
    IG::LineSplitter split;
    split.feed(data, [&](std::string_view raw) {
        const std::string line = IG::clean_line(raw);
        if (!line.empty()) IG::video_progress_line(v, line, t += 1);
    });
    const Json final = arr({Json(v.phase), Json(static_cast<long long>(v.step)), Json(static_cast<long long>(v.steps)), Json(0LL)});
    CHECK_EQ(dump(final), dump(p["video"]["final"]));
    CHECK_EQ(dump(v.sec_per_step ? Json(*v.sec_per_step) : Json()), dump(p["video"]["sec_per_step"]));
}

TEST(fixture_engine_failure_and_timeout_texts_match_python) {
    for (const Json& c : python()["engine_failure"].items()) {
        std::optional<std::string> detail;
        const std::string got = IG::engine_failure("image engine", static_cast<int>(c["rc"].int_or(0)), c["line"].str(), detail);
        CHECK_EQ(got, c["out"].str());
        CHECK(got.find("/secret") == std::string::npos);   // G11: no host path in the account's text
    }
    const double limits[] = {1800, 7200, 2, 90};
    std::size_t i = 0;
    for (const Json& want : python()["timeout_message"].items()) {
        if (i < std::size(limits)) CHECK_EQ(IG::timeout_message(limits[i]), want.str());
        ++i;
    }
}

// Not from Python (added with the move to the C++ engines): the Wan 2.2 A14B pair (low-noise model as the main
// model, the high-noise one found next to it), the Wan 2.1 I2V CLIP vision encoder, and the sd-cli flags they need
// (docs/models/wan.md of stable-diffusion.cpp); Qwen-Image 2.1 Turbo's fixed 8 steps, cfg 1 and its sigma schedule.
TEST(wan_a14b_pairs_clip_vision_and_flags) {
    const stdfs::path r = stdfs::path(scratch()) / "wan14";
    std::error_code ec;
    stdfs::remove_all(r, ec);
    auto snap = [&](std::string_view dir) { return r / std::string(dir) / "snapshots" / "abc"; };
    write_file(snap("models--QuantStack--Wan2.2-T2V-A14B-GGUF") / "LowNoise" / "Wan2.2-T2V-A14B-LowNoise-Q4_K_M.gguf", "w");
    write_file(snap("models--QuantStack--Wan2.2-T2V-A14B-GGUF") / "HighNoise" / "Wan2.2-T2V-A14B-HighNoise-Q4_K_M.gguf", "w");
    write_file(snap("models--city96--Wan2.1-I2V-14B-480P-gguf") / "wan2.1-i2v-14b-480p-Q4_K_M.gguf", "w");
    write_file(snap("models--Comfy-Org--Wan-2.1") / "split_files" / "vae" / "wan_2.1_vae.safetensors", "w");
    write_file(snap("models--Comfy-Org--Wan-2.1") / "split_files" / "clip_vision" / "clip_vision_h.safetensors", "w");
    write_file(snap("models--city96--umt5-xxl-encoder-gguf") / "umt5-xxl-encoder-Q8_0.gguf", "w");
    Json items = Json::array();
    for (const char* repo : {"QuantStack/Wan2.2-T2V-A14B-GGUF", "city96/Wan2.1-I2V-14B-480P-gguf", "Comfy-Org/Wan-2.1",
                             "city96/umt5-xxl-encoder-gguf"}) {
        std::string dir = std::string("models--") + repo;
        for (std::size_t p = dir.find('/'); p != std::string::npos; p = dir.find('/')) dir.replace(p, 1, "--");
        items.push_back(Json::object({{"repo", Json(repo)}, {"snapshot", Json(snap(dir).string())}, {"task", Json("video")},
                                      {"type", Json("video")}}));
    }
    const Json models = IG::video_local_models(items, (r / "no-converted").string());
    const Json* t2v = nullptr;
    const Json* i2v = nullptr;
    for (const Json& m : models.items()) {
        if (m["family"].str() == "wan-2.2-t2v-a14b") t2v = &m;
        if (m["family"].str() == "wan-2.1-i2v-14b") i2v = &m;
        CHECK(!m["file"].str().contains("HighNoise"));   // the high-noise half is never offered on its own
    }
    REQUIRE(t2v != nullptr && i2v != nullptr);
    CHECK((*t2v)["ready"].truthy());
    CHECK((*t2v)["high_noise"].str().ends_with("HighNoise/Wan2.2-T2V-A14B-HighNoise-Q4_K_M.gguf"));
    CHECK((*i2v)["clip_vision"].str().ends_with("clip_vision_h.safetensors"));
    auto args_of = [](const Json& m, std::string_view body, const std::string& init) {
        auto req = IG::parse_video_request(*Json::parse(body));
        REQUIRE(req.has_value());
        auto a = IG::video_args("/x/sd-cli", m, *req, IG::resolve_video(*req, m), "/t/clip.webm", 5, init);
        REQUIRE(a.has_value());
        return *a;
    };
    auto pair_after = [](const std::vector<std::string>& a, std::string_view flag) {
        for (std::size_t i = 0; i + 1 < a.size(); ++i)
            if (a[i] == flag) return a[i + 1];
        return std::string();
    };
    const auto a = args_of(*t2v, R"({"prompt":"a boat"})", "");
    CHECK(pair_after(a, "--diffusion-model").contains("LowNoise"));
    CHECK(pair_after(a, "--high-noise-diffusion-model").contains("HighNoise"));
    CHECK_EQ(pair_after(a, "--high-noise-steps"), std::string("8"));
    CHECK_EQ(pair_after(a, "--steps"), std::string("10"));
    CHECK_EQ(pair_after(a, "--cfg-scale"), std::string("3.5"));
    CHECK(std::ranges::find(a, std::string("--offload-to-cpu")) != a.end());
    const auto b = args_of(*i2v, R"({"prompt":"a boat"})", "/t/first.png");
    CHECK(pair_after(b, "--clip_vision").ends_with("clip_vision_h.safetensors"));
    CHECK_EQ(pair_after(b, "-i"), std::string("/t/first.png"));
    // A pickle where the high-noise model should be: refused before sd-cli is started.
    write_file(snap("models--QuantStack--Wan2.2-T2V-A14B-GGUF") / "HighNoise" / "Wan2.2-T2V-A14B-HighNoise-Q4_K_M.gguf",
               std::string("\x80\x04\x95", 3));
    auto req = IG::parse_video_request(*Json::parse(R"({"prompt":"x"})"));
    auto bad = IG::video_args("/x/sd-cli", *t2v, *req, IG::resolve_video(*req, *t2v), "/t/clip.webm", 5, "");
    REQUIRE(!bad.has_value());
    CHECK_EQ(bad.error().status, 422);
}

TEST(qwen_image_21_turbo_defaults) {
    const auto* f = IG::image_family_for("qwen-image-2.1");
    REQUIRE(f != nullptr && f->id == "qwen-image-2.1");
    const Json base = IG::defaults_for(*f, false);
    CHECK_EQ(base["sampler"].str(), "euler");
    CHECK_EQ(base["cfg"].double_or(0), 6.0);
    const Json turbo = IG::defaults_for(*f, true);
    CHECK_EQ(turbo["steps"].int_or(0), 8);
    CHECK_EQ(turbo["cfg"].double_or(0), 1.0);
    CHECK_EQ(f->turbo["sigmas"].str(), "qwen-image-2.1-turbo");
}
