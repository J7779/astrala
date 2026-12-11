// Front-door tests: every fixture's output is compared with what the Python reference extracted from the same
// bytes (tests/docs/make_fixtures.py wrote <f>.attach / <f>.index / <f>.meta), the expectations of
// tests/unit/test_chatx.py and tests/unit/test_knowledgex.py are ported, and every format goes through truncation
// and a mutation loop. Inputs being parsed in the mutation loops are written to .test-data/cpp-docs/crashes/ first
// and removed after, so a crash inside libxml2 or PDFKit leaves the input behind.
#include <algorithm>
#include <atomic>
#include <thread>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <string>

#include "astrala/docs/extract.hpp"
#include "astrala/docs/html_text.hpp"
#include "fixture.hpp"
#include "test.hpp"

using namespace astrala::docs;
using docs_test::bytes;
using docs_test::fixture;
using docs_test::input_fixture;
using docs_test::meta;

namespace {

std::string squash(std::string_view s) {   // all whitespace runs -> one space, stripped
    std::string o;
    bool sp = false;
    for (const char c : s) {
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
            sp = true;
            continue;
        }
        if (sp && !o.empty()) o.push_back(' ');
        sp = false;
        o.push_back(c);
    }
    return o;
}

std::vector<std::string> fixture_names() {
    std::vector<std::string> out;
    for (const auto& e : std::filesystem::directory_iterator(docs_test::fixtures()))
        if (e.path().extension() == ".meta") out.push_back(e.path().stem().string());
    std::ranges::sort(out);
    return out;
}

void log_diff(std::string_view tag, std::string_view name, std::string_view py, std::string_view cc) {
    std::ofstream f(docs_test::scratch() / "differences.txt", std::ios::app);
    f << "==== " << tag << " " << name << "\n---- python\n" << py << "\n---- c++\n" << cc << "\n";
}

// Documented deviations (see cpp/docs/status/docs.md): fixture -> what C++ does instead.
// renamed_docx.bin: sniffed as DOCX. archive.zip: its members are read (Python refused archives). photo.png: kept
// as a picture (Python refused images here).
const std::set<std::string, std::less<>> kAttachDeviations = {"renamed_docx.bin", "archive.zip", "photo.png"};
const std::set<std::string, std::less<>> kIndexDeviations = {"misnamed.txt", "photo.png"};   // PDF sniffed; no OCR

}   // namespace

TEST(fixtures_match_python_attachment_output) {
    const auto names = fixture_names();
    REQUIRE(names.size() > 30);
    for (const auto& name : names) {
        const std::string data = input_fixture(name);
        auto r = extract_text(bytes(data), name, Purpose::attachment);
        if (kAttachDeviations.contains(name)) continue;
        if (auto err = meta(name, "error")) {
            if (r) log_diff("attach-should-fail", name, *err, r->text.substr(0, 300));
            CHECK(!r.has_value());
            if (!r) CHECK_EQ(r.error().code, *err);
            continue;
        }
        if (!r) {
            log_diff("attach-failed", name, "", r.error().code + ": " + r.error().message);
            CHECK(r.has_value());
            continue;
        }
        CHECK_EQ(r->kind, meta(name, "kind").value_or("<missing>"));
        CHECK_EQ(std::string(r->truncated ? "1" : "0"), meta(name, "truncated").value_or("<missing>"));
        const std::string want = fixture(name + ".attach");
        if (r->kind == "pdf") {
            // PDFKit and pypdf lay text out differently; the words and their order must agree.
            if (squash(r->text) != squash(want)) log_diff("pdf-attach", name, want, r->text);
            CHECK_EQ(squash(r->text), squash(want));
        } else {
            if (r->text != want) log_diff("attach", name, want, r->text);
            CHECK(r->text == want);
        }
        if (auto p = meta(name, "pages")) CHECK_EQ(std::to_string(r->pages.value_or(0)), *p);
        if (auto p = meta(name, "slides")) CHECK_EQ(std::to_string(r->slides.value_or(0)), *p);
        if (auto s = meta(name, "sheets")) {
            std::string joined;
            for (const auto& x : r->sheets.value_or(std::vector<std::string>{})) joined += (joined.empty() ? "" : "|") + x;
            CHECK_EQ(joined, *s);
        }
        if (auto t = meta(name, "title")) CHECK_EQ(r->title, *t);
        if (auto t = meta(name, "date")) CHECK_EQ(r->date, *t);
        CHECK_EQ(r->chars, r->text.empty() ? std::size_t{0} : r->chars);
    }
}

