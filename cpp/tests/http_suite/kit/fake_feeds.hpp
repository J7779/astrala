// Test kit (NP-08): the loopback stand-ins for the owner's update server and for the package / release indexes.
//
// FakeFeed — tests/appupdate_fake_feed.py:
//   FakeFeed feed;                                   // its own Ed25519 key pair, any free port
//   feed.publish({.version = "99.1.0"});             // signs and serves /feed.json; returns the unsigned feed
//   feed.env()                                       // ASTRALA_UPDATE_URL / ASTRALA_UPDATE_PUBKEY for a Server
//   feed.feed_requests()                             // the recorded GETs of /feed.json ({"path", "headers"})
//   Paths: /feed.json, /redirect-foreign, /redirect-private, /big (300 KB), /status/<code>.
//
// FakeIndex — tests/engines_fake_index.py: /pypi/<name>/json, /simple/<name>/, /files/<file>,
//   /gh/repos/<owner>/<repo>/releases (llama.cpp: tar.gz with a llama-server shell script). Package "ddgs" in
//   1.0.0, 2.0.0, 3.0.0 (3.0.0 raises ImportError on import). Wheels are real zip files (deflate), archives real
//   tar.gz files.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "kit/fake_http.hpp"
#include "kit/test_crypto.hpp"

namespace astrala::kit {

// appupdate.platform_key(): "macos-arm64" on this machine.
[[nodiscard]] std::string platform_key();

struct FeedOptions {
    std::string version = "99.1.0";
    std::string notes = "Faster model loading.\n- Fixes";
    bool critical = false;
    std::string platform;                 // default platform_key()
    std::string minimum_os;
    std::string sha;                      // empty = "ab" * 32
    Json extra = Json::object();          // **extra
};

class FakeFeed {
public:
    FakeFeed();
    ~FakeFeed();
    FakeFeed(const FakeFeed&) = delete;
    FakeFeed& operator=(const FakeFeed&) = delete;

    Json publish(FeedOptions o = {});
    void set_body(std::string raw);                      // feed.body = ... (serve anything as /feed.json)
    [[nodiscard]] std::string body() const;              // what /feed.json serves now (feed.body)
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> env(std::string_view path = "/feed.json") const;
    [[nodiscard]] std::vector<Json> requests() const;
    [[nodiscard]] std::vector<Json> feed_requests() const;
    [[nodiscard]] std::string base() const { return server_->base(); }
    [[nodiscard]] std::string pub() const { return key_.public_base64(); }
    [[nodiscard]] const Ed25519Key& key() const noexcept { return key_; }
    void stop();

private:
    struct State;
    Ed25519Key key_;
    std::unique_ptr<State> st_;
    std::unique_ptr<FakeHttpServer> server_;
};

inline constexpr std::string_view FAKE_INDEX_PKG = "ddgs";
inline const std::vector<std::string> FAKE_INDEX_VERSIONS{"1.0.0", "2.0.0", "3.0.0"};
inline constexpr std::string_view FAKE_INDEX_BROKEN = "3.0.0";
inline const std::vector<std::string> LLAMA_TAGS{"b7001", "b7000"};

class FakeIndex {
public:
    FakeIndex();
    ~FakeIndex();
    FakeIndex(const FakeIndex&) = delete;
    FakeIndex& operator=(const FakeIndex&) = delete;
    [[nodiscard]] std::string base() const { return server_->base(); }
    [[nodiscard]] std::uint16_t port() const { return server_->port(); }
    [[nodiscard]] const std::map<std::string, std::string>& files() const noexcept { return files_; }
    [[nodiscard]] const Json& llama() const noexcept { return llama_; }
    void stop();

private:
    std::map<std::string, std::string> files_;               // filename -> bytes (read-only after construction)
    std::map<std::string, std::vector<std::string>> releases_;
    Json llama_ = Json::array();
    std::unique_ptr<FakeHttpServer> server_;
};

// Archive writers (also used by the kit's tests): a zip with deflated members, a gzip'd ustar tar.
struct ArchiveMember {
    std::string name, data;
    unsigned mode = 0644;
};
[[nodiscard]] std::string make_zip(const std::vector<ArchiveMember>& members);
[[nodiscard]] std::string make_tar_gz(const std::vector<ArchiveMember>& members);
// A wheel of `name` `version` (engines_fake_index.wheel): {filename, bytes}.
[[nodiscard]] std::pair<std::string, std::string> make_wheel(std::string_view name, std::string_view version, bool broken);
// llama_archive(tag): {filename, bytes}.
[[nodiscard]] std::pair<std::string, std::string> make_llama_archive(std::string_view tag);

}   // namespace astrala::kit
