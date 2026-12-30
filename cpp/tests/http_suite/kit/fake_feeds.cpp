// Test kit: ports of tests/appupdate_fake_feed.py (FakeFeed) and tests/engines_fake_index.py (FakeIndex), with
// the zip / tar.gz writers they need (zlib from the SDK).
#include "kit/fake_feeds.hpp"

#if !ASTRALA_WINDOWS
#include <sys/utsname.h>
#endif
#define ZLIB_CONST
#include <zlib.h>

#include <format>
#include <mutex>
#include <stdexcept>

#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/update_feed.hpp"

namespace astrala::kit {

std::string platform_key() {
#if ASTRALA_WINDOWS
    std::string arch = "x86_64";   // the Windows build is x86-64 only
#else
    utsname u{};
    std::string arch = ::uname(&u) == 0 ? std::string(u.machine) : "arm64";
#endif
    for (char& c : arch) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (arch == "x86_64" || arch == "amd64") arch = "x64";
    if (arch == "aarch64") arch = "arm64";
#if ASTRALA_WINDOWS
    return "windows-" + arch;
#else
    return "macos-" + arch;
#endif
}

// --------------------------------------------------------------------------------------------------- archives
namespace {
std::string deflate_raw(std::string_view in, int window_bits) {
    z_stream z{};
    if (deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        throw std::runtime_error("deflateInit2 failed");
    std::string out(deflateBound(&z, static_cast<uLong>(in.size())) + 64, '\0');
    z.next_in = reinterpret_cast<const Bytef*>(in.data());
    z.avail_in = static_cast<uInt>(in.size());
    z.next_out = reinterpret_cast<Bytef*>(out.data());
    z.avail_out = static_cast<uInt>(out.size());
    const int rc = deflate(&z, Z_FINISH);
    out.resize(z.total_out);
    deflateEnd(&z);
    if (rc != Z_STREAM_END) throw std::runtime_error("deflate failed");
    return out;
}
void le(std::string& o, std::uint32_t v, int n) {
    for (int i = 0; i < n; ++i) o.push_back(static_cast<char>((v >> (8 * i)) & 0xffu));
}
std::uint32_t crc(std::string_view d) {
    return static_cast<std::uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(d.data()), static_cast<uInt>(d.size())));
}
std::string record_hash(std::string_view data) { return "sha256=" + b64url(sha256_raw(data)); }
}   // namespace

std::string make_zip(const std::vector<ArchiveMember>& members) {
    std::string out, central;
    for (const auto& m : members) {
        const std::string comp = deflate_raw(m.data, -15);
        const auto offset = static_cast<std::uint32_t>(out.size());
        const std::uint32_t c = crc(m.data);
        auto head = [&](std::string& o, bool central_entry) {
            le(o, central_entry ? 0x02014b50u : 0x04034b50u, 4);
            if (central_entry) le(o, 20, 2);   // made by
            le(o, 20, 2);                      // needed
            le(o, 0, 2);                       // flags
            le(o, 8, 2);                       // deflate
            le(o, 0, 2);                       // time
            le(o, 0x21, 2);                    // date 1980-01-01
            le(o, c, 4);
            le(o, static_cast<std::uint32_t>(comp.size()), 4);
            le(o, static_cast<std::uint32_t>(m.data.size()), 4);
            le(o, static_cast<std::uint32_t>(m.name.size()), 2);
            le(o, 0, 2);   // extra
            if (central_entry) {
                le(o, 0, 2);   // comment
                le(o, 0, 2);   // disk
                le(o, 0, 2);   // internal attrs
                le(o, (0100000u | m.mode) << 16, 4);
                le(o, offset, 4);
            }
            o += m.name;
        };
        head(out, false);
        out += comp;
        head(central, true);
    }
    const auto cd_offset = static_cast<std::uint32_t>(out.size());
    out += central;
    le(out, 0x06054b50u, 4);
    le(out, 0, 2);
    le(out, 0, 2);
    le(out, static_cast<std::uint32_t>(members.size()), 2);
    le(out, static_cast<std::uint32_t>(members.size()), 2);
    le(out, static_cast<std::uint32_t>(central.size()), 4);
    le(out, cd_offset, 4);
    le(out, 0, 2);
    return out;
}

std::string make_tar_gz(const std::vector<ArchiveMember>& members) {
    std::string tar;
    for (const auto& m : members) {
        if (m.name.size() >= 100) throw std::runtime_error("tar name too long");
        std::string h(512, '\0');
        auto put = [&](std::size_t at, std::string_view s) { h.replace(at, s.size(), s); };
        put(0, m.name);
        put(100, std::format("{:07o}", m.mode));
        put(108, "0000000");
        put(116, "0000000");
        put(124, std::format("{:011o}", m.data.size()));
        put(136, "00000000000");
        put(148, "        ");
        h[156] = '0';
        put(257, std::string_view("ustar\0" "00", 8));
        unsigned sum = 0;
        for (char ch : h) sum += static_cast<unsigned char>(ch);
        put(148, std::format("{:06o}", sum));
        h[154] = '\0';
        h[155] = ' ';
        tar += h;
        tar += m.data;
        tar.append((512 - m.data.size() % 512) % 512, '\0');
    }
    tar.append(1024, '\0');
    return deflate_raw(tar, 31);   // gzip wrapper
}