TEST(fixtures_match_python_knowledge_output) {
    for (const auto& name : fixture_names()) {
        const std::string data = input_fixture(name);
        auto r = extract_text(bytes(data), name, Purpose::knowledge);
        if (kIndexDeviations.contains(name)) continue;
        if (auto err = meta(name, "index_error")) {
            if (r) log_diff("index-should-fail", name, *err, r->text.substr(0, 300));
            CHECK(!r.has_value());
            continue;
        }
        if (!r) {
            log_diff("index-failed", name, "", r.error().code + ": " + r.error().message);
            CHECK(r.has_value());
            continue;
        }
        CHECK_EQ(r->kind, meta(name, "index_type").value_or("<missing>"));
        const std::string want = fixture(name + ".index");
        if (name.ends_with(".pdf")) {
            if (squash(r->text) != squash(want)) log_diff("pdf-index", name, want, r->text);
            CHECK_EQ(squash(r->text), squash(want));
        } else {
            if (r->text != want) log_diff("index", name, want, r->text);
            CHECK(r->text == want);
        }
        if (auto t = meta(name, "index_title")) CHECK_EQ(r->title, *t);
        if (auto t = meta(name, "index_date")) CHECK_EQ(r->date, *t);
        if (auto t = meta(name, "index_tags")) {
            std::string joined;
            for (const auto& x : r->tags) joined += (joined.empty() ? "" : "|") + x;
            CHECK_EQ(joined, *t);
        }
    }
}

TEST(fixtures_match_python_html_extractors) {
    for (const auto& name : fixture_names()) {
        if (!meta(name, "readable_title")) continue;
        const std::string data = input_fixture(name);
        auto r = readable_html(data);
        REQUIRE(r.has_value());
        if (r->text != fixture(name + ".readable")) log_diff("readable", name, fixture(name + ".readable"), r->text);
        CHECK(r->text == fixture(name + ".readable"));
        CHECK_EQ(r->title, meta(name, "readable_title").value_or("<missing>"));
        std::string links;
        for (const auto& l : r->links) links += (links.empty() ? "" : "|") + l;
        CHECK_EQ(links, meta(name, "readable_links").value_or("<missing>"));
        CHECK_EQ(r->canonical, meta(name, "readable_canonical").value_or("<missing>"));
        CHECK_EQ(r->robots, meta(name, "readable_robots").value_or("<missing>"));
        auto f = fetch_html_text(data);
        REQUIRE(f.has_value());
        if (f->text != fixture(name + ".fetch")) log_diff("fetch", name, fixture(name + ".fetch"), f->text);
        CHECK(f->text == fixture(name + ".fetch"));
        CHECK_EQ(f->title, meta(name, "fetch_title").value_or("<missing>"));
    }
}

// ---- tests/unit/test_chatx.py and tests/unit/test_knowledgex.py, ported

