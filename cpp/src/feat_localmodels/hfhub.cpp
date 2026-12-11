// Port of astrala/hub.py HubClient (_tree, _size_summary, search, repo), Job and DownloadManager, plus the parts
// of huggingface_hub.hf_hub_download Astrala used (cache layout, resume) with the model-safety download rules of
// astrala/modelsafety.py and security review round 6 (pinned revisions, downloadable filter, verification).
#include "astrala/feat_localmodels/hfhub.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <fcntl.h>
#endif
#include <deque>
#include <format>
#include <set>

#if !ASTRALA_WINDOWS
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_localmodels/modelsafety.hpp"
#include "astrala/netclient/download.hpp"
#include "astrala/netclient/hfcache.hpp"
#include "astrala/netclient/url.hpp"
#include "util.hpp"

namespace astrala::feat_localmodels {
namespace stdfs = std::filesystem;
using netclient::Header;

namespace {

constexpr int kMaxRelativeRedirects = 5;

std::string q(std::string_view s) { return encoding::percent_encode(s, ""); }

Result<Json> get_api(const netclient::Client& c, const std::string& url, std::vector<Header> headers, std::stop_token stop,
                     std::chrono::milliseconds timeout = kHubTimeout) {
    netclient::Request r;
    r.url = url;
    r.headers = std::move(headers);
    netclient::Limits l;
    l.max_body = kMaxApiBody;
    l.truncate_oversize = false;
    l.total_timeout = timeout;
    auto resp = c.fetch(r, l, stop);
    for (auto& h : r.headers) h.value.assign(h.value.size(), '\0');
    if (!resp) return std::unexpected(resp.error());
    if (resp->status == 404) return fail("not_found", std::format("Client error '404 Not Found' for url '{}'", url), 404);
    if (resp->status >= 400)
        return fail("http", std::format("{} error '{}' for url '{}'", resp->status >= 500 ? "Server" : "Client", resp->status, url), 502);
    auto j = Json::parse(resp->body);
    if (!j) return fail("invalid", "The Hub sent an answer that is not JSON.", 502);
    return std::move(*j);
}

std::string normalize_etag(std::string e) {
    if (e.starts_with("W/")) e.erase(0, 2);
    if (e.size() >= 2 && e.front() == '"' && e.back() == '"') e = e.substr(1, e.size() - 2);
    return e;
}

bool is_hex(std::string_view s, std::size_t n) {
    return s.size() == n && std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

Json size_summary(const std::vector<TreeFile>& files) {
    std::vector<const TreeFile*> ggufs;
    for (const auto& f : files) if (ascii_lower(f.path).ends_with(".gguf")) ggufs.push_back(&f);
    if (!ggufs.empty()) {
        std::map<std::string, std::uint64_t> groups;
        std::vector<std::string> order;
        for (const auto* f : ggufs) {
            if (gguf_role(f->path) != "model") continue;
            const auto stem = gguf_stem(f->path);
            if (!groups.contains(stem)) order.push_back(stem);
            groups[stem] += f->size;
        }
        std::vector<std::uint64_t> sizes;
        for (const auto& [k, v] : groups) sizes.push_back(v);
        std::ranges::sort(sizes);
        return Json::object({{"size_min", sizes.empty() ? Json() : Json(static_cast<unsigned long long>(sizes.front()))},
                             {"size_max", sizes.empty() ? Json() : Json(static_cast<unsigned long long>(sizes.back()))},
                             {"variants", Json(static_cast<unsigned long long>(sizes.size()))}});
    }
    std::uint64_t total = 0;
    for (const auto& f : files) total += f.size;
    return Json::object({{"size_min", Json(static_cast<unsigned long long>(total))},
                         {"size_max", Json(static_cast<unsigned long long>(total))}, {"variants", Json(1)}});
}

std::vector<std::string> json_strings(const Json& a) {
    std::vector<std::string> out;
    for (const auto& x : a.items()) if (x.is_string()) out.push_back(x.str());
    return out;
}
std::optional<std::string> opt_str(const Json& v) {
    if (v.is_string()) return v.str();
    return std::nullopt;
}

Json u(std::uint64_t v) { return Json(static_cast<unsigned long long>(v)); }

}   // namespace

Result<std::string> git_blob_id(const stdfs::path& path) {
#if ASTRALA_WINDOWS
    HANDLE f = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return fail("io", "The file cannot be read.");
    LARGE_INTEGER size{};
    if (::GetFileSizeEx(f, &size) == FALSE) {
        ::CloseHandle(f);
        return fail("io", "The file cannot be read.");
    }
    crypto::Sha1 h;
    h.update(std::format("blob {}", size.QuadPart));
    h.update(std::string_view("\0", 1));
    std::string buf(1u << 20, '\0');
    for (;;) {
        DWORD n = 0;
        if (::ReadFile(f, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) == FALSE) {
            ::CloseHandle(f);
            return fail("io", "The file cannot be read.");
        }
        if (n == 0) break;
        h.update(std::string_view(buf.data(), n));
    }
    ::CloseHandle(f);
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail("io", "The file cannot be read.");
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        return fail("io", "The file cannot be read.");
    }
    crypto::Sha1 h;
    h.update(std::format("blob {}", st.st_size));
    h.update(std::string_view("\0", 1));
    std::string buf(1u << 20, '\0');
    for (;;) {
        const auto n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            ::close(fd);
            return fail("io", "The file cannot be read.");
        }
        if (n == 0) break;
        h.update(std::string_view(buf.data(), static_cast<std::size_t>(n)));
    }
    ::close(fd);
#endif
    const auto d = h.finish();
    std::string raw(d.size(), '\0');
    for (std::size_t i = 0; i < d.size(); ++i) raw[i] = static_cast<char>(d[i]);
    return encoding::hex_encode(raw);
}

