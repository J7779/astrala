// Hub client and download manager against a fake Hub on 127.0.0.1:18751-18753 (fake_hub.cpp; no internet).
// Every download rule of hfhub.hpp has a case here that fails when the check is removed.
#include <algorithm>
#include <thread>

#include "astrala/crypto/hash.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_localmodels/hfhub.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/netclient/guard.hpp"
#include "astrala/netclient/address.hpp"
#include "fakes.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_localmodels;
namespace fs = std::filesystem;

namespace {

constexpr std::uint16_t kApi = 18751, kCdn = 18752, kEvil = 18753;
const std::string kSha = "1111111111111111111111111111111111111111";
const std::string kSha2 = "2222222222222222222222222222222222222222";

// Names of the fake hosts all resolve to loopback.
class LoopResolver final : public netclient::Resolver {
public:
    Result<std::vector<netclient::IpAddress>> resolve(std::string_view, std::uint16_t, const netclient::ResolveContext&) override {
        return std::vector<netclient::IpAddress>{*netclient::parse_ip("127.0.0.1")};
    }
};

std::string gguf_bytes(std::string_view name, std::size_t pad) {
    wp05::Gguf g;
    g.head(1).kv_str("general.name", name);
    return g.b + std::string(pad, 'w');
}

std::string sha256hex(std::string_view s) {
    const auto d = crypto::sha256(crypto::as_bytes(s));
    std::string raw;
    for (auto b : d) raw += static_cast<char>(b);
    return encoding::hex_encode(raw);
}

// Bytes as a JSON string of the same code points (the fake reads it back with latin-1).
Json T(const std::string& bytes) {
    std::string out;
    for (char ch : bytes) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x80) out += static_cast<char>(c);
        else {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return Json(out);
}

struct FakeHub {
    fs::path dir;
    std::optional<proc::Process> proc;
    std::shared_ptr<netclient::Client> client;
    bool ok = false;