TEST(ported_chatx_expectations) {
    auto d = extract_text(bytes(fixture("report.docx")), "report.docx");
    REQUIRE(d.has_value());
    CHECK(d->kind == "docx" && !d->truncated);
    CHECK(d->text.find("Hello\t world & co") != std::string::npos);
    CHECK(d->text.find("| a | b c |") != std::string::npos);
    CHECK(d->text.find("end") != std::string::npos && d->text.find("HYPERLINK") == std::string::npos);
    auto x = extract_text(bytes(fixture("budget.xlsx")), "budget.xlsx");
    REQUIRE(x.has_value());
    CHECK(x->text.find("## Sheet: Budget") != std::string::npos && x->text.find("Item\tCost") != std::string::npos);
    CHECK(x->text.find("Coffee\t3.5") != std::string::npos && x->text.find("Total\t\t42") != std::string::npos);
    CHECK(x->text.find("WEBSERVICE") == std::string::npos && x->text.find("## Sheet: Notes\nTRUE") != std::string::npos);
    auto c = extract_text(bytes("a;b;c\n1;2;3\n"), "t.csv");
    CHECK(c && c->text == "a\tb\tc\n1\t2\t3");
    CHECK(extract_text(bytes("x\ty\n"), "t.tsv")->kind == "tsv");
    CHECK(extract_text(bytes("# Hi \xc3\xa9"), "notes.md")->kind == "markdown");
    CHECK(extract_text(bytes("print(1)\n"), "x.py")->kind == "code");
    CHECK(extract_text(bytes("{\"a\": 1}"), "d.json")->kind == "json");
    CHECK(extract_text(bytes("caf\xe9"), "legacy.txt")->text == "caf\xc3\xa9");
    auto big = extract_text(bytes(std::string(kAttachMaxChars + 10, 'x')), "big.txt");
    CHECK(big && big->truncated && big->chars == kAttachMaxChars);
    // Beyond extract.py: a picture is kept as a picture, a binary file gives its readable strings or a reason.
    CHECK(extract_text(bytes(fixture("photo.png")), "photo.png")->kind == "image");
    const auto bin = extract_text(bytes(fixture("a.bin")), "a.bin");
    CHECK(bin ? bin->kind == "binary" : bin.error().code == "unsupported");
    CHECK(extract_text(bytes(fixture("notdeck.pptx")), "notdeck.pptx").error().code == "unsupported");
    for (const char* f : {"bomb_entities.docx", "xxe.docx", "bad.docx", "other.xlsx"})
        CHECK(extract_text(bytes(fixture(f)), f).error().code == "damaged");
    // test_zip_bomb_is_capped: a 3 MiB part with a 1 MiB member cap
    auto w = ZipWriter::to_memory(true);
    const std::string body = "<w:document xmlns:w='urn:w'><w:body><w:p><w:r><w:t>" + std::string(3 * 1024 * 1024, 'A') +
                             "</w:t></w:r></w:p></w:body></w:document>";
    REQUIRE(w.add("word/document.xml", body).has_value());
    REQUIRE(w.finish().has_value());
    const std::string bomb = w.take();
    CHECK(bomb.size() < 100'000);
    ExtractLimits lim;
    lim.zip.max_entry_bytes = 1024 * 1024;
    auto b = extract_text(bytes(bomb), "bomb.docx", Purpose::attachment, lim);
    REQUIRE(!b.has_value());
    CHECK_EQ(b.error().code, std::string("damaged"));
    CHECK_EQ(b.error().message, std::string("A part of the document is too large when unpacked."));
}

TEST(ported_knowledgex_expectations) {
    auto p = extract_text(bytes(fixture("deck.pptx")), "deck.pptx", Purpose::knowledge);
    REQUIRE(p.has_value());
    CHECK(p->kind == "pptx" && p->slides == std::optional<std::size_t>(3));
    CHECK(p->text.find("## Slide 1\nQuarterly goals") != std::string::npos);
    CHECK(p->text.find("Hire two engineers") != std::string::npos && p->text.find("Notes: Say it slowly") != std::string::npos);
    auto h = readable_html(fixture("a.html"));
    REQUIRE(h.has_value());
    CHECK(h->title == "T & Co" && h->text.find("## Intro") != std::string::npos && h->text.find("Hello <world>") != std::string::npos);
    CHECK(h->text.find("alert") == std::string::npos && h->text.find("Menu") == std::string::npos &&
          h->text.find("Copyright") == std::string::npos);
    CHECK(extract_text(bytes(fixture("a.html")), "a.html")->text.starts_with("<html>"));   // the composer keeps raw HTML
    auto e = extract_text(bytes(fixture("book.epub")), "b.epub");
    REQUIRE(e.has_value());
    CHECK(e->kind == "epub" && e->title == "Book" && e->text.find("Chapter B") < e->text.find("Chapter A"));
    auto r = extract_text(bytes(fixture("a.rtf")), "a.rtf");
    CHECK(r && r->kind == "rtf" && r->text == "Hello bold caf\xc3\xa9\nLine two \xe2\x82\xac");
    const std::string eml = fixture("m.eml");
    auto em = extract_text(bytes(eml), "m.eml", Purpose::knowledge);
    REQUIRE(em.has_value());
    CHECK(em->kind == "eml" && em->title == "Budget 2027" && em->text.find("The budget is 40k") != std::string::npos);
    CHECK(em->text.find("x()") == std::string::npos && em->text.find("Attachments: plan.pdf") != std::string::npos);
    CHECK(extract_text(bytes(eml), "m.eml")->kind == "email");
    const std::string jl = "{\"name\": \"Ada\", \"tags\": [\"x\"]}\n\n{\"name\": \"Bob\"}\nnot json\n";
    auto j = extract_text(bytes(jl), "a.jsonl", Purpose::knowledge);
    REQUIRE(j.has_value());
    CHECK(j->text.find("[record 1]\nname: Ada\ntags[0]: x") != std::string::npos && j->text.find("[record 4]\nnot json") != std::string::npos);
    const std::string deep = std::string(100000, '[') + std::string(100000, ']');
    CHECK(extract_text(bytes(deep), "d.json", Purpose::knowledge)->text.starts_with("[[["));
    auto m = extract_text(bytes(fixture("front.md")), "n.md", Purpose::knowledge);
    REQUIRE(m.has_value());
    CHECK(m->text == "Body here" && m->title == "Hello" && m->date == "2026-01-02");
    CHECK(m->tags == std::vector<std::string>({"a", "b"}));
    CHECK(extract_text(bytes(fixture("front.md")), "n.md")->text.starts_with("---"));
    // A pdf page marker per page, as chunk_text and _locate expect.
    auto pdf = extract_text(bytes(fixture("three.pdf")), "three.pdf", Purpose::knowledge);
    REQUIRE(pdf.has_value());
    CHECK(pdf->text.starts_with("[page 1]\n") && pdf->text.find("\n\n[page 2]\n\n\n[page 3]\n") != std::string::npos);
}

TEST(deviations_are_the_documented_ones) {
    auto s = extract_text(bytes(fixture("renamed_docx.bin")), "renamed_docx.bin");
    REQUIRE(s.has_value());
    CHECK(s->kind == "docx" && s->text == "sniffed" && !s->warnings.empty());
    auto m = extract_text(bytes(fixture("misnamed.txt")), "misnamed.txt", Purpose::knowledge);
    REQUIRE(m.has_value());
    CHECK(m->text.find("First line here") != std::string::npos);
    auto locked = extract_text(bytes(fixture("locked.pdf")), "locked.pdf");
    REQUIRE(!locked.has_value());
    CHECK_EQ(locked.error().message, std::string("The PDF is password protected."));
    CHECK(extract_text(bytes(std::string(100, 'x')), "a.txt", Purpose::attachment, ExtractLimits{.max_input_bytes = 10})
              .error().code == "limit");
}

TEST(csv_sniffer_and_reader_edges) {
    CHECK(sniff_csv_delimiter("a;b;c\n1;2;3\n") == std::optional<char>(';'));
    CHECK(sniff_csv_delimiter("a,\"b;c\",d\n1,\"2;3\",4\n") == std::optional<char>(','));
    CHECK(sniff_csv_delimiter("a|b\nc|d\n") == std::optional<char>('|'));
    CHECK(!sniff_csv_delimiter("abc\ndef\n").has_value());
    auto rows = read_csv("a,\"b \"\"q\"\"\nx\",c\r\n\r\nlast", ',');
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 3);
    CHECK((*rows)[0] == std::vector<std::string>({"a", "b \"q\"\nx", "c"}));
    CHECK((*rows)[1].empty());
    CHECK(!read_csv("a,b\rc,d\n", ',').has_value());
    CHECK(!read_csv(std::string(kCsvFieldLimit + 1, 'x'), ',').has_value());
    CHECK(read_csv(std::string(kCsvFieldLimit, 'x'), ',').has_value());
    auto open_quote = read_csv("\"never closed\nstill", ',');
    REQUIRE(open_quote.has_value());
    CHECK((*open_quote)[0][0] == "never closed\nstill");
}