// ------------------------------------------------------------------ HubClient

HubClient::HubClient(HubConfig config, std::shared_ptr<Library> library) : config_(std::move(config)), library_(std::move(library)) {
    while (config_.endpoint.ends_with('/')) config_.endpoint.pop_back();
    if (config_.client) {
        client_ = config_.client;
    } else {
        auto p = netclient::Policy::public_only();
        p.allowed_hosts = config_.allowed_hosts;
        p.allowed_ports = {443};
        p.allowed_methods = {"GET", "HEAD"};
        client_ = std::make_shared<const netclient::Client>(std::move(p));
    }
}

std::vector<Header> HubClient::auth_headers() const {
    std::vector<Header> h;
    std::string token = config_.token ? config_.token() : std::string{};
    if (!token.empty()) h.push_back({"Authorization", "Bearer " + token});
    token.assign(token.size(), '\0');
    return h;
}

Result<std::vector<TreeFile>> HubClient::tree(std::string_view repo, std::string_view revision, std::stop_token stop) {
    const std::string key = std::format("{}@{}", repo, revision);
    {
        std::lock_guard lock(mu_);
        if (auto it = trees_.find(key); it != trees_.end() && now_seconds() - it->second.first < kTreeCacheSeconds) return it->second.second;
    }
    auto j = get_api(*client_, std::format("{}/api/models/{}/tree/{}?recursive=1", config_.endpoint, repo, q(revision)), auth_headers(), stop);
    if (!j) return std::unexpected(j.error());
    std::vector<TreeFile> files;
    for (const auto& f : j->items()) {
        if (f["type"].string_or("") != "file" || !f["path"].is_string()) continue;
        TreeFile t;
        t.path = f["path"].str();
        const Json& lfs = f["lfs"];
        const std::int64_t lsize = lfs["size"].int_or(0), size = f["size"].int_or(0);
        t.size = static_cast<std::uint64_t>(std::max<std::int64_t>(0, lsize > 0 ? lsize : size));
        t.oid = f["oid"].string_or("");
        if (lfs.is_object() && lfs["oid"].is_string()) t.sha256 = lfs["oid"].str();
        files.push_back(std::move(t));
    }
    std::lock_guard lock(mu_);
    trees_[key] = {now_seconds(), files};
    if (trees_.size() > kTreeCacheMax) {
        std::vector<std::pair<double, std::string>> age;
        for (const auto& [k, v] : trees_) age.emplace_back(v.first, k);
        std::ranges::sort(age);
        for (std::size_t i = 0; i < 100 && i < age.size(); ++i) trees_.erase(age[i].second);
    }
    return files;
}

Result<Json> HubClient::info(std::string_view repo, std::stop_token stop) {
    return get_api(*client_, std::format("{}/api/models/{}", config_.endpoint, repo), auth_headers(), stop);
}