    explicit FakeHub(const std::string& name) : dir(wp05::scratch(name)) {
        Json files_tiny = Json::object({
            {"tiny-Q4_K_M.gguf", Json::object({{"text", T(gguf_bytes("q4", 3000))}, {"lfs", Json(true)}})},
            {"tiny-Q8_0.gguf", Json::object({{"text", T(gguf_bytes("q8", 6000))}, {"lfs", Json(true)}})},
            {"mmproj-tiny-f16.gguf", Json::object({{"text", T(gguf_bytes("mm", 100))}, {"lfs", Json(true)}})},
            {"README.md", Json::object({{"text", T("# tiny\n")}})}});
        Json files_emb = Json::object({
            {"config.json", Json::object({{"text", T(R"({"model_type": "bert", "hidden_size": 8})")}})},
            {"model.safetensors", Json::object({{"text", T(std::string("\x02\0\0\0\0\0\0\0{}", 10))}, {"lfs", Json(true)}})},
            {"modules.json", Json::object({{"text", T("[]")}})},
            {"tokenizer.json", Json::object({{"text", T("{}")}})},
            {"evil.py", Json::object({{"text", T("import os")}})},
            {"w.bin", Json::object({{"text", T("\x80\x04N.")}})}});
        auto flagged = [](std::string text, const char* flag, bool lfs = true) {
            return Json::object({{"text", T(std::move(text))}, {"lfs", Json(lfs)}, {"flags", Json(Json::Array{Json(flag)})}});
        };
        Json files_bad = Json::object({
            {"corrupt.gguf", flagged(gguf_bytes("c", 500), "corrupt")},
            {"evil.gguf", flagged(gguf_bytes("e", 500), "evil_redirect")},
            {"wrong.gguf", flagged(gguf_bytes("w", 500), "wrong_commit")},
            {"size.gguf", flagged(gguf_bytes("s", 500), "wrong_size")},
            {"pickle.safetensors", flagged(std::string("\x80\x04N.", 4) + std::string(100, 'p'), "none")},
            {"cut.gguf", flagged(gguf_bytes("cut", 200000), "cut_once")},
            {"slow.gguf", flagged(gguf_bytes("slow", 400000), "slow")},
            {"small-bad.json", flagged("{}", "none", false)}});
        Json files_qimg = Json::object({
            {"qwen-image-2.1-turbo-Q4_K_M.gguf", Json::object({{"text", T(gguf_bytes("qi4", 4000))}, {"lfs", Json(true)}})},
            {"qwen-image-2.1-turbo-Q8_0.gguf", Json::object({{"text", T(gguf_bytes("qi8", 8000))}, {"lfs", Json(true)}})},
            {"README.md", Json::object({{"text", T("# qwen image\n")}})}});
        Json repos = Json::object({
            {"org/Qwen-Image-2.1-Turbo-GGUF", Json::object({{"sha", Json(kSha)}, {"gated", Json(false)}, {"tags", Json(Json::Array{Json("gguf"), Json("text-to-image")})},
                                                          {"files", files_qimg}})},
            {"org/tiny-GGUF", Json::object({{"sha", Json(kSha)}, {"gated", Json(false)}, {"tags", Json(Json::Array{Json("gguf")})},
                                            {"downloads", Json(10)}, {"likes", Json(2)}, {"lastModified", Json("2026-01-01")},
                                            {"files", files_tiny}})},
            {"org/emb", Json::object({{"sha", Json(kSha2)}, {"gated", Json(false)},
                                      {"tags", Json(Json::Array{Json("sentence-transformers")})}, {"library_name", Json("sentence-transformers")},
                                      {"pipeline_tag", Json("sentence-similarity")}, {"files", files_emb}})},
            {"org/bad-GGUF", Json::object({{"sha", Json(kSha)}, {"gated", Json(false)}, {"tags", Json(Json::Array{Json("gguf")})},
                                           {"files", files_bad}})},
            {"org/gated-GGUF", Json::object({{"sha", Json(kSha)}, {"gated", Json("manual")}, {"tags", Json(Json::Array{Json("gguf")})},
                                             {"files", Json::object({{"g.gguf", Json::object({{"text", T(gguf_bytes("g", 10))}, {"lfs", Json(true)}})}})}})}});
        // JSON strings must be valid UTF-8; byte strings go through latin-1 in the fake (each byte one code point).
        std::string fixture = Json::object({{"repos", repos}}).dump();
        wp05::write(dir / "fixture.json", fixture);
        proc::SpawnOptions o;
        o.argv = {wp05::fake_hub(), std::to_string(kApi), std::to_string(kCdn), std::to_string(kEvil), (dir / "fixture.json").string(), dir.string()};
        o.env = proc::Environment::engine();
        auto p = proc::Process::spawn(o);
        if (!p) {
            std::fprintf(stderr, "fake hub: %s\n", p.error().message.c_str());
            return;
        }
        proc.emplace(std::move(*p));
        for (int i = 0; i < 100 && !fs::exists(dir / "ready"); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        ok = fs::exists(dir / "ready");
        auto pol = netclient::Policy::public_only();
        pol.allowed_hosts = {"huggingface.co", "cdn-lfs.hf.co"};
        pol.allowed_ports = {kApi, kCdn, kEvil};
        pol.allowed_methods = {"GET", "HEAD"};
        for (auto [h, port] : {std::pair{"huggingface.co", kApi}, {"cdn-lfs.hf.co", kCdn}, {"evil.example", kEvil}})
            pol.trusted_origins.push_back(netclient::Origin{"http", h, port});
        netclient::ClientOptions co;
        co.resolver = std::make_shared<LoopResolver>();
        client = std::make_shared<netclient::Client>(std::move(pol), std::move(co));
    }
    ~FakeHub() {
        if (proc) (void)proc->stop(std::chrono::milliseconds(500));
    }
    [[nodiscard]] std::string log() const { return wp05::read(dir / "requests.log"); }
};

struct Env {
    fs::path root;
    std::shared_ptr<Presets> presets;
    std::shared_ptr<Library> library;
    std::shared_ptr<HubClient> hub;
    std::unique_ptr<DownloadManager> dm;
    explicit Env(FakeHub& fh, const std::string& name) : root(wp05::scratch(name)) {
        presets = std::make_shared<Presets>(root / "data" / "models.ini");
        library = std::make_shared<Library>(LibraryPaths{root / "hub", root / "models", [] { return std::string(); }}, presets);
        HubConfig c;
        c.endpoint = "http://huggingface.co:" + std::to_string(kApi);
        c.client = fh.client;
        c.token = [] { return std::string("hf_secret"); };
        c.memory_total = [] { return std::optional<std::uint64_t>(64ull << 30); };
        hub = std::make_shared<HubClient>(c, library);
        DownloadManager::Options o;
        o.embeddings_dir = root / "models" / "embeddings";
        o.backoff_initial = std::chrono::milliseconds(50);
        dm = std::make_unique<DownloadManager>(hub, library, o);
    }
    Json wait(const std::string& id) {
        for (int i = 0; i < 400; ++i) {
            for (const auto& j : dm->list().items()) {
                if (j["id"].str() == id && j["status"].str() != "queued" && j["status"].str() != "downloading") return j;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return Json();
    }
    Json run(const std::string& repo, std::vector<DownloadFile> files, const std::string& kind = "gguf", bool main_ref = false) {
        auto j = dm->start(repo, std::move(files), kind, "", main_ref);
        if (!j) return Json::object({{"start_error", Json(j.error().message)}});
        return wait((*j)["id"].str());
    }
};

std::uint64_t size_of(const std::string& text) { return text.size(); }

}   // namespace

TEST(hub_repo_pins_and_plans) {
    FakeHub fh("hub_repo");
    REQUIRE(fh.ok);
    Env env(fh, "hub_repo_env");
    auto r = env.hub->repo("org/tiny-GGUF");
    REQUIRE(r.has_value());
    CHECK_EQ(r->commit, kSha);
    CHECK_EQ(std::string(r->json["type"].str()), std::string("gguf"));
    const Json& quants = r->json["quants"];
    REQUIRE(quants.size() == 2u);
    CHECK_EQ(std::string(quants[0]["label"].str()), std::string("Q4_K_M"));
    CHECK(quants[0]["recommended"].truthy());
    CHECK(!quants[1]["recommended"].truthy());
    CHECK_EQ(std::string(r->json["mmproj"][0]["path"].str()), std::string("mmproj-tiny-f16.gguf"));
    CHECK(fh.log().find("/api/models/org/tiny-GGUF/tree/" + kSha) != std::string::npos);   // listing pinned to the commit
    CHECK(fh.log().find(" auth\n") != std::string::npos);                                    // token sent to the Hub

    // Non-GGUF plan: pickle and code files are never offered; embedding plan narrowed to EMBED_FILES.
    auto e = env.hub->repo("org/emb");
    REQUIRE(e.has_value());
    CHECK_EQ(std::string(e->json["type"].str()), std::string("embedding"));
    std::set<std::string> planned;
    for (const auto& f : e->json["files"].items()) planned.insert(f["path"].str());
    CHECK(planned.contains("model.safetensors") && planned.contains("config.json") && planned.contains("modules.json"));
    CHECK(!planned.contains("evil.py") && !planned.contains("w.bin"));
    Json skipped = e->json["skipped_unsafe"];
    CHECK_EQ(skipped.size(), 2u);

    auto s = env.hub->search("tiny", "all", "downloads", 24);
    REQUIRE(s.has_value());
    REQUIRE((*s)["results"].size() >= 1u);
    const Json& first = (*s)["results"][0];
    CHECK_EQ(std::string(first["id"].str()), std::string("org/tiny-GGUF"));
    CHECK_EQ(std::string(first["type"].str()), std::string("gguf"));
    CHECK(first.contains("size_min") && first.contains("variants"));
    CHECK_EQ(first["variants"].int_or(0), 2);
    CHECK(!first["installed"].truthy());
    auto missing = env.hub->repo("org/none");
    CHECK(!missing.has_value());
}

TEST(hub_download_verified_linked_and_listed) {
    FakeHub fh("hub_dl");
    REQUIRE(fh.ok);
    Env env(fh, "hub_dl_env");
    const std::string q4 = gguf_bytes("q4", 3000), mm = gguf_bytes("mm", 100);
    auto j = env.run("org/tiny-GGUF", {{"tiny-Q4_K_M.gguf", size_of(q4), kSha}, {"mmproj-tiny-f16.gguf", size_of(mm), kSha},
                                       {"README.md", 7, kSha}}, "gguf", true);
    CHECK_EQ(std::string(j["status"].str()), std::string("done"));
    CHECK(j["error"].is_null());
    const fs::path repo = env.root / "hub" / "models--org--tiny-GGUF";
    const fs::path ptr = repo / "snapshots" / kSha / "tiny-Q4_K_M.gguf";
#if ASTRALA_WINDOWS   // a hard link there: a symbolic link needs a privilege
    CHECK(fs::equivalent(ptr, repo / "blobs" / sha256hex(q4)));
#else
    CHECK(fs::is_symlink(ptr));
    CHECK_EQ(fs::read_symlink(ptr).string(), "../../blobs/" + sha256hex(q4));
#endif
    CHECK_EQ(wp05::read(ptr), q4);
    CHECK_EQ(wp05::read(repo / "refs" / "main"), kSha);
    CHECK_EQ(wp05::read(repo / "snapshots" / kSha / "README.md"), std::string("# tiny\n"));
    // The token went to the Hub, never to the CDN (the fake CDN refuses requests that carry one).
    for (const auto& line : text::split(fh.log(), '\n'))
        if (line.starts_with(std::to_string(kCdn))) CHECK(line.ends_with(" -"));
    // The library lists it and a preset was added for llama.cpp.
    auto local = env.library->scan(0);
    bool found = false;
    for (const auto& m : local.items()) {
        if (m["name"].str() == "org/tiny-GGUF:Q4_K_M") {
            found = true;
            CHECK(m["complete"].truthy());
            CHECK(m["vision"].truthy());
            CHECK_EQ(std::string(m["revision"].str()), kSha);
        }
    }
    CHECK(found);
    CHECK(env.presets->has("org/tiny-GGUF:Q4_K_M"));
    // A second identical start while done does not re-fetch: the blob is reused.
    auto again = env.run("org/tiny-GGUF", {{"tiny-Q4_K_M.gguf", size_of(q4), kSha}});
    CHECK_EQ(std::string(again["status"].str()), std::string("done"));
}

TEST(hub_download_refusals) {
    FakeHub fh("hub_bad");
    REQUIRE(fh.ok);
    Env env(fh, "hub_bad_env");
    const fs::path repo = env.root / "hub" / "models--org--bad-GGUF";
    auto expect_error = [&](const std::string& file, std::uint64_t size, const std::string& rev, std::string_view words,
                            const std::string& repo_id = "org/bad-GGUF") {
        auto j = env.run(repo_id, {{file, size, rev}});
        CHECK_EQ(std::string(j["status"].str()), std::string("error"));
        const std::string err(j["error"].string_or(""));
        if (err.find(words) == std::string::npos) std::fprintf(stderr, "  %s -> %s\n", file.c_str(), err.c_str());
        CHECK(err.find(words) != std::string::npos);
        CHECK(!fs::exists(repo / "snapshots" / kSha / file));
    };
    expect_error("corrupt.gguf", 500 + 33, kSha, "OSError");            // content does not match the SHA-256
    CHECK(!fs::exists(repo / "blobs" / sha256hex(gguf_bytes("c", 500))));
    expect_error("evil.gguf", 533, kSha, "allow-list");                   // redirect to a host that is not allowed
    CHECK(fh.log().find(std::to_string(kEvil) + " ") == std::string::npos);
    expect_error("wrong.gguf", 533, kSha, "another commit");             // the Hub answered for another commit
    expect_error("size.gguf", 533, kSha, "size");                        // HEAD size differs from the tree
    expect_error("tiny.gguf", 1, "main", "pinned revisions");            // moving branch refused
    expect_error("pickle.safetensors", 104, kSha, "pickle content");     // pickle bytes under a safe name
    expect_error("evil.py", 9, kSha2, "never pickle or code files", "org/emb");   // never code files
    expect_error("w.bin", 4, kSha2, "never pickle or code files", "org/emb");     // never pickle files
    expect_error("g.gguf", 43, kSha, "gated", "org/gated-GGUF");         // nothing gated
    expect_error("missing.gguf", 1, kSha, "is not in");                  // not in the pinned tree
    // Interrupted transfer: resumed with Range and verified.
    const std::string cut = gguf_bytes("cut", 200000);
    auto j = env.run("org/bad-GGUF", {{"cut.gguf", cut.size(), kSha}});
    CHECK_EQ(std::string(j["status"].str()), std::string("done"));
    CHECK_EQ(wp05::read(repo / "snapshots" / kSha / "cut.gguf"), cut);
}

TEST(hub_cancel_keeps_partial_and_dismiss_discards) {
    FakeHub fh("hub_cancel");
    REQUIRE(fh.ok);
    Env env(fh, "hub_cancel_env");
    const std::string slow = gguf_bytes("slow", 400000);
    auto st = env.dm->start("org/bad-GGUF", {{"slow.gguf", slow.size(), kSha}}, "gguf");
    REQUIRE(st.has_value());
    const std::string id((*st)["id"].str());
    // Same repo and files while running: the running job is returned.
    auto dup = env.dm->start("org/bad-GGUF", {{"slow.gguf", slow.size(), kSha}}, "gguf");
    REQUIRE(dup.has_value());
    CHECK_EQ(std::string((*dup)["id"].str()), id);
    const fs::path partial = env.root / "hub" / "models--org--bad-GGUF" / "blobs" / (sha256hex(slow) + ".incomplete");
    for (int i = 0; i < 100 && !fs::exists(partial); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(env.dm->active());
    CHECK(env.dm->cancel(id));
    auto j = env.wait(id);
    CHECK_EQ(std::string(j["status"].str()), std::string("cancelled"));
    CHECK(fs::exists(partial));
    // Partial files are never listed by the library (only counted as partial bytes).
    auto local = env.library->scan(0);
    CHECK_EQ(local.size(), 0u);
    CHECK(!env.dm->cancel(id));
    env.dm->dismiss(id, true);
    CHECK(!fs::exists(partial));
    CHECK_EQ(env.dm->list().size(), 0u);
    CHECK(!env.dm->resume(id).has_value());
}

TEST(hub_embedding_local_dir) {
    FakeHub fh("hub_emb");
    REQUIRE(fh.ok);
    Env env(fh, "hub_emb_env");
    auto r = env.hub->repo("org/emb");
    REQUIRE(r.has_value());
    std::vector<DownloadFile> files;
    for (const auto& f : r->json["files"].items()) files.push_back({f["path"].str(), static_cast<std::uint64_t>(f["size"].int_or(0)), r->commit});
    auto j = env.run("org/emb", files, "embedding");
    CHECK_EQ(std::string(j["status"].str()), std::string("done"));
    const fs::path d = env.root / "models" / "embeddings" / "org--emb";
    CHECK(fs::is_regular_file(d / "model.safetensors"));
    CHECK(fs::is_regular_file(d / "config.json"));
    CHECK(!fs::exists(d / "evil.py"));
    CHECK(!fs::exists(d / ".cache" / "huggingface" / "download" / "model.safetensors.verified"));
    auto p = env.library->embedding_path("org/emb");
    REQUIRE(p.has_value());
    CHECK_EQ(*p, d.string());
}

TEST(library_scan_fixture_cache) {
    auto root = wp05::scratch("lib_fixture");
    const fs::path hub = root / "hub";
    auto blob = [&](const std::string& repo, const std::string& etag, const std::string& content) {
        wp05::write(hub / repo / "blobs" / etag, content);
    };
    auto link = [&](const std::string& repo, const std::string& rev, const std::string& path, const std::string& etag) {
        const fs::path p = hub / repo / "snapshots" / rev / path;
        fs::create_directories(p.parent_path());
        std::string t;
        for (std::size_t i = 0; i < static_cast<std::size_t>(std::ranges::count(path, '/')) + 2; ++i) t += "../";
        fs::create_symlink(t + "blobs/" + etag, p);
    };
    const std::string r1 = "models--org--split-GGUF";
    blob(r1, "a1", gguf_bytes("a", 10));
    blob(r1, "a2", gguf_bytes("b", 10));
    blob(r1, "m1", gguf_bytes("m", 5));
    blob(r1, "q8", gguf_bytes("q", 7));
    link(r1, kSha, "Q4_K_M/m-Q4_K_M-00001-of-00002.gguf", "a1");
    link(r1, kSha, "Q4_K_M/m-Q4_K_M-00002-of-00002.gguf", "a2");
    link(r1, kSha, "m-Q8_0-00001-of-00003.gguf", "q8");
    link(r1, kSha, "mmproj-F16.gguf", "m1");
    wp05::write(hub / r1 / "refs" / "main", kSha);
    wp05::write(hub / r1 / "blobs" / "zz.incomplete", std::string(123, 'x'));
    const std::string r2 = "models--mlx-community--Tiny-4bit";
    blob(r2, "c1", R"({"model_type": "qwen2", "quantization": {"bits": 4}})");
    blob(r2, "s1", std::string(8, '\0') + "{}");
    link(r2, kSha2, "config.json", "c1");
    link(r2, kSha2, "model-00001-of-00002.safetensors", "s1");
    Presets presets_file(root / "models.ini");
    auto presets = std::make_shared<Presets>(root / "models.ini");
    Library lib(LibraryPaths{hub, root / "models", [] { return std::string(); }}, presets);
    auto list = lib.scan(0);
    std::map<std::string, Json> by;
    for (const auto& m : list.items()) by[m["name"].str()] = m;
    REQUIRE(by.contains("org/split-GGUF:Q4_K_M"));
    const Json& q4 = by["org/split-GGUF:Q4_K_M"];
    CHECK(q4["complete"].truthy());
    CHECK_EQ(q4["files"].size(), 2u);
    CHECK_EQ(q4["partial_bytes"].int_or(0), 123);
    CHECK(q4["mmproj"].str().ends_with("mmproj-F16.gguf"));
    REQUIRE(by.contains("org/split-GGUF:Q8_0"));
    CHECK(!by["org/split-GGUF:Q8_0"]["complete"].truthy());                    // 1 of 3 parts
    REQUIRE(by.contains("mlx-community/Tiny-4bit"));
    CHECK(!by["mlx-community/Tiny-4bit"]["complete"].truthy());                // 1 of 2 shards
    CHECK_EQ(by["mlx-community/Tiny-4bit"]["bits"].int_or(0), 4);
    // Only the complete GGUF got a preset; the cache is used within max_age.
    CHECK(presets->has("org/split-GGUF:Q4_K_M"));
    CHECK(!presets->has("org/split-GGUF:Q8_0"));
    auto pv = presets->get("org/split-GGUF:Q4_K_M");
    CHECK(kv_find(pv, "mmproj") != nullptr);
    fs::remove_all(hub / r2);
    CHECK_EQ(lib.scan().size(), list.size());
    CHECK_EQ(lib.scan(0).size(), list.size() - 1);

    // Library.delete: a quant that shares its repo removes only its own files and preset.
    list = lib.scan(0);
    auto del = lib.delete_model("gguf", "org/split-GGUF:Q4_K_M");
    REQUIRE(del.has_value());
    CHECK_EQ((*del)["freed"].int_or(0), static_cast<std::int64_t>(2 * gguf_bytes("a", 10).size()));
    CHECK(!fs::exists(hub / r1 / "blobs" / "a1"));
    CHECK(fs::exists(hub / r1 / "blobs" / "q8"));
    CHECK(fs::exists(hub / r1 / "blobs" / "m1"));   // mmproj stays for the other quant
    CHECK(!presets->has("org/split-GGUF:Q4_K_M"));
    auto del2 = lib.delete_model("gguf", "org/split-GGUF:Q8_0");
    REQUIRE(del2.has_value());
    CHECK(!fs::exists(hub / r1));                  // last quant: the whole cached repo, partial files included
    auto none = lib.delete_model("gguf", "org/split-GGUF:Q8_0");
    REQUIRE(!none.has_value());
    CHECK_EQ(none.error().message, std::string("No local gguf model named org/split-GGUF:Q8_0"));
    CHECK_EQ(none.error().status, 404);
}

// The projector and the DFlash drafter of a repo belong to its models: neither is listed, the projector is set by itself,
// the drafter is reported and never switched on.
TEST(library_scan_keeps_companions_out) {
    auto root = wp05::scratch("lib_companions");
    const fs::path snap = root / "hub" / "models--org--glimmer-GGUF" / "snapshots" / kSha;
    for (const char* f : {"Glimmer-INT4-Q4_K.gguf", "Glimmer-Q8_0.gguf", "dflash-Glimmer-INT4-Q4_K.gguf", "mmproj-Glimmer-INT4.gguf"})
        wp05::write(snap / f, gguf_bytes(f, 10));
    wp05::write(root / "hub" / "models--org--glimmer-GGUF" / "refs" / "main", kSha);
    auto presets = std::make_shared<Presets>(root / "models.ini");
    Library lib(LibraryPaths{root / "hub", root / "models", [] { return std::string(); }}, presets);
    const auto list = lib.scan(0);
    REQUIRE(list.size() == 2u);
    for (const auto& m : list.items()) {
        CHECK(m["path"].str().find("dflash") == std::string::npos);
        CHECK(m["mmproj"].str().ends_with("mmproj-Glimmer-INT4.gguf"));
        CHECK(m["draft"].str().ends_with("dflash-Glimmer-INT4-Q4_K.gguf"));   // one drafter for every quantisation
        const auto v = presets->get(m["name"].str());
        CHECK(kv_find(v, "mmproj") != nullptr);
        CHECK(kv_find(v, "spec-type") == nullptr && kv_find(v, "spec-draft-model") == nullptr);
    }
}

// A stable-diffusion.cpp image GGUF repo (classified "image" by feat_imagegen's classifier, stood in for here by one that
// only answers for this repo's file names) is offered as quants, and /api/hub/download's planner fetches the picked quant
// (by default the recommended one, never a vision projector). Before, the planner only took quants for chat GGUFs and
// found nothing to download for image repos.
TEST(hub_image_gguf_download_plan) {
    static const bool once = [] {
        register_classifier([](const std::vector<std::string>& files, const RepoMeta&) {
            const bool qimg = std::ranges::any_of(files, [](const std::string& f) { return f.starts_with("qwen-image-2.1-turbo-"); });
            return qimg ? Json::object({{"type", Json("image")}, {"task", Json("image")}, {"runnable", Json(true)}, {"engine", Json("sdcpp")},
                                        {"family", Json("qwen-image-2.1")}, {"edit", Json(true)}})
                        : Json();
        });
        return true;
    }();
    (void)once;
    FakeHub fh("hub_image");
    REQUIRE(fh.ok);
    Env env(fh, "hub_image_env");
    auto r = env.hub->repo("org/Qwen-Image-2.1-Turbo-GGUF");
    REQUIRE(r.has_value());
    CHECK_EQ(std::string(r->json["type"].str()), std::string("image"));
    REQUIRE(r->json["quants"].size() == 2u);
    auto paths = [](const std::vector<DownloadFile>& fs, const std::string& commit = kSha) {
        std::vector<std::string> out;
        for (const auto& f : fs) {
            out.push_back(f.path);
            CHECK_EQ(f.revision, commit);   // pinned to the listing's commit
        }
        return out;
    };
    CHECK_EQ(paths(plan_download(*r, Json())), (std::vector<std::string>{"qwen-image-2.1-turbo-Q4_K_M.gguf"}));
    CHECK_EQ(paths(plan_download(*r, Json(Json::Array{Json("qwen-image-2.1-turbo-Q8_0.gguf")}))),
             (std::vector<std::string>{"qwen-image-2.1-turbo-Q8_0.gguf"}));
    CHECK(plan_download(*r, Json(Json::Array{Json("README.md")})).empty());   // only weights
    CHECK(plan_download(*r, Json(Json::Array{Json("../x.gguf")})).empty());   // only listed files
    // The download itself goes through like a chat GGUF.
    const Json done = env.run("org/Qwen-Image-2.1-Turbo-GGUF", plan_download(*r, Json()), "image", true);
    CHECK_EQ(std::string(done["status"].str()), std::string("done"));
    // Chat GGUFs keep their default (recommended quant and the first vision projector); other kinds their plan.
    auto t = env.hub->repo("org/tiny-GGUF");
    REQUIRE(t.has_value());
    CHECK_EQ(paths(plan_download(*t, Json())), (std::vector<std::string>{"tiny-Q4_K_M.gguf", "mmproj-tiny-f16.gguf"}));
    auto e = env.hub->repo("org/emb");
    REQUIRE(e.has_value());
    const auto ep = paths(plan_download(*e, Json()), kSha2);
    CHECK(std::ranges::find(ep, std::string("model.safetensors")) != ep.end());
    CHECK(std::ranges::find(ep, std::string("evil.py")) == ep.end());
}
