// The extraction child (astrala-kb-extract) parses untrusted files, so (1) it runs here directly on hostile
// documents (truncated and mutated PDFs, zips / docx with huge or nested entries, invalid UTF-8, a 50 MiB text)
// with its stderr captured: in the sanitizer builds any AddressSanitizer / UBSan report fails the test; and (2) a
// child that crashes, floods its output, hangs or answers garbage leaves the source in state "error" with a clear
// "Damaged: ..." text and no chunks (Python's _index_kb: the job ends "done", the failing source says why).
#include <filesystem>
#include <random>

#include "astrala/base/fs.hpp"
#include "astrala/db/database.hpp"
#include "astrala/docs/zip.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/proc/process.hpp"
#include "kb_internal.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_knowledge;
namespace stdfs = std::filesystem;

namespace {

const stdfs::path kDir = stdfs::path(ASTRALA_APP_SCRATCH) / "extract-child";

std::string pdf_with(std::string_view text) {
    const std::string stream = std::format("BT /F1 12 Tf 72 712 Td ({}) Tj ET", text);
    std::string p = "%PDF-1.4\n";
    std::vector<std::size_t> off;
    const auto obj = [&](std::string body) {
        off.push_back(p.size());
        p += std::format("{} 0 obj\n{}\nendobj\n", off.size(), body);
    };
    obj("<< /Type /Catalog /Pages 2 0 R >>");
    obj("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    obj("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> >> >>");
    obj(std::format("<< /Length {} >>\nstream\n{}\nendstream", stream.size(), stream));
    obj("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    const std::size_t xref = p.size();
    p += std::format("xref\n0 {}\n0000000000 65535 f \n", off.size() + 1);
    for (auto o : off) p += std::format("{:010} 00000 n \n", o);
    p += std::format("trailer\n<< /Size {} /Root 1 0 R >>\nstartxref\n{}\n%%EOF\n", off.size() + 1, xref);
    return p;
}

std::string docx_with(std::string_view body_xml, bool huge = false, bool nested = false) {
    auto w = docs::ZipWriter::to_memory(true);
    (void)w.add("[Content_Types].xml", R"(<?xml version="1.0"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"/>)");
    std::string doc = std::format(R"(<?xml version="1.0"?><w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"><w:body>{}</w:body></w:document>)",
                                  body_xml);
    if (huge) doc += std::string(200u * 1024 * 1024, ' ');   // compresses to almost nothing: a zip bomb entry
    (void)w.add("word/document.xml", doc);
    if (nested) {
        auto inner = docs::ZipWriter::to_memory(true);
        (void)inner.add("word/document.xml", doc);
        (void)inner.finish();
        (void)w.add("word/embeddings/inner.docx", inner.take());
    }
    (void)w.finish();
    return w.take();
}

struct ChildRun {
    proc::ExitStatus status;
    std::string out;
};

// Runs the real child directly (no sandbox: the point is the sanitizer seeing its parsers).
ChildRun run_child(std::string_view name, std::string_view data) {
    static int n = 0;
    const stdfs::path in = kDir / std::format("in-{}", n++);
    std::error_code ec;
    stdfs::remove(in, ec);
    REQUIRE(fs::write_file_atomic(in, data, 0600).has_value());
    proc::SpawnOptions so;
    so.argv = {ASTRALA_KB_EXTRACT_BIN, in.string(), std::string(name)};
    proc::CaptureLimits lim;
    lim.timeout = std::chrono::seconds(120);
    lim.head_bytes = 4096;
    lim.tail_bytes = 4096;
    auto r = proc::run_capture(std::move(so), lim);
    stdfs::remove(in, ec);
    if (!r) return {};
    return {r->status, r->head + r->tail};
}

bool sanitizer_clean(const ChildRun& r, std::string_view what) {
    const bool report = r.out.find("AddressSanitizer") != std::string::npos || r.out.find("runtime error:") != std::string::npos ||
                        r.out.find("LeakSanitizer") != std::string::npos || r.out.find("UndefinedBehaviorSanitizer") != std::string::npos;
    // the child answers with JSON (ok or a refusal) and exit 0, or exit 64/66; anything else is a crash
    const bool sane = r.status.exited && (r.status.code == 0 || r.status.code == 64 || r.status.code == 66);
    if (report || !sane) std::fprintf(stderr, "  child on %.*s: rc %d\n%s\n", static_cast<int>(what.size()), what.data(), r.status.returncode(), r.out.substr(0, 3000).c_str());
    return !report && sane;
}

}   // namespace

TEST(extract_child_survives_hostile_documents) {
    stdfs::create_directories(kDir);
    std::mt19937_64 rng(0x4b42u);
    int runs = 0;
    const std::string pdf = pdf_with("the telescope dome opens at night");
    {
        auto r = run_child("a.pdf", pdf);
        CHECK(sanitizer_clean(r, "valid pdf"));
        CHECK(r.out.find("telescope") != std::string::npos);
    }
    const std::string docx = docx_with("<w:p><w:r><w:t>docx telescope text</w:t></w:r></w:p>");
    {
        auto r = run_child("a.docx", docx);
        CHECK(sanitizer_clean(r, "valid docx"));
        CHECK(r.out.find("docx telescope text") != std::string::npos);
    }
    // truncations
    for (std::size_t cut = 0; cut < pdf.size(); cut += std::max<std::size_t>(1, pdf.size() / 24), ++runs)
        CHECK(sanitizer_clean(run_child("t.pdf", std::string_view(pdf).substr(0, cut)), std::format("pdf cut {}", cut)));
    for (std::size_t cut = 0; cut < docx.size(); cut += std::max<std::size_t>(1, docx.size() / 24), ++runs)
        CHECK(sanitizer_clean(run_child("t.docx", std::string_view(docx).substr(0, cut)), std::format("docx cut {}", cut)));
    // fixed-seed mutations (byte flips, inserted and deleted runs)
    const auto mutate = [&](std::string s) {
        const int k = 1 + static_cast<int>(rng() % 8);
        for (int i = 0; i < k && !s.empty(); ++i) {
            const std::size_t at = rng() % s.size();
            switch (rng() % 3) {
                case 0: s[at] = static_cast<char>(rng() & 0xff); break;
                case 1: s.insert(at, std::string(1 + rng() % 64, static_cast<char>(rng() & 0xff))); break;
                default: s.erase(at, 1 + rng() % 32); break;
            }
        }
        return s;
    };
    for (int i = 0; i < 80; ++i, ++runs) CHECK(sanitizer_clean(run_child("m.pdf", mutate(pdf)), std::format("pdf mutation {}", i)));
    for (int i = 0; i < 80; ++i, ++runs) CHECK(sanitizer_clean(run_child("m.docx", mutate(docx)), std::format("docx mutation {}", i)));
    for (int i = 0; i < 40; ++i, ++runs) CHECK(sanitizer_clean(run_child("m.html", mutate("<html><body><p>a &amp; b</p><script>x</script></body></html>")), "html mutation"));
    // zip bomb entry, nested docx, a zip that is only an end record, invalid UTF-8 and NUL in text
    {
        auto r = run_child("bomb.docx", docx_with("<w:p/>", true));
        CHECK(sanitizer_clean(r, "docx bomb"));
    }
    CHECK(sanitizer_clean(run_child("n.docx", docx_with("<w:p><w:r><w:t>outer</w:t></w:r></w:p>", false, true)), "nested docx"));
    CHECK(sanitizer_clean(run_child("x.zip", std::string("PK\x05\x06", 4) + std::string(18, '\0')), "empty zip"));
    CHECK(sanitizer_clean(run_child("bad.txt", "ok \xff\xfe\xc0\x80 \xed\xa0\x80 tail\0mid"), "invalid utf-8"));
    {
        // 50 MiB text: over the 20 MB input cap of knowledge.MAX_FILE_BYTES; the child refuses it, no crash
        auto r = run_child("big.txt", std::string(50u * 1024 * 1024, 'a'));
        CHECK(sanitizer_clean(r, "50 MiB text"));
        CHECK(r.out.find("\"ok\":true") == std::string::npos);
    }
    std::fprintf(stderr, "  extract child: %d hostile documents, no sanitizer report\n", runs + 7);
}

TEST(a_failing_child_marks_the_source_with_a_clear_error) {
    std::error_code ec;
    for (const char* f : {"kb.db", "kb.db-wal", "kb.db-shm", "kbfiles"}) stdfs::remove_all(kDir / f, ec);
    stdfs::create_directories(kDir);
    auto db = db::Database::open(kDir / "kb.db");
    REQUIRE(db.has_value());
    REQUIRE(db->script("CREATE TABLE IF NOT EXISTS kb_sources (\n  id TEXT PRIMARY KEY, kb_id TEXT NOT NULL, kind TEXT NOT NULL, ref TEXT, title TEXT,\n"
                       "  status TEXT, chunks INTEGER DEFAULT 0, bytes INTEGER DEFAULT 0, error TEXT, updated REAL\n);\n"
                       "CREATE TABLE IF NOT EXISTS kb_chunks (\n  id INTEGER PRIMARY KEY AUTOINCREMENT, kb_id TEXT NOT NULL, source_id TEXT NOT NULL, title TEXT, locator TEXT,\n"
                       "  ord INTEGER, text TEXT NOT NULL, emb BLOB\n);\n")
                .has_value());
    EmbeddingsService emb(folder_embedding_models(kDir / "nomodels"), nullptr);
    KnowledgeOptions opt;
    opt.kb_files = kDir / "kbfiles";
    opt.data_dir = kDir / "nodata";
    opt.extractor = ASTRALA_KB_FAKE_EXTRACT_BIN;
    opt.work_dir = kDir / "work";
    opt.extract_timeout = std::chrono::seconds(3);
    KnowledgeStore store(nullptr, *db, emb, opt);
    const std::string kb_id = "kbfail000001";
    const Json kb = Json::object({{"id", kb_id}, {"name", "F"}, {"retrieval", "bm25"}});
    const std::map<std::string, std::string> want = {
        {"CRASH", "Damaged: The file could not be read (Crash)."},   {"FLOOD", "Damaged: The file could not be read (Limit)."},
        {"HANG", "Damaged: The file could not be read (Timeout)."},  {"GARBAGE", "Damaged: The file could not be read (Crash)."},
        {"EXIT1", "Damaged: The file could not be read (Crash)."}};
    std::map<std::string, std::string> ids;
    for (const auto& [mode, _] : want) {
        auto a = store.add_source(kb_id, "text", mode + " payload", mode + ".txt");
        REQUIRE(a.has_value());
        ids[mode] = (*a)["id"].str();
    }
    auto good = store.add_source(kb_id, "text", "OK fine", "ok.txt");
    REQUIRE(good.has_value());
    const auto t0 = std::chrono::steady_clock::now();
    (void)store.start_index(kb, std::nullopt);
    store.wait(kb_id);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(30));   // the hang was cut at 3 s
    CHECK_EQ(store.job(kb_id)["state"].str(), std::string("done"));
    auto srcs = store.sources(kb_id);
    REQUIRE(srcs.has_value());
    for (const auto& s : srcs->items()) {
        const std::string id = s["id"].str();
        if (id == (*good)["id"].str()) {
            CHECK_EQ(s["status"].str(), std::string("indexed"));
            CHECK(s["chunks"].int_or(0) > 0);
            continue;
        }
        for (const auto& [mode, sid] : ids)
            if (sid == id) {
                if (s["error"].str() != want.at(mode)) std::fprintf(stderr, "  %s: %s\n", mode.c_str(), s.dump().c_str());
                CHECK_EQ(s["status"].str(), std::string("error"));
                CHECK_EQ(s["error"].str(), want.at(mode));
                CHECK_EQ(s["chunks"].int_or(-1), std::int64_t{0});
            }
    }
    auto n = db->one("SELECT COUNT(*) n FROM kb_chunks WHERE kb_id=?", {db::Value(kb_id)});
    REQUIRE(n.has_value());
    CHECK_EQ((*n)->int_or("n", -1), std::int64_t{1});   // only the good source's chunk
}