TEST(charsets) {
    CHECK(charset_from_content_type("text/html; charset=\"ISO-8859-1\"") == std::optional<std::string>("ISO-8859-1"));
    CHECK(!charset_from_content_type("text/html").has_value());
    CHECK(charset_from_meta(bytes("<html><META http-equiv='x' content='text/html; charset=Shift_JIS'>")) ==
          std::optional<std::string>("Shift_JIS"));
    CHECK(charset_from_meta(bytes("<meta charset=\"utf-8\">")) == std::optional<std::string>("utf-8"));
    CHECK(decode_charset(bytes("caf\xe9"), "iso-8859-1") == std::optional<std::string>("caf\xc3\xa9"));
    CHECK(decode_charset(bytes("\x80"), "windows-1252") == std::optional<std::string>("\xe2\x82\xac"));
    CHECK(decode_charset(bytes("\x82\xa0"), "shift_jis") == std::optional<std::string>("\xe3\x81\x82"));   // hiragana a
    CHECK(!decode_charset(bytes("x"), "no-such-charset").has_value());
    CHECK(decode_charset(bytes("a\xff"), "utf-8") == std::optional<std::string>("a\xef\xbf\xbd"));
}

namespace {

// Parses `data` with the crash guard: the input stays on disk if the process dies inside the parser.
void guarded(const std::string& data, const std::string& name, Purpose purpose) {
    const auto dir = docs_test::scratch().parent_path() / "crashes";
    std::filesystem::create_directories(dir);
    const auto pending = dir / ("pending-" + name);
    {
        std::ofstream(pending, std::ios::binary) << data;
    }
    (void)extract_text(bytes(data), name, purpose);
    std::filesystem::remove(pending);
}

}   // namespace

