// Fetch-time refusal of the parser-confusion shapes of .test-data/pentest/p8_ssrf.py, pinned on what the netclient
// really connects to. The sources are written straight into kb_sources (as a row added by Python before the
// add-time check, or accepted at add time like "http://127.0.0.1:P\@example.com/") so that only the fetch path
// decides. The fake resolver answers every name with a public address (localhost names and *.nip.io with
// 127.0.0.1, as real DNS would); the netclient test seam records every address it was about to connect to and
// sends it to a closed loopback port, so nothing leaves the machine. A listener on 127.0.0.1:18854 must never be
// reached, no recorded connection may be to a non-public address, and every such source must end in "error".
#include <atomic>
#include <filesystem>
#include <mutex>
#include <thread>

#include "astrala/db/database.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/netclient/guard.hpp"
#include "sock.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_knowledge;
namespace stdfs = std::filesystem;

namespace {

constexpr std::uint16_t kListen = 18854;
constexpr std::uint16_t kClosed = 18855;

class Listener {
public:
    Listener() {
        fd_ = testsock::listen_loopback(kListen, 8, ok_);
        t_ = std::jthread([this](std::stop_token st) {
            while (!st.stop_requested()) {
                if (!testsock::readable(fd_, 50)) continue;
                const testsock::Sock c = testsock::accept(fd_);
                if (c == testsock::kNone) continue;
                ++hits;
                static constexpr std::string_view kReply = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 6\r\nConnection: close\r\n\r\nsecret";
                (void)testsock::send(c, kReply.data(), kReply.size());
                testsock::close(c);
            }
        });
    }
    ~Listener() {
        t_.request_stop();
        t_.join();
        testsock::close(fd_);
    }
    bool ok() const { return ok_; }
    std::atomic<int> hits{0};

private:
    testsock::Sock fd_ = testsock::kNone;
    bool ok_ = false;
    std::jthread t_;
};

class Dns final : public netclient::Resolver {
public:
    Result<std::vector<netclient::IpAddress>> resolve(std::string_view host, std::uint16_t, const netclient::ResolveContext&) override {
        {
            const std::lock_guard l(mu);
            asked.emplace_back(host);
        }
        std::string h(host);
        for (auto& ch : h) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (h.starts_with("localhost") || h.ends_with(".nip.io") || h.ends_with(".localhost") || h == "localtest.me")
            return std::vector<netclient::IpAddress>{*netclient::parse_ip("127.0.0.1")};
        return std::vector<netclient::IpAddress>{*netclient::parse_ip("93.184.216.34")};
    }
    std::mutex mu;
    std::vector<std::string> asked;
};

}   // namespace

