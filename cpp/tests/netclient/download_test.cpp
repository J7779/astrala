// Downloads (astrala/hub.py resumable downloads and Job progress): resume after kill -9 of the server mid-file,
// partials that survive failure, corrupted partials, ETag change between attempts, disk full through the hook,
// stalls with automatic retry, cancel, containment below the root, two downloads of one file at once.
#include <fstream>
#include <string>
#include <thread>

#include "astrala/netclient/download.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace nt;
using astrala::Result;
using astrala::fail;

namespace {

constexpr std::uint16_t kHubPort = 18180;
constexpr std::uint16_t kRawPort = 18182;

std::string pattern(std::size_t n, unsigned seed) {
    std::string s(n, '\0');
    std::uint32_t x = seed * 2654435761u + 1;
    for (auto& c : s) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        c = static_cast<char>(x & 0xff);
    }
    return s;
}

void write_file(const std::filesystem::path& p, const std::string& data) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << data;
}

std::string read_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string read_log(const std::filesystem::path& data) { return read_file(data / "requests.log"); }

std::unique_ptr<Child> start_hub(const std::filesystem::path& data, int rate = 0, const std::string& salt = "") {
    auto c = std::make_unique<Child>(std::vector<std::string>{fake_hub_program(), std::to_string(kHubPort),
                                                              data.string(), std::to_string(rate), salt});
    if (!wait_port(kHubPort)) return nullptr;
    return c;
}

Client local_client() { return Client(Policy::local_owner()); }

DownloadOptions options(const std::filesystem::path& root, const std::string& name) {
    DownloadOptions o;
    o.url = std::format("http://127.0.0.1:{}/files/{}", kHubPort, name);
    o.root = root;
    o.relative = std::filesystem::path("sub") / name;
    o.backoff_initial = 100ms;
    o.backoff_max = 400ms;
    return o;
}

}   // namespace

TEST(download_plain_file_with_checksum) {
    const auto data = scratch("dl-plain-data");
    const auto root = scratch("dl-plain-root");
    const std::string body = pattern(3'000'000, 1);
    write_file(data / "files" / "data.bin", body);
    auto hub = start_hub(data);
    REQUIRE(hub != nullptr);
    auto o = options(root, "data.bin");
    o.expected_sha256 = sha256_hex(body);
    o.expected_size = body.size();
    int reports = 0;
    o.progress_interval = 0ms;
    o.on_progress = [&](const DownloadProgress& p) {
        ++reports;
        CHECK(p.bytes <= body.size());
    };
    auto r = download_file(local_client(), o);
    if (!r) std::fputs(std::format("  {}\n", r.error().message).c_str(), stderr);
    REQUIRE(r.has_value());
    CHECK_EQ(r->size, body.size());
    CHECK_EQ(r->sha256, sha256_hex(body));
    CHECK_EQ(read_file(root / "sub" / "data.bin"), body);
    CHECK(!std::filesystem::exists(root / "sub" / "data.bin.incomplete"));
    CHECK(!std::filesystem::exists(root / "sub" / "data.bin.incomplete.meta"));
    CHECK(reports > 1);
    CHECK_EQ(r->etag, sha256_hex(body).substr(0, 16));
    // HTTP errors are final (no retries).
    auto missing = options(root, "nope.bin");
    auto e = download_file(local_client(), missing);
    REQUIRE(!e.has_value());
    CHECK_EQ(e.error().code, std::string("http"));
}