std::pair<std::string, std::string> make_wheel(std::string_view name, std::string_view version, bool broken) {
    std::string mod(name);
    for (char& c : mod)
        if (c == '-') c = '_';
    const std::string di = std::format("{}-{}.dist-info", mod, version);
    std::vector<ArchiveMember> files{
        {mod + "/__init__.py", broken ? std::string("raise ImportError('this test version is broken')\n")
                                      : std::format("__version__ = '{}'\n", version)},
        {di + "/METADATA", std::format("Metadata-Version: 2.1\nName: {}\nVersion: {}\nSummary: Astrala engines test package\n", name, version)},
        {di + "/WHEEL", "Wheel-Version: 1.0\nGenerator: astrala-tests\nRoot-Is-Purelib: true\nTag: py3-none-any\n"}};
    std::string record;
    for (const auto& f : files) record += std::format("{},{},{}\n", f.name, record_hash(f.data), f.data.size());
    record += di + "/RECORD,,\n";
    files.push_back({di + "/RECORD", record});
    return {std::format("{}-{}-py3-none-any.whl", mod, version), make_zip(files)};
}

std::pair<std::string, std::string> make_llama_archive(std::string_view tag) {
    const std::string script = std::format("#!/bin/sh\necho 'version: {} (fake0000)'\necho 'built with test for Darwin arm64'\n", tag.substr(1));
    return {std::format("llama-{}-bin-macos-arm64.tar.gz", tag), make_tar_gz({{std::format("llama-{}/llama-server", tag), script, 0755}})};
}

// --------------------------------------------------------------------------------------------------- FakeFeed
struct FakeFeed::State {
    mutable std::mutex mu;
    std::string body = "{}";          // guarded by mu
    std::vector<Json> requests;       // guarded by mu
};