Result<Json> HubClient::search(std::string_view query, std::string_view kind, std::string_view sort_in, std::int64_t limit_in,
                               std::stop_token stop) {
    const std::string sort = (sort_in == "downloads" || sort_in == "likes" || sort_in == "lastModified" ||
                              sort_in == "trendingScore" || sort_in == "createdAt") ? std::string(sort_in) : "downloads";
    const std::int64_t limit = std::max<std::int64_t>(1, std::min<std::int64_t>(limit_in, 50));
    const bool task_filter = kind == "stt" || kind == "tts" || kind == "image" || kind == "reranker" || kind == "embedding";
    std::vector<std::string> filters;
    if (kind == "mlx") filters = {"mlx"};
    else if (kind == "gguf") filters = {"gguf"};
    else if (kind == "stt") filters = {"automatic-speech-recognition"};
    else if (kind == "tts") filters = {"text-to-speech"};
    else if (kind == "image") filters = {"text-to-image"};
    else if (kind == "reranker") filters = {"text-ranking"};
    else if (kind == "embedding") filters = {"sentence-transformers"};
    else filters = {"gguf", "mlx"};
    const char* expand[] = {"downloads", "likes", "lastModified", "tags", "pipeline_tag", "library_name", "gguf", "safetensors", "gated"};
    std::set<std::string> installed;
    if (library_) for (const auto& m : library_->scan().items()) installed.insert(m["repo"].str());
    const std::string qs(text::trim(query));

    std::vector<std::pair<Json, std::string>> merged;   // (model, _filter)
    std::set<std::string> seen;
    for (const auto& flt : filters) {
        std::string url = std::format("{}/api/models?filter={}&sort={}&direction=-1&limit={}", config_.endpoint, q(flt), q(sort), limit);
        if (!qs.empty()) url += "&search=" + q(qs);
        for (const char* e : expand) url += std::format("&{}={}", q("expand[]"), e);
        auto j = get_api(*client_, url, auth_headers(), stop);
        if (!j) return std::unexpected(j.error());
        for (const auto& m : j->items()) {
            if (!m["id"].is_string() || seen.contains(m["id"].str())) continue;
            seen.insert(m["id"].str());
            merged.emplace_back(m, flt);
        }
    }
    const std::string key = sort == "downloads" || sort == "likes" || sort == "trendingScore" ? sort : "";
    if (!key.empty()) {
        std::ranges::stable_sort(merged, [&](const auto& a, const auto& b) { return a.first[key].double_or(0) > b.first[key].double_or(0); });
    } else {
        auto stamp = [](const Json& m) {
            if (m["lastModified"].truthy()) return std::string(m["lastModified"].string_or(""));
            if (m["createdAt"].truthy()) return std::string(m["createdAt"].string_or(""));
            return std::string();
        };
        std::ranges::stable_sort(merged, [&](const auto& a, const auto& b) { return stamp(a.first) > stamp(b.first); });
    }
    const std::size_t keep = static_cast<std::size_t>(filters.size() == 1 ? limit : std::min<std::int64_t>(2 * limit, 60));
    if (merged.size() > keep) merged.resize(keep);

    // File lists in parallel (8 at a time) within a 6 s budget; what is not done by then has no sizes.
    std::vector<std::optional<std::vector<TreeFile>>> trees(merged.size());
    const auto deadline = std::chrono::steady_clock::now() + kSearchSizesBudget;
    std::atomic<std::size_t> next{0};
    {
        std::vector<std::jthread> workers;
        for (std::size_t w = 0; w < kSearchParallel && w < merged.size(); ++w) {
            workers.emplace_back([&] {
                for (;;) {
                    const std::size_t i = next.fetch_add(1);
                    if (i >= merged.size()) return;
                    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
                    if (left.count() <= 0 || stop.stop_requested()) return;
                    const std::string id = merged[i].first["id"].str();
                    const std::string k = id + "@main";
                    {
                        std::lock_guard lock(mu_);
                        if (auto it = trees_.find(k); it != trees_.end() && now_seconds() - it->second.first < kTreeCacheSeconds) {
                            trees[i] = it->second.second;
                            continue;
                        }
                    }
                    auto j = get_api(*client_, std::format("{}/api/models/{}/tree/main?recursive=1", config_.endpoint, id),
                                     auth_headers(), stop, left);
                    if (!j) continue;
                    std::vector<TreeFile> files;
                    for (const auto& f : j->items()) {
                        if (f["type"].string_or("") != "file" || !f["path"].is_string()) continue;
                        const std::int64_t lsize = f["lfs"]["size"].int_or(0), size = f["size"].int_or(0);
                        files.push_back(TreeFile{f["path"].str(), static_cast<std::uint64_t>(std::max<std::int64_t>(0, lsize > 0 ? lsize : size)),
                                                 f["oid"].string_or("").data(), std::nullopt});
                    }
                    {
                        std::lock_guard lock(mu_);
                        trees_[k] = {now_seconds(), files};
                    }
                    trees[i] = std::move(files);
                }
            });
        }
    }

    Json results = Json::array();
    for (std::size_t i = 0; i < merged.size(); ++i) {
        const Json& m = merged[i].first;
        const std::string& flt = merged[i].second;
        const auto tags = json_strings(m["tags"]);
        const auto& files = trees[i];
        const bool has_tag = [&](std::string_view t) { return std::ranges::find(tags, t) != tags.end(); }("gguf");
        const bool mlx_tag = std::ranges::find(tags, std::string("mlx")) != tags.end();
        const bool no_gguf_files = files && !files->empty() &&
                                   std::ranges::none_of(*files, [](const auto& f) { return f.path.ends_with(".gguf"); });
        const bool is_gguf = has_tag || (flt == "gguf" && !no_gguf_files);
        const auto pipeline = opt_str(m["pipeline_tag"]);
        const auto libname = opt_str(m["library_name"]);
        Json kind_info;
        if (files) {
            std::vector<std::string> paths;
            for (const auto& f : *files) paths.push_back(f.path);
            const Json fake = Json::object({{"quantization", Json(1)}});
            RepoMeta meta{(!is_gguf && mlx_tag) ? &fake : nullptr, tags, libname, pipeline, m["id"].str()};
            kind_info = classify(paths, meta);
        } else {
            RepoMeta meta{nullptr, tags, libname, pipeline, m["id"].str()};
            const auto task = media_task({}, meta);
            std::string type = is_gguf ? "gguf" : task ? ((*task == "stt" || *task == "tts") ? *task : "unsupported") : "mlx";
            const bool emb_pipe = pipeline == std::optional<std::string>("feature-extraction") || pipeline == std::optional<std::string>("sentence-similarity");
            kind_info = Json::object({{"type", Json(type)}, {"task", Json(task ? *task : emb_pipe ? "embedding" : "chat")},
                                      {"audio", Json(audio_input(meta))},
                                      {"vision", Json(pipeline == std::optional<std::string>("image-text-to-text") ||
                                                      pipeline == std::optional<std::string>("any-to-any"))}});
        }
        const Json& g = m["gguf"];
        const std::string id = m["id"].str();
        Json shown = Json::array();
        for (const auto& t : tags) {
            if (shown.size() >= 6) break;
            if (t.find(':') != std::string::npos || t == "gguf" || t == "mlx" || t == "safetensors" || t == "region:us") continue;
            shown.push_back(Json(t));
        }
        const bool vision_pipe = pipeline == std::optional<std::string>("image-text-to-text") || pipeline == std::optional<std::string>("any-to-any");
        Json r = Json::object({{"id", Json(id)}, {"author", Json(id.substr(0, id.find('/')))}, {"downloads", m["downloads"]},
                               {"likes", m["likes"]}, {"updated", m["lastModified"]}, {"pipeline", m["pipeline_tag"]},
                               {"gated", Json(m["gated"].truthy())}, {"type", kind_info["type"]},
                               {"vision", Json(kind_info["vision"].truthy() || vision_pipe)},
                               {"task", kind_info["task"].truthy() ? kind_info["task"] : Json("chat")},
                               {"audio", Json(kind_info["audio"].truthy())}, {"reason", kind_info["reason"]},
                               {"context", g.is_object() ? g["context_length"] : Json()},
                               {"architecture", g.is_object() ? g["architecture"] : Json()},
                               {"params", m["safetensors"].is_object() ? m["safetensors"]["total"] : Json()},
                               {"installed", Json(installed.contains(id))}});
        if (files && !files->empty()) for (const auto& [k, v] : size_summary(*files).members()) r.set(k, v);
        r.set("tags", shown);
        if (task_filter && r["task"].str() != kind) continue;
        results.push_back(std::move(r));
    }
    return Json::object({{"results", results}, {"query", Json(query)}, {"type", Json(kind)}, {"sort", Json(sort)}});
}

