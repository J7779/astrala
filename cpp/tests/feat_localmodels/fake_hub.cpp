// Fake Hugging Face Hub for the feat_localmodels tests (loopback only; shapes from the documented Hub API; C++ port
// of the former fake_hub.py).
//
// usage: astrala-test-fake-hub <api_port> <cdn_port> <evil_port> <fixture.json> <state_dir>
//
// fixture.json: {"repos": {"org/name": {"sha": <40 hex>, "gated": false, "tags": [...], "pipeline_tag": ...,
//                "library_name": ..., "downloads": n, "likes": n, "lastModified": "...",
//                "files": {"path": {"text": "...", "lfs": bool, "flags": [...]}}}}}
// "text" holds bytes as code points 0-255 (latin-1). flags: corrupt (CDN serves other bytes of the same length),
// evil_redirect (LFS location on a host that is not allowed), wrong_commit (X-Repo-Commit of another commit),
// wrong_size (X-Linked-Size off by one), cut_once (first CDN answer stops half way), slow (64 bytes per 50 ms).
// Every request is appended to <state_dir>/requests.log as "<port> <method> <path> <auth>".
// <state_dir>/ready is written when all three listeners are up.
#include <csignal>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/crypto/hash.hpp"
#if !ASTRALA_WINDOWS
#include <sys/socket.h>
#ifndef SO_NOSIGPIPE
// Linux has no per-socket SIGPIPE switch (main() ignores SIGPIPE instead). mini_http.hpp (shared, not this
// library's) still asks for it; an unknown option number makes that one setsockopt fail harmlessly.
#define SO_NOSIGPIPE (-1)
#endif
#endif
#include "mini_http.hpp"   // cpp/tests/mini_http.hpp

using astrala::Json;
namespace stdfs = std::filesystem;
using Headers = std::vector<std::pair<std::string, std::string>>;