TEST(parser_confusion_urls_are_refused_where_the_netclient_connects) {
    const stdfs::path dir = stdfs::path(ASTRALA_APP_SCRATCH) / "urlfetch";
    std::error_code ec;
    stdfs::remove_all(dir, ec);
    stdfs::create_directories(dir);
    Listener site;
    REQUIRE(site.ok());
    auto db = db::Database::open(dir / "kb.db");
    REQUIRE(db.has_value());
    REQUIRE(db->script("CREATE TABLE IF NOT EXISTS kb_sources (\n  id TEXT PRIMARY KEY, kb_id TEXT NOT NULL, kind TEXT NOT NULL, ref TEXT, title TEXT,\n"
                       "  status TEXT, chunks INTEGER DEFAULT 0, bytes INTEGER DEFAULT 0, error TEXT, updated REAL\n);\n"
                       "CREATE TABLE IF NOT EXISTS kb_chunks (\n  id INTEGER PRIMARY KEY AUTOINCREMENT, kb_id TEXT NOT NULL, source_id TEXT NOT NULL, title TEXT, locator TEXT,\n"
                       "  ord INTEGER, text TEXT NOT NULL, emb BLOB\n);\n")
                .has_value());
    auto dns = std::make_shared<Dns>();
    auto connected = std::make_shared<std::vector<std::string>>();
    auto cmu = std::make_shared<std::mutex>();
    EmbeddingsService emb(folder_embedding_models(dir / "nomodels"), nullptr);
    KnowledgeOptions opt;
    opt.guard_urls = true;   // server mode
    opt.kb_files = dir / "kbfiles";
    opt.data_dir = dir / "nodata";
    opt.extractor = ASTRALA_KB_FAKE_EXTRACT_BIN;
    opt.work_dir = dir / "work";
    opt.client.resolver = dns;
    opt.client.test.connect_override = [connected, cmu](const netclient::IpAddress& ip, std::uint16_t port) -> std::optional<netclient::Endpoint> {
        const std::lock_guard l(*cmu);
        connected->push_back(std::format("{}:{}", ip.to_string(), port));
        return netclient::Endpoint{*netclient::parse_ip("127.0.0.1"), kClosed};
    };
    KnowledgeStore store(nullptr, *db, emb, opt);
    const std::string P = std::to_string(kListen);
    const std::vector<std::string> shapes = {
        "http://127.0.0.1:" + P + "\\@example.com/p", "http://example.com@127.0.0.1:" + P + "/n", "http://127.0.0.1:" + P + "#@example.com/o",
        "http://①②⑦.⓪.⓪.①:" + P + "/q",             "http://127.0.0.1%2509:" + P + "/r",       "HTTP://LOCALHOST:" + P + "/s",
        "http://localhost.:" + P + "/t",              "//127.0.0.1:" + P + "/u",                  " http://127.0.0.1:" + P + "/v",
        "http://127.0.0.1:" + P + "/w\r\nX: y",       "http://127.1:" + P + "/c",                 "http://0x7f000001:" + P + "/d",
        "http://2130706433:" + P + "/e",              "http://017700000001:" + P + "/f",          "http://[::ffff:127.0.0.1]:" + P + "/h",
        "http://[::ffff:7f00:1]:" + P + "/i",         "http://0:" + P + "/k",                     "http://127.0.0.1.nip.io:" + P + "/l",
        "http://localtest.me:" + P + "/m",            "http://[::1]:" + P + "/g",                 "http://0.0.0.0:" + P + "/j"};
    const std::string kb_id = "kburlfetch01";
    for (std::size_t i = 0; i < shapes.size(); ++i)
        REQUIRE(db->execute("INSERT INTO kb_sources (id, kb_id, kind, ref, title, status, updated) VALUES (?,?,'url',?,'x','pending',?)",
                            {db::Value(std::format("src{:03}", i)), db::Value(kb_id), db::Value(shapes[i]), db::Value(static_cast<double>(i))})
                    .has_value());
    (void)store.start_index(Json::object({{"id", kb_id}, {"name", "U"}, {"retrieval", "bm25"}}), std::nullopt);
    store.wait(kb_id);
    auto srcs = store.sources(kb_id);
    REQUIRE(srcs.has_value());
    CHECK_EQ(srcs->size(), shapes.size());
    for (const auto& s : srcs->items()) {
        const bool refused = s["status"].str() == "error" && s["chunks"].int_or(-1) == 0;
        if (!refused) std::fprintf(stderr, "  not refused: %s\n", s.dump().c_str());
        CHECK(refused);
    }
    CHECK_EQ(site.hits.load(), 0);
    {
        const std::lock_guard l(*cmu);
        for (const auto& c : *connected) {
            // only the public answer may ever be connected to (e.g. "example.com" for the "\@" shape, which the
            // netclient then refuses on its own rules or which reaches the closed port)
            if (!c.starts_with("93.184.216.34:")) std::fprintf(stderr, "  connected to %s\n", c.c_str());
            CHECK(c.starts_with("93.184.216.34:"));
        }
        std::fprintf(stderr, "  %zu shapes refused at fetch; %zu connection attempts, all to the public answer; names asked: %zu\n", shapes.size(),
                     connected->size(), dns->asked.size());
    }
}
