// Python reference: astrala/knowledge.py Knowledge (sources, stats, add_source, remove_source, delete_kb, copy_kb,
// _fetch_url, _doc_from_bytes, _load_docs, start_index, cancel, _store_docs, _index_kb, update_docs, _load_index,
// _rank, search), astrala/knowledgex.py (ensure, store_meta, apply_edits, rewrite_queries), astrala/rerank.py
// (rerank, model_scores), astrala/crawler.py crawl_source, astrala/tools.py inside_any / in_data_folder,
// astrala/studio.py (owner_of_kb, get, set_kb_embedded) through studio_adapter.cpp.
#include <fcntl.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <format>
#include <limits>
#include <set>

#include "astrala/base/fs.hpp"
#include "astrala/base/pathsep.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/db/vectors.hpp"
#include "astrala/feat_knowledge/crawler.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/feat_knowledge/text.hpp"
#include "kb_internal.hpp"

namespace astrala::feat_knowledge {

namespace stdfs = std::filesystem;
using detail::py_error;

// ------------------------------------------------------------------------------------------------ small helpers

namespace detail {

double now() noexcept {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string py_error_text(const Error& e) {
    std::string name = e.code;
    if (name.empty() || !(name[0] >= 'A' && name[0] <= 'Z')) {
        if (name == "not_found") name = "FileNotFoundError";
        else if (name == "timeout") name = "TimeoutError";
        else if (name == "cancelled") name = "CancelledError";
        else if (name == "io") name = "OSError";
        else if (name == "blocked" || name == "forbidden" || name == "permission") name = "PermissionError";
        else if (name == "unavailable" || name == "internal") name = "RuntimeError";
        else name = "ValueError";
    }
    return name + ": " + e.message;
}

std::string py_path_str(std::string_view raw) {
    std::string s(raw);
    if (s == "~" || s.starts_with("~/")) {
        if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') s = std::string(home) + s.substr(1);
    }
    if (s.empty()) return ".";
    const bool abs = s.starts_with('/');
    const bool two = s.starts_with("//") && !s.starts_with("///");
    std::vector<std::string> parts;
    std::size_t i = 0;
    while (i <= s.size()) {
        const std::size_t j = std::min(s.find('/', i), s.size());
        const std::string part = s.substr(i, j - i);
        if (!part.empty() && part != ".") parts.push_back(part);
        i = j + 1;
    }
    std::string out = two ? "//" : abs ? "/" : "";
    for (std::size_t k = 0; k < parts.size(); ++k) out += (k ? "/" : "") + parts[k];
    return out.empty() ? "." : out;
}

stdfs::path py_resolve(const stdfs::path& p) {
    std::error_code ec;
    stdfs::path abs = p.is_absolute() ? p : stdfs::current_path(ec) / p;
    // resolve the longest existing prefix, then append the rest lexically (Path.resolve(strict=False))
    stdfs::path existing = abs, rest;
    while (!existing.empty() && !stdfs::exists(existing, ec)) {
        rest = existing.filename() / rest;
        if (existing == existing.parent_path()) break;
        existing = existing.parent_path();
    }
    stdfs::path real = stdfs::canonical(existing, ec);
    if (ec) real = existing;
    return (rest.empty() ? real : real / rest).lexically_normal();
}

}   // namespace detail

namespace {

using detail::now;

constexpr std::string_view kTextExt[] = {".txt", ".md", ".markdown", ".rst", ".py", ".js", ".ts", ".tsx", ".jsx", ".json", ".yaml", ".yml",
                                         ".toml", ".ini", ".cfg", ".csv", ".tsv", ".html", ".htm", ".xml", ".css", ".sh", ".zsh", ".c",
                                         ".h", ".cpp", ".hpp", ".rs", ".go", ".java", ".kt", ".swift", ".rb", ".php", ".sql", ".tex",
                                         ".org", ".log", ".pdf", ".docx", ".pptx", ".xlsx", ".epub", ".eml", ".rtf", ".jsonl", ".ndjson"};
constexpr std::string_view kImageExt[] = {".png", ".jpg", ".jpeg", ".tif", ".tiff", ".heic", ".bmp", ".gif", ".webp"};
constexpr std::string_view kAudioExt[] = {".mp3", ".wav", ".m4a", ".flac", ".ogg", ".aac", ".webm"};
constexpr std::string_view kSkipDirs[] = {".git", "node_modules", ".venv", "venv", "__pycache__", ".cache", "Library", ".Trash"};
constexpr std::string_view kSchema =
#include "schema.sql.inc"
    ;

template <class R>
bool among(const R& range, std::string_view v) {
    return std::find(std::begin(range), std::end(range), v) != std::end(range);
}

// Path(name).suffix.lower()
std::string suffix_lower(std::string_view name) {
    const auto slash = astrala::text::last_separator(name);
    const std::string_view base = slash == std::string_view::npos ? name : name.substr(slash + 1);
    const auto dot = base.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 == base.size()) return {};
    return to_utf8(py_lower(to_u32(base.substr(dot))));
}

std::string cp_prefix(std::string_view s, std::size_t n) { return prefix_chars(s, n); }

Json row_json(const db::Row& r) { return db::to_json(r, db::BlobPolicy::omit).value_or(Json::object()); }

Json rows_json(const std::vector<db::Row>& rows) {
    Json out = Json::array();
    for (const auto& r : rows) out.push_back(row_json(r));
    return out;
}

std::string py_dumps(const Json& v) { return python_json_dumps(v, PythonDumpOptions{}); }

double mtime_of(const FileStat& st) { return st.mtime(); }
std::string sig_of(const FileStat& st) { return std::format("{}:{}", st.mtime_ns(), static_cast<long long>(st.size)); }

Result<std::string> read_small(const stdfs::path& p, std::uint64_t cap) {
    auto r = fs::read_file(p, cap + 1);
    if (!r) return std::unexpected(r.error());
    if (r->size() > cap) return std::unexpected(py_error("ValueError", "File is larger than 20 MB."));
    return std::move(*r);
}

bool kb_id_ok(std::string_view id) {
    if (id.empty() || id.size() > 64) return false;
    return std::all_of(id.begin(), id.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'; });
}

// One chunk row on its way to the database (knowledge._store_docs rows + apply_edits flags).
struct ChunkRow {
    std::string title, doc, locator, text;
    std::optional<std::string> url;
    std::int64_t ord = 0;
    std::optional<std::int64_t> start, end, page;
    bool disabled = false, edited = false;
};

db::Value opt_value(const std::optional<std::int64_t>& v) { return v ? db::Value(static_cast<long long>(*v)) : db::Value(); }
db::Value opt_value(const std::optional<std::string>& v) { return v ? db::Value(*v) : db::Value(); }
db::Value json_scalar(const Json& v) {
    if (v.is_null()) return {};
    if (v.is_bool()) return db::Value(v.bool_or(false));
    if (v.is_int()) return db::Value(static_cast<long long>(v.int_or(0)));
    if (v.is_number()) return db::Value(v.double_or(0));
    if (v.is_string()) return db::Value(v.str());
    return db::Value(py_dumps(v));
}

}   // namespace

// ------------------------------------------------------------------------------------------------ data folder

bool in_data_folder(const stdfs::path& p, const stdfs::path& data_dir) {
    // tools.inside_any(p, [DATA])
    std::error_code ec;
    stdfs::path rp;
    try {
        rp = detail::py_resolve(stdfs::path(detail::py_path_str(p.string())));
    } catch (...) {
        return true;
    }
    const stdfs::path fr = detail::py_resolve(data_dir);
    std::string spelled = to_utf8(py_lower(to_u32(fr.generic_string())));   // casefold ~ lower for paths; '/' separators everywhere
    while (spelled.size() > 1 && spelled.ends_with('/')) spelled.pop_back();
    const std::string low = to_utf8(py_lower(to_u32(rp.generic_string())));
    if (low == spelled || low.starts_with(spelled == "/" ? spelled : spelled + "/")) return true;
    const auto ds = stat_path(fr);
    if (!ds) return false;
    for (stdfs::path q = rp;; q = q.parent_path()) {
        if (const auto st = stat_path(q)) {
            if (st->dev == ds->dev && st->ino == ds->ino) return true;
        } else if (errno != ENOENT && errno != ENOTDIR) {
            return true;
        }
        if (q == q.parent_path() || q.empty()) break;
    }
    return false;
}

// ------------------------------------------------------------------------------------------------ the index


KnowledgeStore::KnowledgeStore(app::Services* svc, db::Database& db, app::Embeddings& embeddings, KnowledgeOptions options)
    : svc_(svc), db_(&db), emb_(&embeddings), opt_(std::move(options)) {
    (void)db_->script(kSchema);   // knowledgex.ensure
}

KnowledgeStore::~KnowledgeStore() { stop_all(); }

void KnowledgeStore::stop_all() {
    std::map<std::string, std::jthread, std::less<>> threads;
    {
        const std::lock_guard lock(mu_);
        threads.swap(threads_);
    }
    for (auto& [_, t] : threads) t.request_stop();
    threads.clear();   // joins
}

void KnowledgeStore::set_transcriber(Transcriber t) {
    const std::lock_guard lock(mu_);
    transcriber_ = std::move(t);
}

void KnowledgeStore::set_job(const std::string& kb_id, const std::function<void(Json&)>& fn) {
    const std::lock_guard lock(mu_);
    if (auto it = jobs_.find(kb_id); it != jobs_.end()) fn(it->second);
}

Json KnowledgeStore::job(std::string_view kb_id) const {
    const std::lock_guard lock(mu_);
    if (auto it = jobs_.find(kb_id); it != jobs_.end()) return it->second;
    return Json();
}

void KnowledgeStore::forget_index(std::string_view kb_id) {
    const std::lock_guard lock(mu_);
    if (auto it = index_.find(kb_id); it != index_.end()) index_.erase(it);
}

// ---- sources

Result<Json> KnowledgeStore::sources(std::string_view kb_id) {
    auto rows = db_->query("SELECT * FROM kb_sources WHERE kb_id=? ORDER BY updated", {db::Value(kb_id)});
    if (!rows) return std::unexpected(rows.error());
    return rows_json(*rows);
}

Result<Json> KnowledgeStore::stats(std::string_view kb_id) {
    auto row = db_->one("SELECT COUNT(*) n, SUM(emb IS NOT NULL) e, COALESCE(SUM(LENGTH(text)),0) chars FROM kb_chunks WHERE kb_id=?",
                        {db::Value(kb_id)});
    auto n = db_->one("SELECT COUNT(*) n FROM kb_sources WHERE kb_id=?", {db::Value(kb_id)});
    if (!row || !n) return std::unexpected(!row ? row.error() : n.error());
    return Json::object({{"chunks", (*row)->int_or("n", 0)}, {"embedded", (*row)->int_or("e", 0)}, {"chars", (*row)->int_or("chars", 0)},
                         {"source_count", (*n)->int_or("n", 0)}, {"job", job(kb_id)}});
}

Result<Json> KnowledgeStore::add_source(std::string_view kb_id, std::string_view kind, std::string_view ref_in, std::string_view title,
                                        std::optional<std::string_view> data_in) {
    static constexpr std::string_view kKinds[] = {"file", "folder", "text", "url", "upload", "crawl"};
    if (!among(kKinds, kind)) return std::unexpected(py_error("ValueError", "Unknown source type."));
    const std::string sid = ids::token_hex(6);
    std::string ref(ref_in);
    std::optional<std::string> data;
    if (data_in) data = std::string(*data_in);
    if (kind == "url" || kind == "crawl") {
        const std::string low = text::to_lower_ascii(ref.substr(0, 8));
        if (!(low.starts_with("http://") || low.starts_with("https://"))) return std::unexpected(py_error("ValueError", "Enter a full http(s) URL."));
    } else if (kind == "file" || kind == "folder") {
        const std::string shown = detail::py_path_str(ref);
        std::error_code ec;
        if (kind == "file" && !stdfs::is_regular_file(shown, ec)) return std::unexpected(py_error("ValueError", "No such file: " + shown));
        if (kind == "folder" && !stdfs::is_directory(shown, ec)) return std::unexpected(py_error("ValueError", "No such folder: " + shown));
        if (in_data_folder(shown, opt_.data_dir))
            return std::unexpected(py_error("ValueError", "Astrala's data folder cannot be added to a knowledge base."));
        ref = detail::py_resolve(shown).string();
    } else {
        if (!kb_id_ok(kb_id)) return std::unexpected(py_error("ValueError", "Nothing to add."));
        const stdfs::path folder = opt_.kb_files / std::string(kb_id);
        if (auto st = fs::create_directories(folder, 0700); !st) return std::unexpected(st.error());
        std::string safe = std::string(title.empty() ? (kind == "text" ? "pasted.txt" : "upload") : title);
        {
            std::string out;
            bool run = false;
            for (const char c : safe) {
                const bool ok = std::isalnum(static_cast<unsigned char>(c)) != 0 && static_cast<unsigned char>(c) < 0x80;
                if (ok || c == '.' || c == '_' || c == '-') {
                    out += c;
                    run = false;
                } else if (!run) {
                    out += '_';
                    run = true;
                }
            }
            safe = out.substr(0, 80);
        }
        if (kind == "text") {
            data = ref;
            if (!(safe.ends_with(".txt") || safe.ends_with(".md"))) safe += ".txt";
        }
        if (!data || data->empty()) return std::unexpected(py_error("ValueError", "Nothing to add."));
        if (data->size() > kMaxFileBytes) return std::unexpected(py_error("ValueError", "That file is larger than 20 MB."));
        const std::string fname = sid + "-" + safe;
        auto fd = fs::open_beneath(folder, fname, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (!fd) return std::unexpected(fd.error());
        if (auto st = fd->write_all(*data); !st) return std::unexpected(st.error());
        ref = (folder / fname).string();
    }
    std::string name = stdfs::path(ref).filename().string();
    const std::string shown_title = !title.empty() ? std::string(title) : !name.empty() ? name : ref;
    const double t = now();
    const std::int64_t bytes = data ? static_cast<std::int64_t>(data->size()) : 0;
    auto ins = db_->insert("kb_sources", {{"id", db::Value(sid)}, {"kb_id", db::Value(kb_id)}, {"kind", db::Value(kind)},
                                          {"ref", db::Value(ref)}, {"title", db::Value(shown_title)}, {"status", db::Value("pending")},
                                          {"chunks", db::Value(0)}, {"bytes", db::Value(static_cast<long long>(bytes))},
                                          {"error", db::Value()}, {"updated", db::Value(t)}});
    if (!ins) return std::unexpected(ins.error());
    return Json::object({{"id", sid}, {"kb_id", std::string(kb_id)}, {"kind", std::string(kind)}, {"ref", ref}, {"title", shown_title},
                         {"status", "pending"}, {"chunks", 0}, {"bytes", bytes}, {"error", Json()}, {"updated", t}});
}

namespace {
bool inside_kb_files(const stdfs::path& kb_files, const stdfs::path& p) {
    const stdfs::path base = detail::py_resolve(kb_files), rp = detail::py_resolve(p);
    for (stdfs::path q = rp.parent_path(); !q.empty(); q = q.parent_path()) {
        if (q == base) return true;
        if (q == q.parent_path()) break;
    }
    return false;
}
}   // namespace

Status KnowledgeStore::remove_source(std::string_view kb_id, std::string_view source_id) {
    auto row = db_->one("SELECT * FROM kb_sources WHERE id=? AND kb_id=?", {db::Value(source_id), db::Value(kb_id)});
    if (!row) return std::unexpected(row.error());
    if (!*row) return {};
    const std::string kind((*row)->text_or("kind", ""));
    if (kind == "text" || kind == "upload") {
        const stdfs::path p((*row)->text_or("ref", ""));
        if (!p.empty() && inside_kb_files(opt_.kb_files, p)) {
            std::error_code ec;
            stdfs::remove(p, ec);
        }
    }
    for (const std::string_view sql : {"DELETE FROM kb_chunks WHERE source_id=?", "DELETE FROM kb_sources WHERE id=?",
                                       "DELETE FROM kbx_chunks WHERE source_id=?", "DELETE FROM kbx_docs WHERE source_id=?",
                                       "DELETE FROM kbx_sources WHERE source_id=?", "DELETE FROM kbx_edits WHERE source_id=?",
                                       "DELETE FROM kbx_pages WHERE source_id=?"})
        if (auto r = db_->execute(sql, {db::Value(source_id)}); !r) return std::unexpected(r.error());
    forget_index(kb_id);
    return {};
}

Status KnowledgeStore::delete_kb(std::string_view kb_id) {
    cancel(kb_id);
    wait(kb_id);
    const db::Value id(kb_id);
    for (const std::string_view sql :
         {"DELETE FROM kb_chunks WHERE kb_id=?", "DELETE FROM kbx_edits WHERE source_id IN (SELECT id FROM kb_sources WHERE kb_id=?)",
          "DELETE FROM kbx_pages WHERE source_id IN (SELECT id FROM kb_sources WHERE kb_id=?)", "DELETE FROM kb_sources WHERE kb_id=?",
          "DELETE FROM kbx_chunks WHERE kb_id=?", "DELETE FROM kbx_docs WHERE kb_id=?", "DELETE FROM kbx_sources WHERE kb_id=?",
          "DELETE FROM kbx_testsets WHERE kb_id=?"})
        if (auto r = db_->execute(sql, {id}); !r) return std::unexpected(r.error());
    if (kb_id_ok(kb_id)) {
        const stdfs::path folder = opt_.kb_files / std::string(kb_id);
        std::error_code ec;
        if (stdfs::is_directory(folder, ec) && !stdfs::is_symlink(folder, ec) && inside_kb_files(opt_.kb_files, folder))
            stdfs::remove_all(folder, ec);
    }
    const std::lock_guard lock(mu_);
    if (auto it = index_.find(kb_id); it != index_.end()) index_.erase(it);
    if (auto it = jobs_.find(kb_id); it != jobs_.end()) jobs_.erase(it);
    return {};
}

Status KnowledgeStore::copy_kb(std::string_view old_id, std::string_view new_id) {
    auto rows = db_->query("SELECT * FROM kb_sources WHERE kb_id=? ORDER BY updated", {db::Value(old_id)});
    if (!rows) return std::unexpected(rows.error());
    std::map<std::string, std::string> mapping;
    for (const auto& s : *rows) {
        const std::string nid = ids::token_hex(6);
        const std::string sid(s.text_or("id", ""));
        mapping[sid] = nid;
        std::string ref(s.text_or("ref", ""));
        const std::string kind(s.text_or("kind", ""));
        std::error_code ec;
        if ((kind == "text" || kind == "upload") && stdfs::is_regular_file(ref, ec) && kb_id_ok(new_id)) {
            const stdfs::path folder = opt_.kb_files / std::string(new_id);
            if (auto st = fs::create_directories(folder, 0700); !st) return std::unexpected(st.error());
            const std::string fname = stdfs::path(ref).filename().string();
            const auto dash = fname.find('-');
            const std::string dest_name = nid + "-" + (dash == std::string::npos ? fname : fname.substr(dash + 1));
            auto bytes = fs::read_file(ref, kMaxFileBytes + 1);
            if (!bytes) return std::unexpected(bytes.error());
            auto fd = fs::open_beneath(folder, dest_name, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (!fd) return std::unexpected(fd.error());
            if (auto st = fd->write_all(*bytes); !st) return std::unexpected(st.error());
            ref = (folder / dest_name).string();
        }
        db::NamedParams row;
        const auto names = s.names();
        for (std::size_t i = 0; i < names.size(); ++i) {
            const std::string& n = names[i];
            row.emplace_back(n, n == "id" ? db::Value(nid) : n == "kb_id" ? db::Value(new_id) : n == "ref" ? db::Value(ref) : s.at(i));
        }
        if (auto r = db_->insert("kb_sources", row); !r) return std::unexpected(r.error());
    }
    auto chunks = db_->query("SELECT source_id,title,locator,ord,text,emb FROM kb_chunks WHERE kb_id=?", {db::Value(old_id)});
    if (!chunks) return std::unexpected(chunks.error());
    std::vector<db::Params> params;
    for (const auto& r : *chunks) {
        const std::string sid(r.text_or("source_id", ""));
        params.push_back({db::Value(new_id), db::Value(mapping.contains(sid) ? mapping[sid] : sid), r["title"], r["locator"], r["ord"],
                          r["text"], r["emb"]});
    }
    if (auto r = db_->executemany("INSERT INTO kb_chunks (kb_id,source_id,title,locator,ord,text,emb) VALUES (?,?,?,?,?,?,?)", params); !r)
        return std::unexpected(r.error());
    return {};
}

// ---- documents

Result<Json> KnowledgeStore::doc_from_bytes(std::string_view name, std::string_view data, std::stop_token stop) {
    const std::string ext = suffix_lower(name);
    if (among(kAudioExt, ext)) {
        Transcriber t;
        {
            const std::lock_guard lock(mu_);
            t = transcriber_;
        }
        if (!t) return std::unexpected(py_error("ValueError", "No speech-to-text model is set up, so audio cannot be indexed."));
        auto text_r = t(data, name, stop);
        if (!text_r) return std::unexpected(text_r.error());
        return Json::object({{"text", to_utf8(py_strip(to_u32(*text_r)))}, {"type", "audio"}});
    }
    return detail::extract_doc(opt_, name, data, stop);
}

namespace {

Json merged(Json d, std::initializer_list<std::pair<std::string_view, Json>> extra) {
    if (!d.is_object()) d = Json::object();
    for (const auto& [k, v] : extra) d.set(k, v);
    return d;
}

Json date_or(const Json& d, std::optional<double> fallback) {
    if (auto x = parse_date(d["date"])) return *x;
    return fallback ? Json(*fallback) : Json();
}

}   // namespace

Result<std::vector<Json>> KnowledgeStore::load_docs(const Json& src, const std::optional<std::vector<std::string>>& only, std::stop_token stop,
                                                    const std::function<void(std::string)>& progress) {
    const std::string kind = src["kind"].str(), ref = src["ref"].str(), stitle = src["title"].is_string() ? src["title"].str() : "";
    if (kind == "url") {
        const netclient::Client client(opt_.guard_urls ? netclient::Policy::public_only() : netclient::Policy::local_owner(), [&] {
            auto o = opt_.client;
            if (!opt_.guard_urls) o.user_agent = "Mozilla/5.0 (Macintosh) Astrala/2.0";
            return o;
        }());
        netclient::Limits lim;
        lim.max_body = kMaxFileBytes;
        lim.truncate_oversize = false;
        lim.total_timeout = std::chrono::seconds(30);
        auto r = client.fetch(netclient::Request{.method = "GET", .url = ref,
                                                 .headers = {{"Accept", "text/html,text/plain,application/pdf;q=0.9,*/*;q=0.5"}},
                                                 .body = {}, .body_reader = {}, .body_size = {}},
                              lim, stop);
        if (!r) {
            if (r.error().code == "cancelled") return std::unexpected(r.error());
            return std::unexpected(py_error("ValueError", "That address is not allowed or could not be read: " + r.error().message));
        }
        if (r->status >= 400) return std::unexpected(py_error("ValueError", std::format("The page answered with HTTP {}.", r->status)));
        const std::string ctype = r->header("content-type").value_or("");
        const bool pdf = ctype.find("pdf") != std::string::npos, html = ctype.find("html") != std::string::npos;
        auto d = detail::extract_doc(opt_, pdf ? "page.pdf" : html ? "page.html" : "page.txt", r->body, stop);
        if (!d) return std::unexpected(d.error());
        const Json title = !stitle.empty() ? Json(stitle) : (*d)["title"].truthy() ? (*d)["title"] : Json(ref);
        std::optional<double> lm;
        if (auto h = r->header("last-modified")) lm = parse_date(Json(*h));
        return std::vector<Json>{merged(*d, {{"doc", ref}, {"title", title}, {"url", ref}, {"type", pdf ? "pdf" : html ? "html" : "text"},
                                             {"date", date_or(*d, lm)}})};
    }
    if (kind == "crawl") {
        // crawler.crawl_source
        auto meta = db_->one("SELECT options FROM kbx_sources WHERE source_id=?", {db::Value(src["id"].str())});
        Json optj = Json::object();
        if (meta && *meta && !(*meta)->is_null("options")) {
            if (auto j = Json::parse((*meta)->text_or("options", "")); j && j->is_object()) optj = *j;
        }
        auto opts = CrawlOptions::from_json(optj, opt_.guard_urls);
        if (!opts) return std::unexpected(py_error("ValueError", opts.error().message));
        if (opt_.crawl_min_delay >= 0) opts->delay = opt_.crawl_min_delay;
        PreviousPages prev;
        auto prows = db_->query("SELECT url, etag, modified, hash, title, body, links FROM kbx_pages WHERE source_id=?", {db::Value(src["id"].str())});
        if (prows) {
            for (const auto& r : *prows) {
                if (r.is_null("body")) continue;   // prev.get("body") is None: downloaded again
                CrawledPage p;
                p.url = std::string(r.text_or("url", ""));
                p.title = std::string(r.text_or("title", ""));
                p.text = std::string(r.text_or("body", ""));
                if (!r.is_null("etag")) p.etag = std::string(r.text_or("etag", ""));
                if (!r.is_null("modified")) p.modified = std::string(r.text_or("modified", ""));
                p.hash = std::string(r.text_or("hash", ""));
                if (auto l = Json::parse(r.text_or("links", "")); l && l->is_array())
                    for (const auto& x : l->items())
                        if (x.is_string()) p.links.push_back(x.str());
                prev.emplace(p.url, std::move(p));
            }
        }
        auto crawler = Crawler::make(ref, *opts, opt_.guard_urls, opt_.client, std::move(prev));
        if (!crawler) return std::unexpected(py_error("ValueError", crawler.error().message));
        auto rep = crawler->run(
            stop,
            [&](std::int64_t done, std::int64_t total, std::string_view url) {
                if (progress)
                    progress(std::format("{} (crawling {}/{}{})", stitle, done, total, url.empty() ? std::string() : ": " + cp_prefix(url, 120)));
            },
            [&](std::string_view name, std::string_view body, std::stop_token st) -> Result<std::string> {
                auto d = detail::extract_doc(opt_, name, body, st);
                if (!d) return std::unexpected(d.error());
                return (*d)["text"].str();
            });
        if (stop.stop_requested()) return fail("cancelled", "cancelled", 499);
        const db::Value sid(src["id"].str());
        (void)db_->execute("DELETE FROM kbx_pages WHERE source_id=?", {sid});
        std::vector<db::Params> rows;
        const double t = now();
        for (const auto& p : rep.pages) {
            Json links = Json::array();
            for (const auto& l : p.links) links.push_back(l);
            rows.push_back({sid, db::Value(p.url), opt_value(p.etag), opt_value(p.modified), db::Value(p.hash), db::Value(p.title),
                            db::Value(p.text), db::Value(py_dumps(links)), db::Value(t)});
        }
        if (auto r = db_->executemany("INSERT OR REPLACE INTO kbx_pages (source_id,url,etag,modified,hash,title,body,links,fetched) "
                                      "VALUES (?,?,?,?,?,?,?,?,?)",
                                      rows);
            !r)
            return std::unexpected(r.error());
        std::int64_t c_new = 0, c_changed = 0, c_unchanged = 0;
        for (const auto& p : rep.pages) (p.status == "new" ? c_new : p.status == "changed" ? c_changed : c_unchanged) += 1;
        Json skipped = Json::object();
        for (const auto& [k, n] : rep.skipped) skipped.set(k, n);
        Json errors = Json::array();
        for (std::size_t i = 0; i < rep.errors.size() && i < 20; ++i) errors.push_back(rep.errors[i]);
        const Json state = Json::object({{"pages", static_cast<std::int64_t>(rep.pages.size())}, {"new", c_new}, {"changed", c_changed},
                                         {"unchanged", c_unchanged}, {"skipped", skipped}, {"errors", errors}, {"at", now()}});
        if (auto r = db_->execute("INSERT INTO kbx_sources (source_id,kb_id,state,updated) VALUES (?,?,?,?) "
                                  "ON CONFLICT(source_id) DO UPDATE SET state=excluded.state, updated=excluded.updated",
                                  {sid, db::Value(src["kb_id"].str()), db::Value(py_dumps(state)), db::Value(now())});
            !r)
            return std::unexpected(r.error());
        if (rep.pages.empty()) {
            std::string why;
            if (!rep.errors.empty()) {
                why = " (" + rep.errors[0] + ")";
            } else {
                std::string keys;
                for (const auto& [k, _] : rep.skipped) keys += (keys.empty() ? "" : ", ") + k;
                why = " (skipped: " + (keys.empty() ? std::string("nothing found") : keys) + ")";
            }
            return std::unexpected(py_error("ValueError", "No pages could be crawled" + why));
        }
        std::vector<Json> out;
        for (const auto& p : rep.pages) {
            std::optional<double> d;
            if (p.modified) d = parse_date(Json(*p.modified));
            out.push_back(Json::object({{"doc", p.url}, {"title", p.title}, {"text", p.text}, {"url", p.url}, {"type", "html"},
                                        {"date", d ? Json(*d) : Json()}}));
        }
        return out;
    }
    if (kind == "folder") {
        if (in_data_folder(ref, opt_.data_dir)) return std::unexpected(py_error("PermissionError", "Astrala's data folder cannot be indexed."));
        std::vector<std::pair<std::string, stdfs::path>> files;
        const std::set<std::string> only_set = only ? std::set<std::string>(only->begin(), only->end()) : std::set<std::string>();
        // os.walk(ref) top-down; symlinked folders are listed but not entered
        std::vector<stdfs::path> stack{stdfs::path(ref)};
        bool full = false;
        while (!stack.empty() && !full) {
            if (stop.stop_requested()) return fail("cancelled", "cancelled", 499);
            const stdfs::path root = stack.back();
            stack.pop_back();
            std::vector<std::string> dirs, names;
            std::error_code ec;
            for (stdfs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code e2;
                const std::string n = it->path().filename().string();
                if (it->is_directory(e2)) dirs.push_back(n);
                else names.push_back(n);
            }
            std::ranges::sort(dirs);
            std::ranges::sort(names);
            for (const auto& n : names) {
                const stdfs::path p = root / n;
                std::error_code e3;
                if (stdfs::is_symlink(p, e3) && in_data_folder(p, opt_.data_dir)) continue;
                const std::string ext = suffix_lower(n);
                if (n.starts_with('.') || (!among(kTextExt, ext) && !among(kImageExt, ext) && !among(kAudioExt, ext))) continue;
                const std::string rel = p.lexically_relative(ref).string();
                if (only && !only_set.contains(rel)) continue;
                files.emplace_back(rel, p);
                if (files.size() >= kMaxFolderFiles) {
                    full = true;
                    break;
                }
            }
            std::vector<stdfs::path> next;
            for (const auto& d : dirs) {
                if (among(kSkipDirs, d) || d.starts_with('.') || in_data_folder(root / d, opt_.data_dir)) continue;
                std::error_code e4;
                if (stdfs::is_symlink(root / d, e4)) continue;   // followlinks=False
                next.push_back(root / d);
            }
            for (auto it = next.rbegin(); it != next.rend(); ++it) stack.push_back(*it);
        }
        std::vector<Json> out;
        for (const auto& [rel, p] : files) {
            if (stop.stop_requested()) return fail("cancelled", "cancelled", 499);
            const auto sp = stat_path(p);
            if (!sp || sp->size > kMaxFileBytes) continue;
            const FileStat& st = *sp;
            auto bytes = read_small(p, kMaxFileBytes);
            if (!bytes) continue;
            auto d = doc_from_bytes(p.filename().string(), *bytes, stop);
            if (!d) {
                if (d.error().code == "cancelled") return std::unexpected(d.error());
                continue;
            }
            out.push_back(merged(*d, {{"doc", rel}, {"title", rel}, {"date", date_or(*d, mtime_of(st))}, {"sig", sig_of(st)}}));
        }
        return out;
    }
    const stdfs::path p(ref);
    if (kind == "file" && in_data_folder(p, opt_.data_dir)) return std::unexpected(py_error("PermissionError", "Astrala's data folder cannot be indexed."));
    std::error_code ec;
    if (!stdfs::is_regular_file(p, ec)) return std::unexpected(py_error("FileNotFoundError", "File is missing: " + ref));
    const auto sp = stat_path(p);
    if (!sp) return std::unexpected(py_error("FileNotFoundError", "File is missing: " + ref));
    const FileStat& st = *sp;
    if (st.size > kMaxFileBytes) return std::unexpected(py_error("ValueError", "File is larger than 20 MB."));
    const std::string fname = p.filename().string();
    const std::string title = !stitle.empty() ? stitle : fname;
    std::string name = fname;
    if (kind == "text" || kind == "upload") {
        const auto dash = fname.find('-');
        if (dash != std::string::npos) name = fname.substr(dash + 1);
    }
    auto bytes = read_small(p, kMaxFileBytes);
    if (!bytes) return std::unexpected(bytes.error());
    auto d = doc_from_bytes(name, *bytes, stop);
    if (!d) return std::unexpected(d.error());
    const Json type = (*d)["type"].truthy() ? (*d)["type"] : Json(doc_type(name));
    return std::vector<Json>{merged(*d, {{"doc", title}, {"title", title}, {"date", date_or(*d, mtime_of(st))}, {"type", type}, {"sig", sig_of(st)}})};
}

// ---- storing

Result<bool> KnowledgeStore::store_docs(const Json& kb, const Json& src, std::vector<Json>& docs, const std::optional<std::vector<std::string>>& replace,
                                        std::stop_token stop, const std::function<void(std::string)>& progress, std::string& error_note) {
    const std::string kb_id = kb["id"].str(), sid = src["id"].str(), skind = src["kind"].str();
    const std::string retrieval = kb["retrieval"].str();
    const bool want_vectors = retrieval == "dense" || retrieval == "hybrid";
    bool ok = true;
    std::vector<ChunkRow> rows;
    for (Json& d : docs) {
        d.set("tags", clean_tags(d["tags"]));
        if (!d["type"].truthy()) d.set("type", doc_type(d["doc"].str(), skind));
        const auto chunks = chunk_text(d["text"].str(), static_cast<std::size_t>(kb["chunk_size"].int_or(1200)),
                                       static_cast<std::size_t>(kb["chunk_overlap"].int_or(200)));
        for (std::size_t i = 0; i < chunks.size(); ++i) {
            ChunkRow r;
            r.title = d["title"].is_string() ? d["title"].str() : py_str(d["title"]);
            r.doc = d["doc"].str();
            if (d["url"].is_string()) r.url = d["url"].str();
            r.locator = chunks[i].locator;
            r.ord = static_cast<std::int64_t>(i);
            r.text = chunks[i].text;
            r.start = chunks[i].start;
            r.end = chunks[i].end;
            r.page = chunks[i].page;
            rows.push_back(std::move(r));
        }
    }
    // knowledgex.apply_edits
    if (auto edits = db_->query("SELECT * FROM kbx_edits WHERE source_id=?", {db::Value(sid)}); edits && !edits->empty()) {
        std::map<std::pair<std::string, std::int64_t>, const db::Row*> by;
        for (const auto& e : *edits) by[{std::string(e.text_or("doc", "")), e.int_or("ord", -1)}] = &e;
        for (auto& r : rows) {
            auto it = by.find({r.doc, r.ord});
            if (it == by.end() || it->second->text_or("orig", "") != edit_key(r.text)) continue;
            if (it->second->truthy("text")) {
                r.text = std::string(it->second->text_or("text", ""));
                r.edited = true;
            }
            r.disabled = it->second->truthy("disabled");
        }
    }
    std::vector<db::Value> embs(rows.size());
    if (want_vectors && !rows.empty()) {
        const std::string model = kb["embedding_model"].str();
        for (std::size_t i = 0; i < rows.size(); i += kEmbedBatchRows) {
            if (progress) progress(std::format("{} (embedding {}/{})", src["title"].str(), std::min(i + kEmbedBatchRows, rows.size()), rows.size()));
            std::vector<std::string> batch;
            for (std::size_t j = i; j < std::min(rows.size(), i + kEmbedBatchRows); ++j)
                batch.push_back(rows[j].title.empty() ? rows[j].text : rows[j].title + "\n" + rows[j].text);
            auto vecs = emb_->embed(model, batch, "passage", stop);
            if (!vecs) {
                if (vecs.error().code == "cancelled" || stop.stop_requested()) return fail("cancelled", "cancelled", 499);
                ok = false;
                error_note = "Embeddings unavailable (" + detail::py_error_text(vecs.error()) + "). Indexed for keyword search only.";
                embs.assign(rows.size(), db::Value());
                break;
            }
            for (std::size_t j = 0; j < vecs->size() && i + j < rows.size(); ++j) embs[i + j] = db::floats_to_value((*vecs)[j]);
        }
    }
    if (stop.stop_requested()) return fail("cancelled", "cancelled", 499);
    auto tx = db_->transaction();
    if (!tx) return std::unexpected(tx.error());
    const db::Value vsid(sid), vkb(kb_id);
    if (!replace) {
        if (auto r = db_->execute("DELETE FROM kb_chunks WHERE source_id=?", {vsid}); !r) return std::unexpected(r.error());
    } else {
        for (const auto& name : *replace) {
            if (auto r = db_->execute("DELETE FROM kb_chunks WHERE id IN (SELECT chunk_id FROM kbx_chunks WHERE source_id=? AND doc=?)", {vsid, db::Value(name)}); !r)
                return std::unexpected(r.error());
            if (auto r = db_->execute("DELETE FROM kbx_chunks WHERE source_id=? AND doc=?", {vsid, db::Value(name)}); !r) return std::unexpected(r.error());
        }
    }
    auto before = db_->one("SELECT COALESCE(MAX(id),0) m FROM kb_chunks");
    if (!before) return std::unexpected(before.error());
    const std::int64_t m = (*before)->int_or("m", 0);
    std::vector<db::Params> ins;
    ins.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i)
        ins.push_back({vkb, vsid, db::Value(rows[i].title), db::Value(rows[i].locator), db::Value(static_cast<long long>(rows[i].ord)),
                       db::Value(rows[i].text), embs[i]});
    if (auto r = db_->executemany("INSERT INTO kb_chunks (kb_id,source_id,title,locator,ord,text,emb) VALUES (?,?,?,?,?,?,?)", ins); !r)
        return std::unexpected(r.error());
    auto idrows = db_->query("SELECT id FROM kb_chunks WHERE source_id=? AND id>? ORDER BY id", {vsid, db::Value(static_cast<long long>(m))});
    if (!idrows) return std::unexpected(idrows.error());
    // knowledgex.store_meta
    if (!replace) {
        for (const std::string_view sql : {"DELETE FROM kbx_chunks WHERE source_id=?", "DELETE FROM kbx_docs WHERE source_id=?"})
            if (auto r = db_->execute(sql, {vsid}); !r) return std::unexpected(r.error());
    } else {
        for (const auto& d : *replace)
            if (auto r = db_->execute("DELETE FROM kbx_docs WHERE source_id=? AND doc=?", {vsid, db::Value(d)}); !r) return std::unexpected(r.error());
    }
    std::vector<db::Params> meta;
    for (std::size_t i = 0; i < idrows->size() && i < rows.size(); ++i) {
        const auto& r = rows[i];
        meta.push_back({(*idrows)[i]["id"], vkb, vsid, db::Value(r.doc), opt_value(r.url), opt_value(r.start), opt_value(r.end), opt_value(r.page),
                        db::Value(r.locator), db::Value(r.disabled ? 1 : 0), db::Value(r.edited ? 1 : 0)});
    }
    if (auto r = db_->executemany("INSERT OR REPLACE INTO kbx_chunks (chunk_id,kb_id,source_id,doc,url,pos_start,pos_end,page,heading,disabled,edited) "
                                  "VALUES (?,?,?,?,?,?,?,?,?,?,?)",
                                  meta);
        !r)
        return std::unexpected(r.error());
    std::vector<db::Params> dmeta;
    for (const Json& d : docs) {
        Json tags = d["tags"].truthy() ? d["tags"] : Json::array();
        dmeta.push_back({vsid, db::Value(d["doc"].str()), vkb, json_scalar(d["type"]), json_scalar(d["date"]), db::Value(py_dumps(tags)),
                         json_scalar(d["url"]), json_scalar(d["sig"])});
    }
    if (auto r = db_->executemany("INSERT OR REPLACE INTO kbx_docs (source_id,doc,kb_id,type,date,tags,url,sig) VALUES (?,?,?,?,?,?,?,?)", dmeta); !r)
        return std::unexpected(r.error());
    auto tot = db_->one("SELECT COUNT(*) n, COALESCE(SUM(LENGTH(text)),0) b FROM kb_chunks WHERE source_id=?", {vsid});
    if (!tot) return std::unexpected(tot.error());
    if (auto r = db_->execute("UPDATE kb_sources SET status='indexed', chunks=?, bytes=?, error=NULL, updated=? WHERE id=?",
                              {(**tot)["n"], (**tot)["b"], db::Value(now()), vsid});
        !r)
        return std::unexpected(r.error());
    if (auto c = tx->commit(); !c) return std::unexpected(c.error());
    forget_index(kb_id);
    return ok;
}

// ---- jobs

Json KnowledgeStore::start_index(const Json& kb_in, const std::optional<std::vector<std::string>>& source_ids, OnDone on_done) {
    const Json kb = normalize_kb(kb_in);
    const std::string kb_id = kb["id"].str();
    std::jthread old;
    Json snapshot;
    {
        const std::lock_guard lock(mu_);
        if (auto it = jobs_.find(kb_id); it != jobs_.end() && it->second["state"].str() == "running" && threads_.contains(kb_id)) return it->second;
        if (auto it = threads_.find(kb_id); it != threads_.end()) {
            old = std::move(it->second);
            threads_.erase(it);
        }
        jobs_[kb_id] = Json::object({{"state", "running"}, {"done", 0}, {"total", 0}, {"current", ""}, {"error", Json()}, {"started", now()}});
        snapshot = jobs_[kb_id];
    }
    if (old.joinable()) old.join();   // finished (its job is no longer running)
    std::jthread t([this, kb, source_ids, on_done = std::move(on_done)](std::stop_token st) { run_index(kb, source_ids, on_done, st); });
    {
        const std::lock_guard lock(mu_);
        threads_[kb_id] = std::move(t);
    }
    return snapshot;
}

void KnowledgeStore::cancel(std::string_view kb_id) {
    const std::lock_guard lock(mu_);
    if (auto it = threads_.find(kb_id); it != threads_.end()) it->second.request_stop();
}

void KnowledgeStore::wait(std::string_view kb_id) {
    std::jthread t;
    {
        const std::lock_guard lock(mu_);
        auto it = threads_.find(kb_id);
        if (it == threads_.end() || it->second.get_id() == std::this_thread::get_id()) return;
        t = std::move(it->second);
        threads_.erase(it);
    }
    if (t.joinable()) t.join();
}

void KnowledgeStore::run_index(Json kb, std::optional<std::vector<std::string>> source_ids, OnDone on_done, std::stop_token stop) {
    const std::string kb_id = kb["id"].str();
    const std::string retrieval = kb["retrieval"].str();
    const bool want_vectors = retrieval == "dense" || retrieval == "hybrid";
    bool vectors_ok = want_vectors;
    auto progress = [&](std::string cur) { set_job(kb_id, [&](Json& j) { j.set("current", std::move(cur)); }); };
    auto finish = [&](const std::function<void(Json&)>& fn) {
        set_job(kb_id, [&](Json& j) {
            fn(j);
            j.set("finished", now());
        });
        forget_index(kb_id);
    };
    auto srcs = sources(kb_id);
    if (!srcs) {
        finish([&](Json& j) {
            j.set("state", "error");
            j.set("error", detail::py_error_text(srcs.error()));
        });
        return;
    }
    std::vector<Json> list;
    for (const auto& s : srcs->items()) {
        if (!source_ids || std::find(source_ids->begin(), source_ids->end(), s["id"].str()) != source_ids->end()) list.push_back(s);
    }
    set_job(kb_id, [&](Json& j) { j.set("total", static_cast<std::int64_t>(list.size())); });
    for (std::size_t n = 0; n < list.size(); ++n) {
        if (stop.stop_requested()) break;
        const Json& src = list[n];
        set_job(kb_id, [&](Json& j) {
            j.set("done", static_cast<std::int64_t>(n));
            j.set("current", src["title"]);
        });
        auto docs = load_docs(src, std::nullopt, stop, progress);
        Status st;
        if (docs) {
            std::string note;
            auto r = store_docs(kb, src, *docs, std::nullopt, stop, progress, note);
            if (!r) st = std::unexpected(r.error());
            else if (!*r) {
                vectors_ok = false;
                set_job(kb_id, [&](Json& j) { j.set("error", note); });
            }
        } else {
            st = std::unexpected(docs.error());
        }
        if (stop.stop_requested()) break;
        if (!st) {
            (void)db_->execute("UPDATE kb_sources SET status='error', error=?, updated=? WHERE id=?",
                               {db::Value(cp_prefix(detail::py_error_text(st.error()), 400)), db::Value(now()), db::Value(src["id"].str())});
        }
    }
    if (stop.stop_requested()) {
        finish([](Json& j) { j.set("state", "cancelled"); });
        return;
    }
    set_job(kb_id, [&](Json& j) {
        j.set("state", "done");
        j.set("done", static_cast<std::int64_t>(list.size()));
        j.set("current", "");
    });
    if (on_done) on_done(want_vectors && vectors_ok ? std::optional<std::string>(kb["embedding_model"].str()) : std::nullopt);
    finish([](Json&) {});
}

Result<Json> KnowledgeStore::update_docs(const Json& kb_in, const Json& src, const std::vector<std::string>& changed, const std::vector<std::string>& removed) {
    const Json kb = normalize_kb(kb_in);
    std::vector<Json> docs;
    if (!changed.empty()) {
        auto d = load_docs(src, changed, {}, {});
        if (!d) return std::unexpected(d.error());
        docs = std::move(*d);
    }
    std::vector<std::string> replace(changed);
    replace.insert(replace.end(), removed.begin(), removed.end());
    std::string note;
    auto r = store_docs(kb, src, docs, replace, {}, {}, note);
    if (!r) return std::unexpected(r.error());
    return Json::object({{"changed", static_cast<std::int64_t>(docs.size())}, {"removed", static_cast<std::int64_t>(removed.size())},
                         {"error", note.empty() ? Json() : Json(note)}});
}

// ---- search

Result<std::shared_ptr<const KnowledgeStore::Index>> KnowledgeStore::load_index(const std::string& kb_id, const std::string& ann) {
    auto n = db_->one("SELECT COUNT(*) n, MAX(id) m FROM kb_chunks WHERE kb_id=?", {db::Value(kb_id)});
    if (!n) return std::unexpected(n.error());
    const auto stamp = std::make_tuple((*n)->int_or("n", 0), (*n)->int_or("m", -1), ann);
    {
        const std::lock_guard lock(mu_);
        if (auto it = index_.find(kb_id); it != index_.end() && it->second->stamp == stamp) return it->second;
    }
    auto rows = db_->query(
        "SELECT c.id, c.source_id, c.title, c.locator, c.ord, c.text, c.emb, s.kind, s.ref, m.doc, m.url, m.pos_start AS start, "
        "m.pos_end AS end, m.page, m.disabled, d.type, d.date, d.tags, xs.tags AS stags FROM kb_chunks c "
        "LEFT JOIN kb_sources s ON s.id=c.source_id LEFT JOIN kbx_chunks m ON m.chunk_id=c.id "
        "LEFT JOIN kbx_docs d ON d.source_id=c.source_id AND d.doc=m.doc "
        "LEFT JOIN kbx_sources xs ON xs.source_id=c.source_id WHERE c.kb_id=? ORDER BY c.id",
        {db::Value(kb_id)});
    if (!rows) return std::unexpected(rows.error());
    auto idx = std::make_shared<Index>();
    idx->stamp = stamp;
    idx->rows.reserve(rows->size());
    std::set<std::size_t> dims;
    std::vector<std::span<const std::uint8_t>> blobs;
    auto opt_int = [](const db::Row& r, std::string_view k) -> std::optional<std::int64_t> {
        if (r.is_null(k)) return std::nullopt;
        return r.int_or(k, 0);
    };
    for (std::size_t i = 0; i < rows->size(); ++i) {
        const auto& r = (*rows)[i];
        IndexRow x;
        x.id = r.int_or("id", 0);
        x.source_id = std::string(r.text_or("source_id", ""));
        x.title = std::string(r.text_or("title", ""));
        x.locator = std::string(r.text_or("locator", ""));
        x.ord = r.int_or("ord", 0);
        x.text = db::repair_utf8(r.text_or("text", ""));
        x.kind = std::string(r.text_or("kind", ""));
        x.ref = std::string(r.text_or("ref", ""));
        const std::string doc(r.text_or("doc", ""));
        x.doc = doc.empty() ? x.title : doc;
        x.has_url = !r.is_null("url");
        x.url = std::string(r.text_or("url", ""));
        x.start = opt_int(r, "start");
        x.end = opt_int(r, "end");
        x.page = opt_int(r, "page");
        x.disabled = r.truthy("disabled");
        if (!r.is_null("date")) x.date = r.double_or("date", 0);
        std::set<std::string> tags;
        for (const std::string_view k : {"tags", "stags"}) {
            if (!r.truthy(k)) continue;
            if (auto j = Json::parse(r.text_or(k, "")); j && j->is_array())
                for (const auto& t : j->items())
                    if (t.is_string()) tags.insert(t.str());
        }
        x.tags.assign(tags.begin(), tags.end());
        const std::string type(r.text_or("type", ""));
        x.type = type.empty() ? doc_type(x.doc, x.kind) : type;
        idx->disabled_any = idx->disabled_any || x.disabled;
        if (const db::Value* e = r.find("emb"); e != nullptr && e->as_blob() != nullptr && !e->as_blob()->bytes.empty()) {
            idx->vec_rows.push_back(i);
            dims.insert(e->as_blob()->bytes.size());
            blobs.emplace_back(e->as_blob()->bytes);
        }
        idx->rows.push_back(std::move(x));
    }
    if (!idx->vec_rows.empty() && dims.size() == 1 && *dims.begin() % 4 == 0) {
        const std::size_t dim = *dims.begin() / 4;
        idx->dim = dim;
        idx->matrix.reserve(idx->vec_rows.size() * dim);
        for (const auto& b : blobs) {
            auto v = db::floats_from_blob(b);
            if (!v || v->size() != dim) {
                idx->dim.reset();
                idx->matrix.clear();
                break;
            }
            idx->matrix.insert(idx->matrix.end(), v->begin(), v->end());
        }
        if (idx->dim && want_ann(ann, idx->vec_rows.size())) {
            idx->ivf.emplace(idx->matrix, idx->vec_rows.size(), dim);
            idx->matrix.clear();
            idx->matrix.shrink_to_fit();
        }
    }
    std::vector<std::vector<std::string>> docs;
    docs.reserve(idx->rows.size());
    for (const auto& r : idx->rows) docs.push_back(tokenize(r.title + " " + r.text));
    idx->bm25.emplace(docs);
    idx->parents = build_parent_index(idx->rows);
    std::shared_ptr<const Index> out = idx;
    const std::lock_guard lock(mu_);
    index_[kb_id] = out;
    return out;
}

}   // namespace astrala::feat_knowledge