namespace {

int API = 0, CDN = 0, EVIL = 0;
Json FIX;
stdfs::path STATE;
std::mutex LOCK;
std::set<std::string> CUT;

template <std::size_t N>
std::string hex(const std::array<std::byte, N>& d) {
    std::string out;
    for (const std::byte b : d) out += std::format("{:02x}", static_cast<unsigned>(b));
    return out;
}
std::string sha256(std::string_view s) { return hex(astrala::crypto::sha256(s)); }
std::string sha1(std::string_view s) { return hex(astrala::crypto::sha1(s)); }

// text.encode("latin-1"): every UTF-8 code point (all below 256) back to one byte.
std::string content(const Json& f) {
    const std::string t = f["text"].str();
    std::string out;
    for (std::size_t i = 0; i < t.size(); ++i) {
        const auto c = static_cast<unsigned char>(t[i]);
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if ((c & 0xE0) == 0xC0 && i + 1 < t.size()) {
            out += static_cast<char>(((c & 0x1F) << 6) | (static_cast<unsigned char>(t[i + 1]) & 0x3F));
            ++i;
        }
    }
    return out;
}

struct Meta {
    std::size_t size;
    std::string sha256, oid;
};
Meta meta(const Json& f) {
    const std::string data = content(f);
    return {data.size(), sha256(data), sha1(std::format("blob {}", data.size()) + std::string(1, '\0') + data)};
}

bool flagged(const Json& f, std::string_view flag) {
    for (const auto& x : f["flags"].items())
        if (x.str() == flag) return true;
    return false;
}

const Json* find_blob(const std::string& sha) {
    for (const auto& [rid, repo] : FIX["repos"].members())
        for (const auto& [path, f] : repo["files"].members())
            if (meta(f).sha256 == sha) return &f;
    return nullptr;
}

std::string unquote(std::string_view s, bool plus) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out += static_cast<char>(std::stoi(std::string(s.substr(i + 1, 2)), nullptr, 16));
            i += 2;
        } else if (plus && s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

std::string query_param(std::string_view query, std::string_view name) {
    std::size_t pos = 0;
    while (pos <= query.size()) {
        std::size_t amp = query.find('&', pos);
        if (amp == std::string_view::npos) amp = query.size();
        const std::string_view part = query.substr(pos, amp - pos);
        const auto eq = part.find('=');
        if (eq != std::string_view::npos && unquote(part.substr(0, eq), true) == name) return unquote(part.substr(eq + 1), true);
        pos = amp + 1;
    }
    return {};
}

std::vector<std::string> split_path(const std::string& path) {
    std::string p = path;
    while (!p.empty() && p.front() == '/') p.erase(0, 1);
    while (!p.empty() && p.back() == '/') p.pop_back();
    std::vector<std::string> out;
    std::size_t pos = 0;
    for (;;) {
        const auto slash = p.find('/', pos);
        out.push_back(p.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos));
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return out;
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void json_reply(mini_http::Conn& c, const Json& obj, int code = 200) {
    c.send(code, astrala::python_json_dumps(obj), {{"Content-Type", "application/json"}});
}

Json pick(const Json& r, std::initializer_list<const char*> keys) {
    Json out = Json::object();
    for (const char* k : keys) out.mutable_members()->emplace_back(k, r[k]);
    return out;
}

void handle(int port, const mini_http::Request& q, mini_http::Conn& c) {
    const bool head = q.method == "HEAD";
    if (q.method != "GET" && !head) return (void)c.send(501, "");
    {
        std::lock_guard lock(LOCK);
        std::ofstream(STATE / "requests.log", std::ios::app | std::ios::binary)
            << std::format("{} {} {} {}\n", port, q.method, q.target, q.has_header("authorization") && !q.header("authorization").empty() ? "auth" : "-");
    }
    const auto qmark = q.target.find('?');
    const std::string path = unquote(q.target.substr(0, qmark), false);
    const std::string query = qmark == std::string::npos ? std::string() : q.target.substr(qmark + 1);
    if (port == EVIL) return (void)c.send(200, "EVIL", {}, head);
    if (port == CDN) {
        if (!q.header("authorization").empty()) return (void)c.send(403, "token sent to the CDN", {}, head);
        const std::string sha = path.substr(path.rfind('/') + 1);
        const Json* f = find_blob(sha);
        if (f == nullptr) return (void)c.send(404, "", {}, head);
        std::string data = content(*f);
        if (flagged(*f, "corrupt") && !data.empty()) data[0] = static_cast<char>(data[0] ^ 1);
        std::size_t start = 0;
        if (const std::string rng = q.header("range"); rng.starts_with("bytes=")) start = std::stoull(rng.substr(6, rng.find('-') - 6));
        const std::string body = start < data.size() ? data.substr(start) : std::string();
        Headers hdr{{"ETag", "\"" + sha + "\""}, {"Accept-Ranges", "bytes"}};
        int code = 200;
        if (start) {
            code = 206;
            hdr.emplace_back("Content-Range", std::format("bytes {}-{}/{}", start, data.size() - 1, data.size()));
        }
        bool cut = false;
        if (flagged(*f, "cut_once") && !head) {
            std::lock_guard lock(LOCK);
            cut = CUT.insert(sha).second;
        }
        if (cut) {
            c.head(code, hdr, body.size());
            c.write(std::string_view(body).substr(0, body.size() / 2));
            c.close_after();
            return;
        }
        if (flagged(*f, "slow") && !head) {
            c.head(code, hdr, body.size());
            for (std::size_t i = 0; i < body.size(); i += 64) {
                if (!c.write(std::string_view(body).substr(i, 64))) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            c.close_after();
            return;
        }
        return (void)c.send(code, body, hdr, head);
    }
    // API port
    const auto parts = split_path(path);
    if (parts.size() == 2 && parts[0] == "api" && parts[1] == "models") {
        const std::string flt = query_param(query, "filter");
        const std::string search = lower(query_param(query, "search"));
        Json out = Json::array();
        for (const auto& [rid, r] : FIX["repos"].members()) {
            if (!flt.empty()) {
                bool tagged = false;
                for (const auto& t : r["tags"].items()) tagged = tagged || t.str() == flt;
                if (!tagged) continue;
            }
            if (!search.empty() && lower(rid).find(search) == std::string::npos) continue;
            Json e = Json::object({{"id", rid}});
            for (auto& m : pick(r, {"downloads", "likes", "lastModified", "tags", "pipeline_tag", "library_name", "gated"}).members())
                e.mutable_members()->push_back(m);
            out.mutable_items()->push_back(std::move(e));
        }
        return json_reply(c, out);
    }
    if (parts.size() >= 4 && parts[0] == "api" && parts[1] == "models") {
        const std::string rid = parts[2] + "/" + parts[3];
        const Json& r = FIX["repos"][rid];
        if (!r.is_object()) return json_reply(c, Json::object({{"error", "Repository not found"}}), 404);
        if (parts.size() == 4) {
            Json e = Json::object({{"id", rid}, {"sha", r["sha"]}});
            for (auto& m : pick(r, {"gated", "tags", "pipeline_tag", "library_name", "downloads", "likes", "lastModified"}).members())
                e.mutable_members()->push_back(m);
            return json_reply(c, e);
        }
        if (parts[4] == "tree" && parts.size() >= 6) {
            const std::string& rev = parts[5];
            if (rev != "main" && rev != r["sha"].str()) return json_reply(c, Json::object({{"error", "Invalid rev id"}}), 404);
            Json items = Json::array();
            for (const auto& [p, f] : r["files"].members()) {
                const Meta m = meta(f);
                Json e = Json::object({{"type", "file"}, {"oid", m.oid}, {"size", static_cast<long long>(m.size)}, {"path", p}});
                if (f["lfs"].is_bool() && f["lfs"].bool_or(false))
                    e.mutable_members()->emplace_back("lfs", Json::object({{"oid", m.sha256}, {"size", static_cast<long long>(m.size)}, {"pointerSize", 134}}));
                items.mutable_items()->push_back(std::move(e));
            }
            return json_reply(c, items);
        }
    }
    if (parts.size() >= 5 && parts[2] == "resolve") {
        const std::string rid = parts[0] + "/" + parts[1];
        const Json& r = FIX["repos"][rid];
        const std::string& rev = parts[3];
        std::string fpath = parts[4];
        for (std::size_t i = 5; i < parts.size(); ++i) fpath += "/" + parts[i];
        if (!r.is_object() || !r["files"][fpath].is_object() || (rev != "main" && rev != r["sha"].str()))
            return (void)c.send(404, "", {{"X-Error-Code", "EntryNotFound"}}, head);
        const Json& f = r["files"][fpath];
        const Meta m = meta(f);
        const std::string commit = flagged(f, "wrong_commit") ? std::string(40, '0') : r["sha"].str();
        if (f["lfs"].is_bool() && f["lfs"].bool_or(false)) {
            const std::string host = flagged(f, "evil_redirect") ? std::format("http://evil.example:{}", EVIL) : std::format("http://cdn-lfs.hf.co:{}", CDN);
            const std::size_t size = m.size + (flagged(f, "wrong_size") ? 1 : 0);
            return (void)c.send(302, "", {{"Location", host + "/blob/" + m.sha256}, {"X-Repo-Commit", commit},
                                          {"X-Linked-Etag", "\"" + m.sha256 + "\""}, {"X-Linked-Size", std::to_string(size)},
                                          {"ETag", "\"" + m.oid + "\""}}, head);
        }
        return (void)c.send(200, content(f), {{"X-Repo-Commit", commit}, {"ETag", "\"" + m.oid + "\""}}, head);
    }
    c.send(404, "", {}, head);
}

}   // namespace

int main(int argc, char** argv) {
    if (argc != 6) {
        std::fprintf(stderr, "usage: %s <api_port> <cdn_port> <evil_port> <fixture.json> <state_dir>\n", argv[0]);
        return 2;
    }
#if !ASTRALA_WINDOWS   // no SIGPIPE on Windows
    ::signal(SIGPIPE, SIG_IGN);
#endif
    API = std::atoi(argv[1]);
    CDN = std::atoi(argv[2]);
    EVIL = std::atoi(argv[3]);
    std::stringstream ss;
    ss << std::ifstream(argv[4], std::ios::binary).rdbuf();
    auto fix = Json::parse(ss.str());
    if (!fix) {
        std::fprintf(stderr, "fixture: %s\n", fix.error().message.c_str());
        return 2;
    }
    FIX = std::move(*fix);
    STATE = argv[5];
    std::vector<std::unique_ptr<mini_http::Server>> servers;
    for (int p : {API, CDN, EVIL}) {
        servers.push_back(std::make_unique<mini_http::Server>(static_cast<std::uint16_t>(p), [p](const mini_http::Request& q, mini_http::Conn& c) { handle(p, q, c); }));
        if (!servers.back()->ok()) {
            std::fprintf(stderr, "cannot listen on %d\n", p);
            return 1;
        }
    }
    for (auto& s : servers) s->start();
    std::ofstream(STATE / "ready") << "ok";
    for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
}