TEST(download_resumes_after_kill_9_of_the_server) {
    const auto data = scratch("dl-kill-data");
    const auto root = scratch("dl-kill-root");
    const std::string body = pattern(3'000'000, 2);
    write_file(data / "files" / "big.bin", body);
    auto hub = start_hub(data, 1'000'000);   // ~1 MB/s: about 3 s for the file
    REQUIRE(hub != nullptr);
    auto o = options(root, "big.bin");
    o.expected_sha256 = sha256_hex(body);
    o.max_attempts = 8;
    o.backoff_initial = 300ms;
    std::atomic<std::uint64_t> seen{0};
    o.progress_interval = 0ms;
    o.on_progress = [&](const DownloadProgress& p) { seen = p.bytes; };
    Result<DownloadResult> r = fail("io", "not run");
    {
        std::jthread worker([&] { r = download_file(local_client(), o); });
        const auto until = std::chrono::steady_clock::now() + 10s;
        while (seen.load() < 1'000'000 && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(10ms);
        CHECK(seen.load() >= 1'000'000);
        hub->kill();   // SIGKILL mid-file
        CHECK(std::filesystem::exists(root / "sub" / "big.bin.incomplete"));
        hub = start_hub(data, 4'000'000);
        REQUIRE(hub != nullptr);
    }
    if (!r) std::fputs(std::format("  {}\n", r.error().message).c_str(), stderr);
    REQUIRE(r.has_value());
    CHECK(r->attempts >= 2);
    CHECK_EQ(read_file(root / "sub" / "big.bin"), body);
    const auto log = read_log(data);
    CHECK(log.find("range=bytes=") != std::string::npos);                        // resumed with Range ...
    CHECK(log.find(std::format("ifrange=\"{}\"", sha256_hex(body).substr(0, 16))) != std::string::npos);   // ... and If-Range
}

TEST(partial_survives_a_failed_download_and_is_resumed_later) {
    const auto data = scratch("dl-partial-data");
    const auto root = scratch("dl-partial-root");
    const std::string body = pattern(2'000'000, 3);
    write_file(data / "files" / "p.bin", body);
    {
        auto hub = start_hub(data, 1'000'000);
        REQUIRE(hub != nullptr);
        auto o = options(root, "p.bin");
        o.max_attempts = 1;
        std::stop_source stop;
        o.progress_interval = 0ms;
        o.on_progress = [&](const DownloadProgress& p) {
            if (p.bytes > 500'000) stop.request_stop();
        };
        auto r = download_file(local_client(), o, stop.get_token());
        REQUIRE(!r.has_value());
        CHECK_EQ(r.error().code, std::string("cancelled"));
    }
    const auto partial = root / "sub" / "p.bin.incomplete";
    REQUIRE(std::filesystem::exists(partial));
    const auto kept = std::filesystem::file_size(partial);
    CHECK(kept > 500'000);
    CHECK(std::filesystem::exists(root / "sub" / "p.bin.incomplete.meta"));
    auto hub = start_hub(data);
    REQUIRE(hub != nullptr);
    auto o = options(root, "p.bin");
    o.expected_sha256 = sha256_hex(body);
    auto r = download_file(local_client(), o);
    REQUIRE(r.has_value());
    CHECK_EQ(r->resumed_bytes, kept);
    CHECK_EQ(read_file(root / "sub" / "p.bin"), body);
}

TEST(corrupted_partial_is_detected_and_discarded) {
    const auto data = scratch("dl-corrupt-data");
    const auto root = scratch("dl-corrupt-root");
    const std::string body = pattern(500'000, 4);
    write_file(data / "files" / "c.bin", body);
    auto hub = start_hub(data);
    REQUIRE(hub != nullptr);
    write_file(root / "sub" / "c.bin.incomplete", std::string(1000, 'Z'));   // garbage where the start should be
    write_file(root / "sub" / "c.bin.incomplete.meta", std::format("\"{}\"\n", sha256_hex(body).substr(0, 16)));
    auto o = options(root, "c.bin");
    o.expected_sha256 = sha256_hex(body);
    auto r = download_file(local_client(), o);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("checksum"));
    CHECK(!std::filesystem::exists(root / "sub" / "c.bin.incomplete"));
    CHECK(!std::filesystem::exists(root / "sub" / "c.bin"));
    auto again = download_file(local_client(), o);
    REQUIRE(again.has_value());
    CHECK_EQ(read_file(root / "sub" / "c.bin"), body);
    // A partial larger than the expected size starts over.
    write_file(root / "sub" / "d.bin.incomplete", std::string(600'000, 'Y'));
    write_file(data / "files" / "d.bin", body);
    auto od = options(root, "d.bin");
    od.expected_size = body.size();
    auto rd = download_file(local_client(), od);
    REQUIRE(rd.has_value());
    CHECK_EQ(rd->resumed_bytes, std::uint64_t{0});
    CHECK_EQ(read_file(root / "sub" / "d.bin"), body);
}

TEST(etag_change_between_attempts_restarts_the_file) {
    const auto data = scratch("dl-etag-data");
    const auto root = scratch("dl-etag-root");
    const std::string v1 = pattern(1'500'000, 5);
    const std::string v2 = pattern(1'500'000, 6);
    write_file(data / "files" / "e.bin", v1);
    {
        auto hub = start_hub(data, 1'000'000);
        REQUIRE(hub != nullptr);
        auto o = options(root, "e.bin");
        o.max_attempts = 1;
        std::stop_source stop;
        o.progress_interval = 0ms;
        o.on_progress = [&](const DownloadProgress& p) {
            if (p.bytes > 400'000) stop.request_stop();
        };
        REQUIRE(!download_file(local_client(), o, stop.get_token()).has_value());
    }
    REQUIRE(std::filesystem::file_size(root / "sub" / "e.bin.incomplete") > 400'000);
    write_file(data / "files" / "e.bin", v2);   // the file changed on the server (new ETag)
    std::filesystem::remove(data / "requests.log");
    auto hub = start_hub(data, 0, "v2");
    REQUIRE(hub != nullptr);
    auto r = download_file(local_client(), options(root, "e.bin"));
    REQUIRE(r.has_value());
    CHECK_EQ(read_file(root / "sub" / "e.bin"), v2);   // never a stitched v1 + v2 file
    CHECK_EQ(r->resumed_bytes, std::uint64_t{0});
    CHECK(read_log(data).find("ifrange=\"") != std::string::npos);
}

TEST(disk_full_through_the_hook) {
    const auto data = scratch("dl-space-data");
    const auto root = scratch("dl-space-root");
    const std::string body = pattern(200'000, 7);
    write_file(data / "files" / "s.bin", body);
    auto hub = start_hub(data);
    REQUIRE(hub != nullptr);
    auto o = options(root, "s.bin");
    std::uint64_t asked = 0;
    o.check_free_space = [&](const std::filesystem::path&, std::uint64_t needed) -> astrala::Status {
        asked = needed;
        return astrala::fail("space", "Not enough free disk space.");
    };
    auto r = download_file(local_client(), o);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("space"));
    CHECK_EQ(asked, std::uint64_t{body.size()});
    CHECK(!std::filesystem::exists(root / "sub" / "s.bin"));
    o.expected_size = body.size();   // known up front: refused before the request
    std::filesystem::remove(data / "requests.log");
    r = download_file(local_client(), o);
    REQUIRE(!r.has_value());
    CHECK(!std::filesystem::exists(data / "requests.log"));
}

TEST(writes_stay_inside_the_root) {
    const auto root = scratch("dl-contain-root");
    const auto elsewhere = scratch("dl-contain-elsewhere");
    for (const char* rel : {"../x.bin", "/tmp/x.bin", "a/../../b.bin", "a/./b.bin", ""}) {
        DownloadOptions o;
        o.url = "http://127.0.0.1:1/x";
        o.root = root;
        o.relative = rel;
        auto r = download_file(local_client(), o);
        REQUIRE(!r.has_value());
        CHECK_EQ(r.error().code, std::string("blocked"));
    }
    std::filesystem::create_directory_symlink(elsewhere, root / "link");
    DownloadOptions o;
    o.url = "http://127.0.0.1:1/x";
    o.root = root;
    o.relative = "link/file.bin";
    auto r = download_file(local_client(), o);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("blocked"));
    CHECK(std::filesystem::is_empty(elsewhere));
    // A symlink planted where the partial goes is not followed.
    std::filesystem::create_directories(root / "d");
    std::filesystem::create_symlink(elsewhere / "victim", root / "d" / "f.bin.incomplete");
    o.relative = "d/f.bin";
    r = download_file(local_client(), o);
    REQUIRE(!r.has_value());
    CHECK(!std::filesystem::exists(elsewhere / "victim"));
}

TEST(stall_is_retried_automatically) {
    const std::string body = pattern(300'000, 8);
    std::atomic<int> conns{0};
    RawServer server(kRawPort, [&](Conn& c) {
        auto raw = c.read_request();
        if (raw.empty()) return;
        const int n = conns.fetch_add(1);
        if (n == 0) {   // first connection: 100 bytes, then 0 bytes/s
            c.send(std::format("HTTP/1.1 200 OK\r\nETag: \"s1\"\r\nContent-Length: {}\r\n\r\n", body.size()));
            c.send(body.substr(0, 100));
            c.pause(10s);
            return;
        }
        const auto req = parse_request(raw);
        std::size_t start = 0;
        if (req.headers.contains("range")) start = std::stoul(req.headers.at("range").substr(6));
        c.send(std::format("HTTP/1.1 206 Partial Content\r\nETag: \"s1\"\r\nContent-Range: bytes {}-{}/{}\r\nContent-Length: {}\r\n\r\n", start,
                           body.size() - 1, body.size(), body.size() - start) +
               body.substr(start));
    });
    const auto root = scratch("dl-stall-root");
    DownloadOptions o;
    o.url = std::format("http://127.0.0.1:{}/f", kRawPort);
    o.root = root;
    o.relative = "f.bin";
    o.stall = {1, 400ms};
    o.backoff_initial = 50ms;
    o.expected_sha256 = sha256_hex(body);
    const auto t0 = std::chrono::steady_clock::now();
    auto r = download_file(local_client(), o);
    REQUIRE(r.has_value());
    CHECK_EQ(r->attempts, 2);
    CHECK(std::chrono::steady_clock::now() - t0 < 3s);
    CHECK_EQ(read_file(root / "f.bin"), body);
}

TEST(download_cancel_is_prompt) {
    RawServer server(kRawPort, [](Conn& c) {
        if (c.read_request().empty()) return;
        c.send("HTTP/1.1 200 OK\r\nContent-Length: 100000000\r\n\r\nxx");
        c.pause(10s);
    });
    const auto root = scratch("dl-cancel-root");
    DownloadOptions o;
    o.url = std::format("http://127.0.0.1:{}/f", kRawPort);
    o.root = root;
    o.relative = "f.bin";
    std::stop_source stop;
    std::jthread t([&] {
        std::this_thread::sleep_for(200ms);
        stop.request_stop();
    });
    const auto t0 = std::chrono::steady_clock::now();
    auto r = download_file(local_client(), o, stop.get_token());
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("cancelled"));
    CHECK(std::chrono::steady_clock::now() - t0 < 400ms);
    CHECK(std::filesystem::exists(root / "f.bin.incomplete"));
}

TEST(two_downloads_of_one_file_do_not_interleave) {
    const auto data = scratch("dl-twice-data");
    const auto root = scratch("dl-twice-root");
    const std::string body = pattern(1'000'000, 9);
    write_file(data / "files" / "t.bin", body);
    auto hub = start_hub(data, 4'000'000);
    REQUIRE(hub != nullptr);
    Result<DownloadResult> a = fail("io", "x"), b = fail("io", "x");
    {
        auto o = options(root, "t.bin");
        o.expected_sha256 = sha256_hex(body);
        std::jthread t1([&] { a = download_file(local_client(), o); });
        std::jthread t2([&] { b = download_file(local_client(), o); });
    }
    for (const auto* r : {&a, &b})
        if (!*r) std::fputs(std::format("  {}: {}\n", r->error().code, r->error().message).c_str(), stderr);
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    CHECK(a->already_present != b->already_present);   // one fetched it, the other waited and found it
    CHECK_EQ(read_file(root / "sub" / "t.bin"), body);
}