std::vector<DownloadFile> plan_download(const RepoInfo& info, const Json& wanted_json) {
    const std::string kind(info.json["type"].string_or(""));
    std::vector<std::string> wanted;
    for (const auto& f : wanted_json.items()) if (f.is_string()) wanted.emplace_back(f.str());
    const bool any_wanted = !wanted.empty();
    std::vector<DownloadFile> files;
    // Diffusion GGUFs (stable-diffusion.cpp image and video models) are offered as quants, like chat GGUFs.
    if (kind == "gguf" || ((kind == "image" || kind == "video") && info.json["quants"].truthy())) {
        if (!any_wanted) {
            for (const auto& q : info.json["quants"].items()) {
                if (q["recommended"].truthy()) {
                    for (const auto& f : q["files"].items()) wanted.emplace_back(f.str());
                    break;
                }
            }
            if (kind == "gguf" && info.json["mmproj"].truthy()) wanted.emplace_back(info.json["mmproj"][0]["path"].str());
        }
        for (const auto& f : wanted) {
            auto it = info.sizes.find(f);
            if (it != info.sizes.end() && ascii_lower(f).ends_with(".gguf")) files.push_back({f, it->second, info.commit});
        }
        return files;
    }
    for (const auto& f : info.json["files"].items()) {
        const std::string path(f["path"].str());
        if (any_wanted && std::ranges::find(wanted, path) == wanted.end()) continue;
        files.push_back({path, static_cast<std::uint64_t>(f["size"].int_or(0)), info.commit});
    }
    return files;
}

Result<RepoInfo> HubClient::repo(std::string_view repo, std::stop_token stop) {
    RepoInfo out;
    Json info = Json::object();
    if (auto i = this->info(repo, stop); i && i->is_object()) info = std::move(*i);
    const std::string sha(info["sha"].string_or(""));
    out.commit = is_hex(sha, 40) ? sha : "";
    out.gated = info["gated"].truthy();
    auto files = tree(repo, out.commit.empty() ? std::string_view("main") : std::string_view(out.commit), stop);
    if (!files) return std::unexpected(files.error());
    std::vector<std::string> names;
    for (const auto& f : *files) names.push_back(f.path);
    std::optional<Json> config;
    const bool any_gguf = std::ranges::any_of(names, [](const auto& n) { return n.ends_with(".gguf"); });
    if (std::ranges::find(names, std::string("config.json")) != names.end() && !any_gguf) {
        netclient::Request r;
        r.url = std::format("{}/{}/resolve/{}/config.json", config_.endpoint, repo, out.commit.empty() ? "main" : out.commit);
        r.headers = auth_headers();
        netclient::Limits l;
        l.max_body = kMaxRemoteConfig;
        l.total_timeout = kHubTimeout;
        if (auto resp = client_->fetch(r, l, stop); resp && resp->status == 200 && !resp->truncated && resp->body.size() < kMaxRemoteConfig) {
            if (auto j = Json::parse(resp->body)) config = std::move(*j);
        }
    }
    RepoMeta meta{config ? &*config : nullptr, json_strings(info["tags"]), opt_str(info["library_name"]),
                  opt_str(info["pipeline_tag"]), std::string(repo)};
    const Json kind = classify(names, meta);
    Json local = Json::array();
    if (library_) for (const auto& m : library_->scan().items()) if (m["repo"].str() == repo) local.push_back(m);
    std::uint64_t total = 0;
    for (const auto& f : *files) {
        total += f.size;
        out.sizes[f.path] = f.size;
    }
    Json o = Json::object({{"id", Json(repo)}});
    for (const auto& [k, v] : kind.members()) o.set(k, v);
    o.set("gated", Json(out.gated));
    o.set("pipeline", info["pipeline_tag"]);
    o.set("downloads", info["downloads"]);
    o.set("likes", info["likes"]);
    o.set("updated", info["lastModified"]);
    o.set("total", u(total));
    o.set("installed", Json(local.size() > 0));
    const std::optional<std::uint64_t> mem = config_.memory_total ? config_.memory_total() : std::nullopt;
    auto fit = [&](std::uint64_t size) -> Json {
        if (!mem || *mem == 0) return Json();
        const double need = static_cast<double>(size) * 1.1 + 2e9;
        const double m = static_cast<double>(*mem);
        return Json(need < m * 0.7 ? "ok" : need < m * 0.92 ? "tight" : "too-large");
    };
    if (kind["type"].str() == "gguf" || (kind["engine"].string_or("") == "sdcpp" && any_gguf)) {
        std::vector<std::string> order;
        std::map<std::string, std::vector<const TreeFile*>> groups;
        for (const auto& f : *files) {
            if (gguf_role(f.path) != "model") continue;
            const auto stem = gguf_stem(f.path);
            if (!groups.contains(stem)) order.push_back(stem);
            groups[stem].push_back(&f);
        }
        std::set<std::string> have;
        for (const auto& m : local.items()) if (m["type"].str() == "gguf") have.insert(m["quant"].str());
        std::vector<Json> quants;
        for (const auto& stem : order) {
            auto parts = groups[stem];
            std::uint64_t size = 0;
            for (const auto* p : parts) size += p->size;
            std::ranges::sort(parts, [](const auto* a, const auto* b) { return a->path < b->path; });
            Json fl = Json::array();
            for (const auto* p : parts) fl.push_back(Json(p->path));
            const std::string ql = gguf_quant(stem);
            quants.push_back(Json::object({{"label", Json(ql)}, {"files", fl}, {"size", u(size)}, {"installed", Json(have.contains(ql))},
                                           {"fit", fit(size)}}));
        }
        std::ranges::stable_sort(quants, [](const Json& a, const Json& b) { return a["size"].double_or(0) < b["size"].double_or(0); });
        std::optional<std::size_t> pick;
        for (std::size_t i = 0; i < quants.size() && !pick; ++i) if (quants[i]["label"].str() == "Q4_K_M") pick = i;
        for (std::size_t i = quants.size(); i-- > 0 && !pick;) if (quants[i]["fit"].string_or("") == "ok") pick = i;
        if (!pick && !quants.empty()) pick = 0;
        Json qa = Json::array();
        for (std::size_t i = 0; i < quants.size(); ++i) {
            quants[i].set("recommended", Json(pick && *pick == i));
            qa.push_back(quants[i]);
        }
        std::vector<Json> mm;
        for (const auto& f : *files)
            if (gguf_role(f.path) == "mmproj") mm.push_back(Json::object({{"path", Json(f.path)}, {"size", u(f.size)}, {"label", Json(gguf_quant(f.path))}}));
        auto rank = [](const Json& x) { const auto l = x["label"].str(); return l == "Q8_0" ? 0 : (l == "F16" || l == "BF16") ? 1 : 2; };
        std::ranges::stable_sort(mm, [&](const Json& a, const Json& b) {
            return std::pair(rank(a), a["size"].double_or(0)) < std::pair(rank(b), b["size"].double_or(0));
        });
        Json mma = Json::array(), drafts = Json::array();
        for (auto& x : mm) mma.push_back(std::move(x));
        for (const auto& f : *files)
            if (gguf_role(f.path) == "draft") drafts.push_back(Json::object({{"path", Json(f.path)}, {"size", u(f.size)}}));
        o.set("quants", qa);
        o.set("mmproj", mma);
        o.set("drafts", drafts);
    } else {
        std::vector<const TreeFile*> keep;
        Json skipped = Json::array();
        for (const auto& f : *files) {
            if (downloadable(f.path)) keep.push_back(&f);
            else if (skipped.size() < 20) skipped.push_back(Json(f.path));
        }
        if (skipped.size() > 0) o.set("skipped_unsafe", skipped);
        const std::string type = kind["type"].str();
        if (type == "embedding") {
            std::erase_if(keep, [](const TreeFile* f) { return std::ranges::find(kEmbedFiles, std::string_view(f->path)) == std::end(kEmbedFiles); });
        } else if (type == "stt" || type == "tts") {
            std::erase_if(keep, [](const TreeFile* f) {
                const auto l = ascii_lower(f->path);
                for (const char* s : {".wav", ".mp3", ".flac", ".pt", ".pth", ".bin", ".onnx", ".gguf"}) if (l.ends_with(s)) return true;
                return false;
            });
        }
        Json fl = Json::array();
        std::uint64_t kept = 0;
        for (const auto* f : keep) {
            kept += f->size;
            if (!f->path.starts_with('.')) fl.push_back(Json::object({{"path", Json(f->path)}, {"size", u(f->size)}}));
        }
        o.set("files", fl);
        o.set("total", u(kept));
        o.set("fit", fit(kept));
    }
    out.json = std::move(o);
    return out;
}