TEST(truncated_inputs_every_format) {
    for (const char* f : {"report.docx", "budget.xlsx", "deck.pptx", "book.epub", "a.rtf", "q.csv", "a.html", "a.pdf",
                          "u16le.txt", "front.md", "enc.eml", "nums.json", "a.jsonl"}) {
        const std::string data = fixture(f);
        const std::size_t step = data.size() > 3000 ? data.size() / 600 : 1;
        for (std::size_t n = 0; n < data.size(); n += step) {
            guarded(data.substr(0, n), f, Purpose::attachment);
            guarded(data.substr(0, n), f, Purpose::knowledge);
        }
    }
    CHECK(true);
}

TEST(mutation_loop_every_format) {
    docs_test::Rng rng(0x5eed0004);
    struct Seed {
        const char* name;
        int iterations;
    };
    const Seed seeds[] = {{"report.docx", 1500}, {"budget.xlsx", 1500}, {"deck.pptx", 1000}, {"book.epub", 1000},
                          {"a.rtf", 1500},       {"table.rtf", 1000},   {"q.csv", 1500},     {"a.html", 1500},
                          {"long.htm", 500},     {"front.md", 1000},    {"a.pdf", 400},      {"three.pdf", 300},
                          {"cups.pdf", 150},     {"u16le.txt", 500},
                          {"m.eml", 1000},       {"enc.eml", 1000},     {"nums.json", 800},  {"a.jsonl", 800}};
    int total = 0;
    for (const auto& s : seeds) {
        const std::string data = fixture(s.name);
        if (data.empty()) continue;
        for (int i = 0; i < s.iterations; ++i) {
            const std::string m = docs_test::mutate(data, rng);
            guarded(m, s.name, (i % 2) != 0 ? Purpose::knowledge : Purpose::attachment);
            ++total;
        }
    }
    std::ofstream(docs_test::scratch() / "mutation_count.txt") << total;
    CHECK(total > 15000);
}

// The byte-level loop above mostly stops at the ZIP CRC check; this one mutates the XML parts inside valid archives
// so the OOXML / EPUB walkers see damaged XML.
TEST(mutation_loop_inside_zip_members) {
    docs_test::Rng rng(0x5eed0005);
    int parsed = 0;
    for (const char* f : {"report.docx", "budget.xlsx", "deck.pptx", "book.epub"}) {
        const std::string data = fixture(f);
        auto z = ZipReader::open(bytes(data));
        REQUIRE(z.has_value());
        std::vector<std::pair<std::string, std::string>> members;
        for (const auto& e : z->entries()) members.emplace_back(e.name, z->read(e).value_or(""));
        for (int i = 0; i < 1500; ++i) {
            auto w = ZipWriter::to_memory(true);
            const std::size_t victim = rng.below(members.size());
            for (std::size_t k = 0; k < members.size(); ++k) {
                const std::string body = k == victim ? docs_test::mutate(members[k].second, rng) : members[k].second;
                REQUIRE(w.add(members[k].first, body).has_value());
            }
            REQUIRE(w.finish().has_value());
            guarded(w.take(), f, (i % 2) != 0 ? Purpose::knowledge : Purpose::attachment);
            ++parsed;
        }
    }
    CHECK_EQ(parsed, 6000);
}

// The server calls the extractor from several threads at once (libxml2 contexts, PDFKit documents, the one-time
// libxml2 initialisation). Run once under -fsanitize=thread (see the status file).
TEST(concurrent_extraction_is_consistent) {
    const char* files[] = {"report.docx", "budget.xlsx", "a.html", "three.pdf", "book.epub", "nums.json"};
    std::vector<std::string> datas;
    for (const char* f : files) datas.push_back(fixture(f));
    std::vector<std::string> want;
    for (std::size_t k = 0; k < datas.size(); ++k)
        want.push_back(extract_text(bytes(datas[k]), files[k], Purpose::knowledge).value_or(Extracted{}).text);
    std::atomic<int> mismatches{0};
    {
        std::vector<std::jthread> pool;
        for (int t = 0; t < 4; ++t)
            pool.emplace_back([&, t] {
                for (int i = 0; i < 40; ++i) {
                    const std::size_t k = static_cast<std::size_t>(t + i) % std::size(files);
                    auto r = extract_text(bytes(datas[k]), files[k], Purpose::knowledge);
                    if (!r || r->text != want[k]) mismatches.fetch_add(1);
                }
            });
    }
    CHECK_EQ(mismatches.load(), 0);
}
