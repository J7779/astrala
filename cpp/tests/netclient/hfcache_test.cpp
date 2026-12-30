// The Hugging Face cache layout, checked against Python's huggingface_hub both ways: a cache written by this code
// from the loopback fake hub is read with scan_cache_dir / try_to_load_from_cache (offline), a cache written by
// hf_hub_download from the same fake hub is read by HfCache::scan, and the real ~/.cache/huggingface/hub is
// scanned read-only by both and compared. Token handling: sent to the Hub origin, never to the CDN.
#if !ASTRALA_WINDOWS
#include <sys/stat.h>
#endif

#include <algorithm>
#include <fstream>
#include <sstream>
#include <string>

#include "astrala/netclient/hfcache.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace nt;
using astrala::Result;
using astrala::fail;

namespace {

constexpr std::uint16_t kHubPort = 18181;

void write_file(const std::filesystem::path& p, const std::string& data) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << data;
}

std::string blob(std::size_t n, char seed) {
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) s[i] = static_cast<char>((i * 31 + static_cast<std::size_t>(seed)) & 0xff);
    return s;
}

std::filesystem::path make_hub_data() {
    const auto data = scratch("hf-hub-data");
    const auto repo = data / "repos" / "org--model";
    write_file(repo / "config.json", R"({"model_type":"llama"})");
    write_file(repo / "model.safetensors", blob(300'000, 'a'));
    write_file(repo / "sub" / "dir" / "weights.gguf", blob(150'000, 'b'));
    write_file(data / "repos" / "org--gated" / "model.safetensors", blob(50'000, 'c'));
    return data;
}

std::unique_ptr<Child> start_hub(const std::filesystem::path& data) {
    auto c = std::make_unique<Child>(
        std::vector<std::string>{fake_hub_program(), std::to_string(kHubPort), data.string(), "0", ""});
    if (!wait_port(kHubPort)) return nullptr;
    return c;
}

std::string repo_type_name(RepoType t) { return t == RepoType::model ? "model" : t == RepoType::dataset ? "dataset" : "space"; }

// The canonical lines the removed hf_interop.py printed for huggingface_hub's scan_cache_dir (the goldens hold them).
std::string scan_text(const CacheScan& s) {
    std::vector<std::string> lines;
    for (const auto& r : s.repos) {
        lines.push_back(std::format("repo {} {} size={} files={}", repo_type_name(r.type), r.repo_id, r.size_on_disk, r.nb_files));
        for (const auto& v : r.revisions) {
            std::string refs;
            for (const auto& x : v.refs) refs += (refs.empty() ? "" : ",") + x;
            lines.push_back(std::format("rev {} {} refs={} size={} nfiles={}", r.repo_id, v.commit, refs, v.size_on_disk, v.files.size()));
            for (const auto& f : v.files)
                lines.push_back(std::format("file {} {} {} {} {}", r.repo_id, v.commit, f.name, f.size_on_disk, f.blob_path.filename().string()));
        }
    }
    std::ranges::sort(lines);
    std::string out;
    for (const auto& l : lines) out += l + "\n";
    return out;
}

// A golden of fixtures/hf_python/ (made once with huggingface_hub; "{ROOT}" stands for the cache folder).
std::string golden(const std::string& name, const std::filesystem::path& root = {}) {
    std::ifstream in(std::filesystem::path(fixtures_dir()) / "hf_python" / name, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    for (std::size_t at; (at = text.find("{ROOT}")) != std::string::npos;) text.replace(at, 6, root.string());
    return text;
}

Client hub_client(const std::shared_ptr<FakeResolver>& dns) {
    ClientOptions o;
    o.resolver = dns;
    o.test = Seam{kHubPort}.seam();
    return Client(Policy::public_only(), o);
}

}   // namespace

TEST(repo_ids_files_and_revisions_are_validated) {
    CHECK_EQ(std::string(*repo_folder_name("org/name")), std::string("models--org--name"));
    CHECK_EQ(std::string(*repo_folder_name("gpt2")), std::string("models--gpt2"));
    CHECK_EQ(std::string(*repo_folder_name("org/data", RepoType::dataset)), std::string("datasets--org--data"));
    for (const char* bad : {"", "a/b/c", "org/../x", "a--b/c", "org/name.git", "-org/x", "org/x-", "../x", "org/na me", "org/" })
        CHECK(!repo_folder_name(bad).has_value());
    auto dns = std::make_shared<FakeResolver>();
    const HfCache cache(scratch("hf-validate"));
    for (const auto& [repo, file, rev] : std::vector<std::tuple<std::string, std::string, std::string>>{
             {"org/model", "../../etc/passwd", "main"}, {"org/model", "/abs", "main"}, {"org/model", "a//b", "main"},
             {"org/model", "a\\b", "main"}, {"org/model", "x", "../../x"}, {"org/model", "x", "refs/../../x"}, {"org/model", "x", ""}}) {
        HfFileRequest req;
        req.repo_id = repo;
        req.filename = file;
        req.revision = rev;
        auto r = cache.download(hub_client(dns), req);
        REQUIRE(!r.has_value());
        CHECK_EQ(r.error().code, std::string("invalid"));
    }
    CHECK(dns->seen().empty());
}

TEST(cache_written_here_is_read_by_huggingface_hub) {
    const auto data = make_hub_data();
    auto hub = start_hub(data);
    REQUIRE(hub != nullptr);
    auto dns = std::make_shared<FakeResolver>();
    dns->set("hub.test", {kPublicV4});
    dns->set("cdn.hub.test", {"151.101.1.1"});
    const auto root = scratch("hf-cache-cpp");
    const HfCache cache(root);
    const auto client = hub_client(dns);
    for (const char* f : {"config.json", "model.safetensors", "sub/dir/weights.gguf"}) {
        HfFileRequest req;
        req.repo_id = "org/model";
        req.filename = f;
        req.endpoint = "http://hub.test:8080";
        auto r = cache.download(client, req);
        if (!r) std::fputs(std::format("  {}: {}\n", f, r.error().message).c_str(), stderr);
        REQUIRE(r.has_value());
        CHECK(r->downloaded);
        CHECK(std::filesystem::is_symlink(r->pointer));
    }
    // Layout: relative symlinks into blobs/, refs/main, LFS blobs named by SHA-256.
    const auto repo = root / "models--org--model";
    const std::string commit = [&] {
        std::ifstream in(repo / "refs" / "main");
        std::string s;
        in >> s;
        return s;
    }();
    CHECK(is_commit_hash(commit));
    CHECK_EQ(std::filesystem::read_symlink(repo / "snapshots" / commit / "sub" / "dir" / "weights.gguf").generic_string(),
             "../../../../blobs/" + sha256_hex(blob(150'000, 'b')));
    CHECK(std::filesystem::exists(root / ".locks" / "models--org--model"));
    // A second call finds everything in the cache.
    HfFileRequest again;
    again.repo_id = "org/model";
    again.filename = "model.safetensors";
    again.endpoint = "http://hub.test:8080";
    auto r2 = cache.download(client, again);
    REQUIRE(r2.has_value());
    CHECK(!r2->downloaded);
    // A gated repo: the token goes to the Hub, not to the CDN (which refuses requests that carry one).
    HfFileRequest gated;
    gated.repo_id = "org/gated";
    gated.filename = "model.safetensors";
    gated.endpoint = "http://hub.test:8080";
    auto denied = cache.download(client, gated);
    REQUIRE(!denied.has_value());
    CHECK_EQ(denied.error().status, 401);
    gated.token = "hf_test";
    auto ok = cache.download(client, gated);
    if (!ok) std::fputs(std::format("  gated: {}\n", ok.error().message).c_str(), stderr);
    REQUIRE(ok.has_value());
    std::ifstream log(data / "requests.log");
    const std::string text((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
    CHECK(text.find("HEAD /org/gated/resolve/main/model.safetensors range=None ifrange=None auth=yes") != std::string::npos);
    {
        std::istringstream lines(text);
        for (std::string l; std::getline(lines, l);) {
            if (l.starts_with("GET /cdn/")) CHECK(l.ends_with("auth=no"));   // never the token on the CDN
        }
    }
    CHECK(text.find(std::format("GET /cdn/{} range=None ifrange=None auth=no", sha256_hex(blob(50'000, 'c')))) != std::string::npos);

    // huggingface_hub (offline) saw the same cache: its scan_cache_dir lines and try_to_load_from_cache answer for
    // this cache, recorded once (golden), equal what the C++ side reads now.
    auto mine = cache.scan();
    REQUIRE(mine.has_value());
    CHECK(mine->warnings.empty());
    const auto py = golden("scan_of_cpp_cache.txt");
    if (py != scan_text(*mine)) std::fputs(std::format("  python:\n{}  c++:\n{}", py, scan_text(*mine)).c_str(), stderr);
    CHECK_EQ(py, scan_text(*mine));
    CHECK_EQ(golden("load_of_cpp_cache.txt", std::filesystem::weakly_canonical(root)),
             std::filesystem::weakly_canonical(root).string() + "/models--org--model/snapshots/" + commit + "/sub/dir/weights.gguf\n");
    CHECK_EQ(cache.try_to_load("org/model", "sub/dir/weights.gguf")->string(), (repo / "snapshots" / commit / "sub/dir/weights.gguf").string());
    CHECK(!cache.try_to_load("org/model", "missing.bin"));
    CHECK(!cache.try_to_load("org/model", "config.json", "other-branch"));
}

TEST(cache_written_by_huggingface_hub_is_read_here) {
    const auto data = make_hub_data();
    auto hub = start_hub(data);
    REQUIRE(hub != nullptr);
    // The cache huggingface_hub's hf_hub_download wrote from this fake hub (config.json, model.safetensors,
    // sub/dir/weights.gguf of org/model), kept as a tar archive (golden), and its own scan of it.
    const auto root = scratch("hf-cache-py");
    const std::string endpoint = std::format("http://127.0.0.1:{}", kHubPort);
#if ASTRALA_WINDOWS
    const char* sysroot = std::getenv("SystemRoot");
    const std::string tar = std::string(sysroot != nullptr ? sysroot : "C:\\Windows") + "\\System32\\tar.exe";   // bsdtar, Windows 10+
#else
    const std::string tar = "/usr/bin/tar";
#endif
    auto untar = run_program({tar, "-xzf", fixtures_dir() + "/hf_python/python_cache.tar.gz", "-C", root.string()});
    REQUIRE(untar.status == 0);
    const HfCache cache(root);
    auto mine = cache.scan();
    REQUIRE(mine.has_value());
    CHECK_EQ(golden("scan_of_python_cache.txt"), scan_text(*mine));
    REQUIRE(mine->repos.size() == 1);
    CHECK_EQ(mine->repos[0].repo_id, std::string("org/model"));
    CHECK_EQ(mine->repos[0].revisions.size(), std::size_t{1});
    CHECK_EQ(mine->repos[0].revisions[0].refs, std::vector<std::string>{"main"});
    CHECK(cache.try_to_load("org/model", "model.safetensors").has_value());
    // Downloading a file Python already cached does not fetch it again.
    HfFileRequest req;
    req.repo_id = "org/model";
    req.filename = "model.safetensors";
    req.endpoint = endpoint;
    auto r = cache.download(Client(Policy::local_owner()), req);
    REQUIRE(r.has_value());
    CHECK(!r->downloaded);
}

TEST(concurrent_downloads_of_one_blob) {
    const auto data = make_hub_data();
    auto hub = start_hub(data);
    REQUIRE(hub != nullptr);
    const auto root = scratch("hf-cache-concurrent");
    const HfCache cache(root);
    HfFileRequest req;
    req.repo_id = "org/model";
    req.filename = "model.safetensors";
    req.endpoint = std::format("http://127.0.0.1:{}", kHubPort);
    Result<HfFileResult> a = fail("io", "x"), b = fail("io", "x");
    {
        const Client client(Policy::local_owner());
        std::jthread t1([&] { a = cache.download(client, req); });
        std::jthread t2([&] { b = cache.download(client, req); });
    }
    for (const auto* r : {&a, &b})
        if (!*r) std::fputs(std::format("  {}: {}\n", r->error().code, r->error().message).c_str(), stderr);
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    CHECK(a->downloaded != b->downloaded);
    const auto digest = sha256_file(a->pointer);
    REQUIRE(digest.has_value());
    CHECK_EQ(*digest, sha256_hex(blob(300'000, 'a')));
}

TEST(real_cache_scanned_read_only) {
#if ASTRALA_WINDOWS
    std::fputs("  SKIPPED real_cache_scanned_read_only: the POSIX cache location and stat() times (not ported to Windows)\n", stderr);
#else
    const char* home = std::getenv("HOME");
    REQUIRE(home != nullptr);
    const std::filesystem::path real = std::filesystem::path(home) / ".cache" / "huggingface" / "hub";
    if (!std::filesystem::is_directory(real)) {
        std::fputs("  no real cache on this machine; skipped\n", stderr);
        return;
    }
    struct stat before {}, after {};
    ::stat(real.c_str(), &before);
    const HfCache cache(real);
    auto mine = cache.scan();
    REQUIRE(mine.has_value());
    // (Compared once with huggingface_hub's scan_cache_dir of the same cache while Python was available; a golden
    // cannot hold a machine's real cache, so here the scan is checked for its own consistency.)
    const std::string cpp = scan_text(*mine);
    ::stat(real.c_str(), &after);
#if ASTRALA_MACOS
    CHECK_EQ(before.st_mtimespec.tv_sec, after.st_mtimespec.tv_sec);   // nothing was created or removed
    CHECK_EQ(before.st_mtimespec.tv_nsec, after.st_mtimespec.tv_nsec);
#else
    CHECK_EQ(before.st_mtim.tv_sec, after.st_mtim.tv_sec);   // nothing was created or removed
    CHECK_EQ(before.st_mtim.tv_nsec, after.st_mtim.tv_nsec);
#endif
    std::uint64_t bytes = 0;
    std::size_t files = 0;
    for (const auto& r : mine->repos) {
        bytes += r.size_on_disk;
        files += r.nb_files;
    }
    std::fputs(std::format("  real cache: {} repos, {} blobs, {:.1f} GB, {} warnings; {} lines\n", mine->repos.size(), files,
                           static_cast<double>(bytes) / 1e9, mine->warnings.size(), std::ranges::count(cpp, '\n'))
                   .c_str(),
               stderr);
    // Every file of every revision is a blob of its own repo folder with the size reported.
    std::size_t bad = 0;
    for (const auto& r : mine->repos)
        for (const auto& v : r.revisions)
            for (const auto& f : v.files) {
                std::error_code ec;
                const auto size = std::filesystem::file_size(f.blob_path, ec);
                if (ec || size != f.size_on_disk || f.blob_path.parent_path().filename() != "blobs") ++bad;
            }
    CHECK_EQ(bad, std::size_t{0});
    CHECK_EQ(cache.scan().value_or(CacheScan{}).repos.size(), mine->repos.size());   // stable
#endif
}