// ------------------------------------------------------------------ jobs

struct DownloadManager::Job {
    std::string id, repo, kind, dest, label;
    std::vector<DownloadFile> files;
    bool write_main_ref = false;
    bool gated_checked = false;
    std::uint64_t total = 0, done = 0, resumed_bytes = 0;
    std::size_t file_index = 0;
    std::string current;
    std::string status = "queued";   // queued | downloading | done | error | cancelled
    std::optional<std::string> error;
    double started = 0;
    std::optional<double> finished;
    std::stop_source stop;
    std::deque<std::pair<double, std::uint64_t>> samples;

    void sample() {
        const double now = now_seconds();
        samples.emplace_back(now, done);
        while (samples.size() > 2 && now - samples.front().first > 6) samples.pop_front();
    }
    [[nodiscard]] double speed() const {
        if (samples.size() < 2 || status != "downloading") return 0.0;
        const auto& [t0, b0] = samples.front();
        const auto& [t1, b1] = samples.back();
        return std::max(0.0, (static_cast<double>(b1) - static_cast<double>(b0)) / std::max(t1 - t0, 1e-3));
    }
    [[nodiscard]] Json pub() const {
        const double sp = speed();
        const std::uint64_t remaining = total > done ? total - done : 0;
        Json fl = Json::array();
        for (const auto& f : files) fl.push_back(Json(f.path));
        return Json::object({{"id", Json(id)}, {"repo", Json(repo)}, {"label", Json(label)}, {"kind", Json(kind)},
                             {"status", Json(status)}, {"error", error ? Json(*error) : Json()}, {"total", u(total)},
                             {"done", u(total ? std::min(done, total) : done)},
                             {"speed", Json(static_cast<long long>(std::llround(sp)))},
                             {"eta", sp > 1 && status == "downloading" ? Json(static_cast<long long>(std::llround(static_cast<double>(remaining) / sp))) : Json()},
                             {"files", u(files.size())}, {"file_index", u(file_index)}, {"current", Json(current)},
                             {"started", Json(started)}, {"finished", finished ? Json(*finished) : Json()},
                             {"resumed_bytes", u(resumed_bytes)}, {"resumable", Json(kind != "embedding")}, {"file_list", fl}});
    }
    [[nodiscard]] bool running() const { return status == "queued" || status == "downloading"; }
};

DownloadManager::DownloadManager(std::shared_ptr<HubClient> hub, std::shared_ptr<Library> library, Options options)
    : hub_(std::move(hub)), library_(std::move(library)), options_(std::move(options)) {}

DownloadManager::~DownloadManager() { shutdown(); }