FakeFeed::FakeFeed() : key_(Ed25519Key::generate()), st_(std::make_unique<State>()) {
    server_ = std::make_unique<FakeHttpServer>("update-feed", [this](http::Request& q) -> http::Response {
        const std::string target(q.raw_target());
        Json headers = Json::object();
        for (const auto& h : q.headers().fields()) {
            std::string n = h.first;
            for (char& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            headers.set(n, h.second);
        }
        std::string body;
        {
            std::scoped_lock lock(st_->mu);
            st_->requests.push_back(obj({{"path", target}, {"headers", headers}}));
            body = st_->body;
        }
        if (target == "/feed.json") return raw_reply(body, "application/json");
        if (target == "/redirect-foreign") {
            auto r = raw_reply("", "application/json", 302);
            r.header("Location", "https://example.com/feed.json");
            return r;
        }
        if (target == "/redirect-private") {
            auto r = raw_reply("", "application/json", 302);
            r.header("Location", "http://10.0.0.1/feed.json");
            return r;
        }
        if (target == "/big") return raw_reply("{" + std::string(300000, ' ') + "}", "application/json");
        if (target.starts_with("/status/")) return raw_reply("{}", "application/json", std::atoi(target.substr(8).c_str()));
        return raw_reply("{}", "application/json", 404);
    });
}
FakeFeed::~FakeFeed() { stop(); }
void FakeFeed::stop() {
    if (server_) server_->shutdown();
}

Json FakeFeed::publish(FeedOptions o) {
    const std::string platform = o.platform.empty() ? platform_key() : o.platform;
    std::string sha = o.sha;
    if (sha.empty())
        for (int i = 0; i < 32; ++i) sha += "ab";
    Json f = obj({{"version", o.version}, {"released", "2027-01-15"}, {"notes", o.notes}, {"minimum_os", o.minimum_os},
                  {"critical", o.critical},
                  {"downloads", obj({{platform, obj({{"url", std::format("https://127.0.0.1/Astrala-{}.dmg", o.version)},
                                                     {"sha256", sha}, {"size", 312000000}})}})},
                  {"issued", "2026-12-01T00:00:00Z"}});
    for (const auto& [k, v] : o.extra.members()) f.set(k, v);
    const auto sig = key_.sign(crypto::update_feed_canonical(f));
    Json signed_feed = f;
    signed_feed.set("signature", b64(std::string_view(reinterpret_cast<const char*>(sig.data()), sig.size())));
    set_body(python_json_dumps(signed_feed));
    return f;
}

std::string FakeFeed::body() const {
    std::scoped_lock lock(st_->mu);
    return st_->body;
}

void FakeFeed::set_body(std::string raw) {
    std::scoped_lock lock(st_->mu);
    st_->body = std::move(raw);
}

std::vector<std::pair<std::string, std::string>> FakeFeed::env(std::string_view path) const {
    return {{"ASTRALA_UPDATE_URL", base() + std::string(path)}, {"ASTRALA_UPDATE_PUBKEY", pub()}};
}

std::vector<Json> FakeFeed::requests() const {
    std::scoped_lock lock(st_->mu);
    return st_->requests;
}

std::vector<Json> FakeFeed::feed_requests() const {
    std::vector<Json> out;
    for (auto& r : requests())
        if (r["path"].str() == "/feed.json") out.push_back(r);
    return out;
}

// -------------------------------------------------------------------------------------------------- FakeIndex
FakeIndex::FakeIndex() {
    for (const auto& v : FAKE_INDEX_VERSIONS) {
        auto [fn, data] = make_wheel(FAKE_INDEX_PKG, v, v == FAKE_INDEX_BROKEN);
        files_[fn] = std::move(data);
        releases_[std::string(FAKE_INDEX_PKG)].push_back(fn);
    }
    server_ = std::make_unique<FakeHttpServer>("package-index", [this](http::Request& q) -> http::Response {
        const std::string p = path_of(q);
        auto lower = [](std::string s) {
            for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        };
        auto seg = [&](std::string_view prefix, std::string_view suffix, bool optional_slash) -> std::optional<std::string> {
            if (!p.starts_with(prefix)) return std::nullopt;
            std::string rest = p.substr(prefix.size());
            if (optional_slash && rest.ends_with('/')) rest.pop_back();
            else if (!suffix.empty()) {
                if (!rest.ends_with(suffix)) return std::nullopt;
                rest.resize(rest.size() - suffix.size());
            }
            if (rest.empty() || rest.find('/') != std::string::npos) return std::nullopt;
            return rest;
        };
        if (auto name = seg("/pypi/", "/json", false)) {
            auto it = releases_.find(lower(*name));
            if (it == releases_.end()) return raw_reply("{}", "application/json", 404);
            Json rel = Json::object();
            for (const auto& fn : it->second) {
                const auto a = fn.find('-'), b = fn.find('-', a + 1);
                rel.set(fn.substr(a + 1, b - a - 1), arr({obj({{"filename", fn}, {"yanked", false}, {"requires_python", ">=3.8"}})}));
            }
            return raw_reply(python_json_dumps(obj({{"info", obj({{"name", *name}})}, {"releases", rel}})), "application/json");
        }
        if (auto name = seg("/simple/", "", true)) {
            auto it = releases_.find(lower(*name));
            if (it == releases_.end()) return raw_reply("not found", "text/html", 404);
            std::string links;
            for (const auto& fn : it->second) {
                const std::string h = sha256_raw(files_.at(fn));
                links += std::format("<a href=\"/files/{}#sha256={}\">{}</a>\n", fn,
                                     crypto::codec::hex_encode(crypto::as_bytes(h)), fn);
            }
            return raw_reply("<!DOCTYPE html><html><body>" + links + "</body></html>", "text/html");
        }
        if (auto fn = seg("/files/", "", false)) {
            auto it = files_.find(*fn);
            return it != files_.end() ? raw_reply(it->second, "application/octet-stream") : raw_reply("", "application/json", 404);
        }
        if (p == "/gh/repos/ggml-org/llama.cpp/releases") return raw_reply(python_json_dumps(llama_), "application/json");
        if (p.starts_with("/gh/repos/") && p.ends_with("/releases")) {
            const std::string mid = p.substr(10, p.size() - 10 - 9);
            const auto slash = mid.find('/');
            if (slash != std::string::npos && slash > 0 && slash + 1 < mid.size() && mid.find('/', slash + 1) == std::string::npos)
                return raw_reply(R"([{"tag_name": "v1.2.3", "assets": []}])", "application/json");
        }
        return raw_reply("{}", "application/json", 404);
    });
    for (const auto& tag : LLAMA_TAGS) {
        auto [fn, data] = make_llama_archive(tag);
        const std::string digest = crypto::codec::hex_encode(crypto::as_bytes(sha256_raw(data)));
        llama_.push_back(obj({{"tag_name", tag},
                              {"assets", arr({obj({{"name", fn}, {"size", data.size()},
                                                   {"browser_download_url", std::format("{}/files/{}", base(), fn)},
                                                   {"digest", "sha256:" + digest}})})}}));
        files_[fn] = std::move(data);
    }
}
FakeIndex::~FakeIndex() { stop(); }
void FakeIndex::stop() {
    if (server_) server_->shutdown();
}

}   // namespace astrala::kit