void DownloadManager::shutdown() noexcept {
    std::vector<std::pair<std::shared_ptr<Job>, std::jthread>> threads;
    {
        std::lock_guard lock(mu_);
        for (auto& j : jobs_) j->stop.request_stop();
        threads.swap(threads_);
    }
    for (auto& [j, t] : threads) if (t.joinable()) t.join();
}

Json DownloadManager::list() const {
    std::lock_guard lock(mu_);
    std::vector<std::shared_ptr<Job>> v = jobs_;
    std::ranges::stable_sort(v, [](const auto& a, const auto& b) { return a->started > b->started; });
    Json out = Json::array();
    for (const auto& j : v) out.push_back(j->pub());
    return out;
}

bool DownloadManager::active() const { return active_count() > 0; }

std::size_t DownloadManager::active_count() const {
    std::lock_guard lock(mu_);
    return static_cast<std::size_t>(std::ranges::count_if(jobs_, [](const auto& j) { return j->running(); }));
}

stdfs::path DownloadManager::dest_for(std::string_view repo, std::string_view kind) const {
    if (kind == "embedding") return options_.embeddings_dir / text::replace_all(repo, "/", "--");
    return library_->download_root();
}

Result<Json> DownloadManager::start(std::string_view repo, std::vector<DownloadFile> files, std::string_view kind, std::string_view label,
                                    bool write_main_ref) {
    if (files.empty() || files.size() > kMaxJobFiles) return fail("invalid", "Nothing to download.", 400);
    std::lock_guard lock(mu_);
    std::set<std::string> wanted;
    for (const auto& f : files) wanted.insert(f.path);
    for (const auto& j : jobs_) {
        if (j->repo != repo || !j->running()) continue;
        std::set<std::string> have;
        for (const auto& f : j->files) have.insert(f.path);
        if (have == wanted) return j->pub();
    }
    // Reap finished threads; drop the oldest finished jobs above the cap.
    std::erase_if(threads_, [](auto& p) {
        if (p.first->running() || !p.first->finished) return false;
        p.second.join();
        return true;
    });
    while (jobs_.size() >= kMaxJobs) {
        auto it = std::ranges::find_if(jobs_, [](const auto& j) { return !j->running(); });
        if (it == jobs_.end()) return fail("limit", "Too many downloads are running.", 429);
        jobs_.erase(it);
    }
    auto job = std::make_shared<Job>();
    job->id = ids::token_hex(6);
    job->repo = std::string(repo);
    job->kind = std::string(kind);
    job->label = label.empty() ? std::string(repo) : std::string(label);
    job->dest = dest_for(repo, kind).string();
    for (const auto& f : files) job->total += f.size;
    job->files = std::move(files);
    job->write_main_ref = write_main_ref;
    job->started = now_seconds();
    jobs_.push_back(job);
    Json pub = job->pub();
    std::stop_token token = job->stop.get_token();
    threads_.emplace_back(job, std::jthread([this, job, token] { run(job, token); }));
    return pub;
}

std::optional<Json> DownloadManager::resume(std::string_view job_id) {
    std::shared_ptr<Job> old;
    {
        std::lock_guard lock(mu_);
        auto it = std::ranges::find_if(jobs_, [&](const auto& j) { return j->id == job_id; });
        if (it == jobs_.end()) return std::nullopt;
        old = *it;
        if (old->running() || old->status == "done") return old->pub();
        jobs_.erase(it);
    }
    auto r = start(old->repo, old->files, old->kind, old->label, old->write_main_ref);
    if (!r) return old->pub();
    return *r;
}

bool DownloadManager::cancel(std::string_view job_id) {
    std::lock_guard lock(mu_);
    for (const auto& j : jobs_) {
        if (j->id == job_id && j->running()) {
            j->stop.request_stop();
            return true;
        }
    }
    return false;
}

void DownloadManager::dismiss(std::string_view job_id, bool discard_partial) {
    std::shared_ptr<Job> job;
    {
        std::lock_guard lock(mu_);
        auto it = std::ranges::find_if(jobs_, [&](const auto& j) { return j->id == job_id; });
        if (it == jobs_.end() || (*it)->running()) return;
        job = *it;
        jobs_.erase(it);
    }
    if (!discard_partial || job->status == "done" || job->kind == "embedding") return;
    auto folder = netclient::repo_folder_name(job->repo);
    if (!folder) return;
    const stdfs::path blobs = stdfs::path(job->dest) / *folder / "blobs";
    std::error_code ec;
    for (stdfs::directory_iterator it(blobs, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().string();
        if (name.ends_with(".incomplete") && !it->is_symlink()) {
            stdfs::remove(it->path(), ec);
            stdfs::remove(stdfs::path(it->path().string() + std::string(netclient::kMetaSuffix)), ec);
            ec.clear();
        }
    }
}

void DownloadManager::on_done(std::function<void(const Json&)> callback) {
    std::lock_guard lock(mu_);
    callbacks_.push_back(std::move(callback));
}

Status DownloadManager::fetch_one(Job& job, const DownloadFile& file, std::uint64_t base_done, std::stop_token stop) {
    const auto& client = hub_->client();
    const std::string endpoint = hub_->config().endpoint;
    const std::string& rev = file.revision;
    if (!netclient::is_commit_hash(rev))
        return fail("policy", std::format("{} is not downloaded: Astrala only downloads pinned revisions (a commit hash), never a "
                                          "moving branch.", file.path));
    bool check_gated = false;
    {
        std::lock_guard lock(mu_);
        check_gated = !job.gated_checked;
    }
    if (check_gated) {
        auto info = hub_->info(job.repo, stop);
        if (!info) return std::unexpected(info.error());
        if ((*info)["gated"].truthy())
            return fail("policy", std::format("{} is gated on the Hugging Face Hub; Astrala does not download gated models.", job.repo));
        std::lock_guard lock(mu_);
        job.gated_checked = true;
    }
    auto tree = hub_->tree(job.repo, rev, stop);
    if (!tree) return std::unexpected(tree.error());
    auto entry = std::ranges::find_if(*tree, [&](const TreeFile& t) { return t.path == file.path; });
    if (entry == tree->end()) return fail("not_found", std::format("{} is not in {} at {}.", file.path, job.repo, rev));

    // Metadata: HEAD on the resolve URL; relative redirects are followed, the CDN location is not (yet).
    std::string url = std::format("{}/{}/resolve/{}/{}", endpoint, job.repo, rev, encoding::percent_encode(file.path, "/"));
    netclient::Request head;
    head.method = "HEAD";
    head.headers = hub_->auth_headers();
    netclient::Limits limits;
    limits.follow_redirects = false;
    limits.total_timeout = kHubTimeout;
    Result<netclient::ResponseHead> meta = fail("io", "unreachable");
    for (int i = 0; i <= kMaxRelativeRedirects; ++i) {
        head.url = url;
        meta = client.stream(head, limits, netclient::StreamHandlers{}, stop);
        if (!meta) break;
        const auto loc = meta->header("location");
        if (!(meta->status >= 300 && meta->status < 400 && loc)) break;
        if (loc->find("://") != std::string::npos || loc->starts_with("//")) break;
        url = netclient::url_join(url, *loc);
    }
    for (auto& h : head.headers) h.value.assign(h.value.size(), '\0');
    if (!meta) return std::unexpected(meta.error());
    if (meta->status == 404) return fail("not_found", std::format("{}: the file or repository was not found on the Hub.", file.path));
    if (meta->status == 401 || meta->status == 403) return fail("http", "The Hub refused access to this repository.");
    if (meta->status >= 400) return fail("http", std::format("The Hub answered {}.", meta->status));
    if (meta->header("x-repo-commit").value_or("") != rev)
        return fail("policy", std::format("{}: the Hub answered for another commit than the pinned {}.", file.path, rev));
    const std::string etag = normalize_etag(meta->header("x-linked-etag").or_else([&] { return meta->header("etag"); }).value_or(""));
    const bool redirect = meta->status >= 300 && meta->status < 400;
    if (const auto st = meta->header("x-linked-size").or_else([&]() -> std::optional<std::string> {
            return redirect ? std::nullopt : meta->header("content-length");
        })) {
        if (*st != std::to_string(entry->size))
            return fail("checksum", std::format("{}: the Hub reports a size that differs from its file list.", file.path));
    }
    const std::string expected_id = entry->sha256 ? *entry->sha256 : entry->oid;
    if (etag != expected_id || !(is_hex(etag, 64) || is_hex(etag, 40)))
        return fail("checksum", std::format("{}: the Hub reports a checksum that differs from its file list.", file.path));
    const auto loc = meta->header("location");
    const std::string location = loc ? netclient::url_join(url, *loc) : url;

    netclient::DownloadOptions d;
    d.url = location;
    if (location.starts_with(endpoint + "/")) d.headers = hub_->auth_headers();   // the token goes to the Hub only
    struct Wipe {
        std::vector<Header>& h;
        ~Wipe() { for (auto& x : h) x.value.assign(x.value.size(), '\0'); }
    } wipe{d.headers};
    d.root = job.dest;
    d.expected_size = entry->size;
    if (entry->sha256) d.expected_sha256 = *entry->sha256;
    d.max_attempts = options_.max_attempts;
    d.backoff_initial = options_.backoff_initial;
    d.on_progress = [&](const netclient::DownloadProgress& p) {
        std::lock_guard lock(mu_);
        job.done = base_done + p.bytes;
        job.sample();
    };
    const bool local_dir = job.kind == "embedding";
    stdfs::path final_rel, pointer_rel, folder_rel;
    if (local_dir) {
        if (auto ok = netclient::contained_path(job.dest, file.path); !ok) return std::unexpected(ok.error());
        final_rel = file.path;
        d.relative = stdfs::path(".cache/huggingface/download") / (file.path + ".verified");
        d.partial_relative = stdfs::path(".cache/huggingface/download") / (file.path + ".incomplete");
    } else {
        auto folder = netclient::repo_folder_name(job.repo);
        if (!folder) return std::unexpected(folder.error());
        folder_rel = *folder;
        final_rel = folder_rel / "blobs" / etag;
        pointer_rel = folder_rel / "snapshots" / rev / file.path;
        if (auto ok = netclient::contained_path(job.dest, pointer_rel); !ok) return std::unexpected(ok.error());
        d.relative = final_rel;
        d.partial_relative = folder_rel / "blobs" / (etag + std::string(netclient::kPartialSuffix));
    }
    auto r = netclient::download_file(client, d, stop);
    if (!r) return std::unexpected(r.error());
    {
        std::lock_guard lock(mu_);
        job.resumed_bytes += r->resumed_bytes;
    }
    const stdfs::path got = stdfs::path(job.dest) / d.relative;
    std::error_code ec;
    auto discard = [&](Error e) -> Status {
        stdfs::remove(got, ec);
        return std::unexpected(std::move(e));
    };
    // Verification before the file becomes visible: size, then SHA-256 (LFS; download_file checked it) or git id.
    if (r->size != entry->size)
        return discard(Error{"checksum", std::format("{}: the download did not match the size the Hub lists and was discarded. "
                                                     "Start it again.", file.path), 502});
    if (!entry->sha256) {
        auto id = git_blob_id(got);
        if (!id || *id != entry->oid)
            return discard(Error{"checksum", std::format("{}: the download did not match the checksum the Hub lists and was "
                                                         "discarded. Start it again.", file.path), 502});
    }
    if (kind_of(file.path) == FileKind::weights && content_is_pickle(got))
        return discard(Error{"policy", std::format("{} is not downloaded: it holds pickle content under a safetensors or GGUF "
                                                   "name.", file.path), 422});
    if (local_dir) {
        if (auto ok = netclient::make_parent_dirs(job.dest, final_rel); !ok) return discard(ok.error());
#if ASTRALA_WINDOWS
        std::error_code mv;
        stdfs::rename(got, stdfs::path(job.dest) / final_rel, mv);   // MoveFileEx with REPLACE_EXISTING, as rename(2) replaces
        if (mv)
#else
        if (::rename(got.c_str(), (stdfs::path(job.dest) / final_rel).c_str()) != 0)
#endif
            return discard(Error{"io", std::format("{}: the file could not be moved into place.", file.path), 500});
        return {};
    }
    // Link snapshots/<commit>/<path> -> ../../blobs/<etag> (relative, as huggingface_hub).
    if (auto ok = netclient::make_parent_dirs(job.dest, pointer_rel); !ok) return std::unexpected(ok.error());
    const stdfs::path pointer = stdfs::path(job.dest) / pointer_rel;
    std::string target;
    const auto depth = static_cast<std::size_t>(std::ranges::count(file.path, '/')) + 1;
    for (std::size_t i = 0; i < depth + 1; ++i) target += "../";
    target += "blobs/" + etag;
#if ASTRALA_WINDOWS
    // Windows: a symbolic link needs a privilege (or developer mode), so the snapshot entry is a hard link to the blob
    // (same volume, no privilege, no second copy of the data), as huggingface_hub falls back to when it cannot link.
    (void)target;
    {
        std::error_code lec;
        const auto st = stdfs::symlink_status(pointer, lec);
        if (!lec && stdfs::exists(st)) {
            if (!stdfs::is_symlink(st) && !stdfs::is_regular_file(st))
                return fail("io", std::format("{}: the snapshot entry is not a file.", file.path));
            const DWORD a = ::GetFileAttributesW(pointer.c_str());
            if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0)
                return fail("io", std::format("{}: the snapshot entry is not a file.", file.path));
            stdfs::remove(pointer, lec);
        }
        const stdfs::path blob = stdfs::path(job.dest) / folder_rel / "blobs" / etag;
        if (::CreateHardLinkW(pointer.c_str(), blob.c_str(), nullptr) == FALSE)
            return fail("io", std::format("{}: the snapshot link could not be made.", file.path));
    }
#else
    struct stat pst {};
    if (::lstat(pointer.c_str(), &pst) == 0) {
        if (!S_ISLNK(pst.st_mode) && !S_ISREG(pst.st_mode)) return fail("io", std::format("{}: the snapshot entry is not a file.", file.path));
        ::unlink(pointer.c_str());
    }
    if (::symlink(target.c_str(), pointer.c_str()) != 0) return fail("io", std::format("{}: the snapshot link could not be made.", file.path));
#endif
    if (job.write_main_ref) {
        if (auto ok = netclient::make_parent_dirs(job.dest, folder_rel / "refs" / "main"); !ok) return std::unexpected(ok.error());
        if (auto ok = fs::write_file_atomic(stdfs::path(job.dest) / folder_rel / "refs" / "main", rev, 0644); !ok) return ok;
    }
    return {};
}

void DownloadManager::run(std::shared_ptr<Job> job, std::stop_token stop) {
    std::vector<DownloadFile> files;
    {
        std::lock_guard lock(mu_);
        job->status = "downloading";
        files = job->files;
    }
    std::uint64_t base_done = 0;
    std::string status = "done";
    std::optional<std::string> error;
    for (std::size_t i = 0; i < files.size(); ++i) {
        const auto& f = files[i];
        if (stop.stop_requested()) {
            status = "cancelled";
            break;
        }
        {
            std::lock_guard lock(mu_);
            job->file_index = i;
            job->current = f.path;
        }
        if (!downloadable(f.path)) {
            status = "error";
            error = std::format("RuntimeError: {} is not downloaded: Astrala only fetches safetensors and GGUF weights and data "
                                "files, never pickle or code files.", f.path);
            break;
        }
        auto ok = fetch_one(*job, f, base_done, stop);
        if (!ok) {
            if (ok.error().code == "cancelled" || stop.stop_requested()) {
                status = "cancelled";
            } else {
                status = "error";
                const auto& c = ok.error().code;
                const char* cls = c == "policy" ? "RuntimeError" : (c == "checksum" || c == "size" || c == "io" || c == "space") ? "OSError" : "DownloadError";
                error = std::format("{}: {}", cls, text::truncate_utf8(ok.error().message, 400));
            }
            break;
        }
        base_done += f.size;
        std::lock_guard lock(mu_);
        job->done = base_done;
        job->sample();
    }
    Json pub;
    std::vector<std::function<void(const Json&)>> callbacks;
    double started = 0, finished = 0;
    std::uint64_t bytes = 0;
    {
        std::lock_guard lock(mu_);
        job->status = status;
        job->error = error;
        job->finished = now_seconds();
        finished = *job->finished;
        started = job->started;
        bytes = job->done > job->resumed_bytes ? job->done - job->resumed_bytes : 0;
        pub = job->pub();
        callbacks = callbacks_;
    }
    library_->invalidate();
    if (options_.db != nullptr) {
        (void)options_.db->execute("INSERT INTO downloads (ts, repo, files, bytes, seconds, status) VALUES (?, ?, ?, ?, ?, ?)",
                                   {db::Value(now_seconds()), db::Value(job->repo), db::Value(static_cast<std::int64_t>(files.size())),
                                    db::Value(static_cast<std::int64_t>(bytes)),
                                    db::Value(std::round((finished - started) * 100) / 100), db::Value(status)});
    }
    if (status == "done") {
        (void)library_->scan(0);
        for (const auto& cb : callbacks) cb(pub);
    }
}

}   // namespace astrala::feat_localmodels
