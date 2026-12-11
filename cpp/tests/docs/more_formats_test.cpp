// Every kind of file has a way in: old Office (.doc made by macOS textutil; .xls, .ppt and .msg built here as OLE
// compound files), OpenDocument, iWork (IWA built here: Snappy + protobuf), SQLite, archives (7z, tar.gz, gzip, xz,
// ZIP), binaries (their strings), and the pictures inside documents (DOCX, ODT, RTF, HTML data URIs, archives,
// iWork previews, OLE streams). Plus a mutation loop over each new format: no crash, no hang.
#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "astrala/docs/extract.hpp"
#include "astrala/docs/zip.hpp"
#include "fixture.hpp"
#include "test.hpp"

using namespace astrala::docs;
using docs_test::bytes;

namespace {

std::string more(std::string_view name) { return docs_test::fixture(std::string("more/") + std::string(name)); }

bool has(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

// ---- little-endian writers
void put16(std::string& s, std::size_t v) {
    s.push_back(static_cast<char>(v & 0xFF));
    s.push_back(static_cast<char>((v >> 8) & 0xFF));
}
void put32(std::string& s, std::size_t v) {
    put16(s, v & 0xFFFF);
    put16(s, (v >> 16) & 0xFFFF);
}
void set32(std::string& s, std::size_t at, std::size_t v) {
    for (int k = 0; k < 4; ++k) s[at + static_cast<std::size_t>(k)] = static_cast<char>((v >> (8 * k)) & 0xFF);
}
std::string utf16(std::string_view ascii) {
    std::string o;
    for (const char c : ascii) {
        o.push_back(c);
        o.push_back('\0');
    }
    return o;
}

// ---- a minimal OLE compound file writer ([MS-CFB] version 3): streams under 4096 bytes in the mini stream.
std::string cfb(const std::vector<std::pair<std::string, std::string>>& files) {
    struct Node {
        std::string name;
        int type;   // 1 storage, 2 stream, 5 root
        std::string data;
        std::vector<std::size_t> kids;
        std::uint32_t start = 0xFFFFFFFE;
        std::size_t size = 0;
    };
    std::vector<Node> nodes{{"Root Entry", 5, {}, {}, 0xFFFFFFFE, 0}};
    auto child = [&](std::size_t parent, const std::string& name, int type) {
        for (const std::size_t k : nodes[parent].kids)
            if (nodes[k].name == name) return k;
        nodes.push_back({name, type, {}, {}, 0xFFFFFFFE, 0});
        nodes[parent].kids.push_back(nodes.size() - 1);
        return nodes.size() - 1;
    };
    for (const auto& [path, data] : files) {
        std::size_t at = 0, cur = 0;
        for (;;) {
            const std::size_t slash = path.find('/', at);
            if (slash == std::string::npos) {
                const std::size_t s = child(cur, path.substr(at), 2);
                nodes[s].data = data;
                break;
            }
            cur = child(cur, path.substr(at, slash - at), 1);
            at = slash + 1;
        }
    }
    // Mini stream and big streams.
    std::string mini;
    std::vector<std::uint32_t> minifat;
    std::vector<std::size_t> big;
    for (std::size_t i = 1; i < nodes.size(); ++i) {
        if (nodes[i].type != 2) continue;
        nodes[i].size = nodes[i].data.size();
        if (nodes[i].data.size() < 4096) {
            if (nodes[i].data.empty()) continue;
            const std::size_t first = mini.size() / 64;
            std::string d = nodes[i].data;
            d.resize((d.size() + 63) / 64 * 64, '\0');
            mini += d;
            const std::size_t n = d.size() / 64;
            for (std::size_t k = 0; k < n; ++k) minifat.push_back(k + 1 < n ? static_cast<std::uint32_t>(first + k + 1) : 0xFFFFFFFE);
            nodes[i].start = static_cast<std::uint32_t>(first);
        } else {
            big.push_back(i);
        }
    }
    auto sectors = [](std::size_t bytes_) { return (bytes_ + 511) / 512; };
    const std::size_t dir_sec = sectors(nodes.size() * 128), minifat_sec = sectors(minifat.size() * 4), mini_sec = sectors(mini.size());
    std::size_t big_sec = 0;
    for (const std::size_t i : big) big_sec += sectors(nodes[i].data.size());
    const std::size_t n = dir_sec + minifat_sec + mini_sec + big_sec;
    std::size_t fat_sec = 1;
    while (fat_sec * 128 < n + fat_sec) ++fat_sec;
    std::vector<std::uint32_t> fat(fat_sec * 128, 0xFFFFFFFF);
    std::size_t next = 0;
    for (std::size_t k = 0; k < fat_sec; ++k) fat[next++] = 0xFFFFFFFD;
    auto chain = [&](std::size_t count) -> std::uint32_t {
        if (count == 0) return 0xFFFFFFFE;
        const std::size_t first = next;
        for (std::size_t k = 0; k < count; ++k, ++next) fat[next] = k + 1 < count ? static_cast<std::uint32_t>(next + 1) : 0xFFFFFFFE;
        return static_cast<std::uint32_t>(first);
    };
    const std::uint32_t dir_start = chain(dir_sec), minifat_start = chain(minifat_sec), mini_start = chain(mini_sec);
    nodes[0].start = mini_start;
    nodes[0].size = mini.size();
    for (const std::size_t i : big) nodes[i].start = chain(sectors(nodes[i].data.size()));
    std::string out(512, '\0');
    std::memcpy(out.data(), "\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1", 8);
    out[0x18] = 0x3E;
    out[0x1A] = 3;
    out[0x1C] = static_cast<char>(0xFE);
    out[0x1D] = static_cast<char>(0xFF);
    out[0x1E] = 9;
    out[0x20] = 6;
    set32(out, 0x2C, fat_sec);
    set32(out, 0x30, dir_start);
    set32(out, 0x38, 4096);
    set32(out, 0x3C, minifat_sec ? minifat_start : 0xFFFFFFFE);
    set32(out, 0x40, minifat_sec);
    set32(out, 0x44, 0xFFFFFFFE);
    for (std::size_t k = 0; k < 109; ++k) set32(out, 0x4C + k * 4, k < fat_sec ? k : 0xFFFFFFFF);
    for (const std::uint32_t v : fat) put32(out, v);
    std::string dir;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        std::string e(128, '\0');
        const std::string nm = utf16(nodes[i].name);
        std::memcpy(e.data(), nm.data(), std::min<std::size_t>(nm.size(), 62));
        e[0x40] = static_cast<char>(std::min<std::size_t>(nm.size() + 2, 64));
        e[0x42] = static_cast<char>(nodes[i].type);
        e[0x43] = 1;
        set32(e, 0x44, 0xFFFFFFFF);
        set32(e, 0x48, 0xFFFFFFFF);
        set32(e, 0x4C, 0xFFFFFFFF);
        // Children as a chain of right siblings under the first child.
        if (!nodes[i].kids.empty()) set32(e, 0x4C, nodes[i].kids[0]);
        set32(e, 0x74, nodes[i].start);
        set32(e, 0x78, nodes[i].size);
        dir += e;
    }
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto& kids = nodes[i].kids;
        for (std::size_t k = 0; k + 1 < kids.size(); ++k) set32(dir, kids[k] * 128 + 0x48, kids[k + 1]);
    }
    auto pad = [](std::string s) {
        s.resize((s.size() + 511) / 512 * 512, '\0');
        return s;
    };
    std::string mf;
    for (const std::uint32_t v : minifat) put32(mf, v);
    out += pad(dir) + pad(mf) + pad(mini);
    for (const std::size_t i : big) out += pad(nodes[i].data);
    return out;
}

// ---- BIFF8 records
std::string rec(std::size_t type, const std::string& body) {
    std::string r;
    put16(r, type);
    put16(r, body.size());
    return r + body;
}
std::string xls() {
    std::string bof;
    put16(bof, 0x0600);
    put16(bof, 0x0005);
    bof += std::string(12, '\0');
    std::string sheet_bof;
    put16(sheet_bof, 0x0600);
    put16(sheet_bof, 0x0010);
    sheet_bof += std::string(12, '\0');
    std::string sst;
    put32(sst, 4);
    put32(sst, 4);
    for (const char* s : {"Name", "Kind", "Rex", "dog"}) {
        put16(sst, std::strlen(s));
        sst.push_back('\0');
        sst += s;
    }
    std::string bs;
    put32(bs, 0);   // patched below
    bs.push_back(0);
    bs.push_back(0);
    bs.push_back(4);
    bs.push_back(0);
    bs += "Pets";
    std::string globals = rec(0x0809, bof) + rec(0x0085, bs) + rec(0x00FC, sst) + rec(0x000A, "");
    const std::size_t sheet_at = globals.size();
    set32(globals, 4 + bof.size() + 4, sheet_at);
    auto label = [](std::size_t row, std::size_t col, std::size_t isst) {
        std::string b;
        put16(b, row);
        put16(b, col);
        put16(b, 0);
        put32(b, isst);
        return rec(0x00FD, b);
    };
    std::string number;
    put16(number, 1);
    put16(number, 2);
    put16(number, 0);
    const auto bits = std::bit_cast<std::uint64_t>(3.5);
    put32(number, bits & 0xFFFFFFFF);
    put32(number, bits >> 32);
    std::string formula;   // row 2 col 0: a formula whose result is the string that follows
    put16(formula, 2);
    put16(formula, 0);
    put16(formula, 0);
    formula += std::string("\0\0\0\0\0\0\xff\xff", 8);
    formula += std::string(6, '\0');
    std::string str;
    put16(str, 6);
    str.push_back(0);
    str += "Beagle";
    return globals + rec(0x0809, sheet_bof) + label(0, 0, 0) + label(0, 1, 1) + label(1, 0, 2) + label(1, 1, 3) + rec(0x0203, number) +
           rec(0x0006, formula) + rec(0x0207, str) + rec(0x000A, "");
}

// ---- PowerPoint records
std::string prec(std::size_t ver_inst, std::size_t type, const std::string& body) {
    std::string r;
    put16(r, ver_inst);
    put16(r, type);
    put32(r, body.size());
    return r + body;
}
std::string ppt() {
    std::string persist_atom;
    put32(persist_atom, 1);   // persistIdRef
    put32(persist_atom, 0);
    put32(persist_atom, 2);
    put32(persist_atom, 256);   // slideId
    put32(persist_atom, 0);
    const std::string slwt = prec(0x000F, 0x0FF0, prec(0, 0x03F3, persist_atom) + prec(0, 0x0FA0, utf16("Pets of the year")) +
                                                      prec(0, 0x0FA8, "Rex the dog"));
    const std::string document = prec(0x000F, 0x03E8, slwt);
    const std::string slide_atom(24, '\0');
    const std::string slide = prec(0x000F, 0x03EE, prec(2, 0x03EF, slide_atom) +
                                                       prec(0x000F, 0x040C, prec(0x000F, 0xF00D, prec(0, 0x0FA8, "Drawn caption"))));
    std::string persist_dir;
    put32(persist_dir, 1 | (1u << 20));
    put32(persist_dir, document.size());   // the slide follows the document container
    return document + slide + prec(0, 0x1772, persist_dir);
}

std::string msg() {
    std::string props(32, '\0');
    put32(props, 0x00390040);
    put32(props, 0);
    const std::uint64_t ft = 116444736000000000ull + 1'700'000'000ull * 10'000'000ull;   // 2023-11-14
    put32(props, ft & 0xFFFFFFFF);
    put32(props, ft >> 32);
    return cfb({{"__substg1.0_0037001F", utf16("Vet visit")},
                {"__substg1.0_0C1A001F", utf16("Alice")},
                {"__substg1.0_1000001F", utf16("Rex is due on Monday.")},
                {"__properties_version1.0", props},
                {"__attach_version1.0_#00000000/__substg1.0_3707001F", utf16("notes.txt")},
                {"__attach_version1.0_#00000000/__substg1.0_37010102", "bring the leash"}});
}

// ---- iWork: protobuf + Snappy (literals only) + IWA chunk framing
std::string varint(std::uint64_t v) {
    std::string o;
    while (v >= 0x80) {
        o.push_back(static_cast<char>((v & 0x7F) | 0x80));
        v >>= 7;
    }
    o.push_back(static_cast<char>(v));
    return o;
}
std::string pb_bytes(std::uint32_t num, std::string_view b) { return varint((num << 3) | 2) + varint(b.size()) + std::string(b); }
std::string pb_int(std::uint32_t num, std::uint64_t v) { return varint(num << 3) + varint(v); }
std::string iwa(const std::vector<std::pair<std::uint64_t, std::string>>& objects) {
    std::string plain;
    std::uint64_t id = 1;
    for (const auto& [type, payload] : objects) {
        const std::string info = pb_int(1, id++) + pb_bytes(2, pb_int(1, type) + pb_int(3, payload.size()));
        plain += varint(info.size()) + info + payload;
    }
    std::string snappy = varint(plain.size());
    for (std::size_t p = 0; p < plain.size(); p += 60) {
        const std::size_t n = std::min<std::size_t>(60, plain.size() - p);
        snappy.push_back(static_cast<char>((n - 1) << 2));
        snappy += plain.substr(p, n);
    }
    std::string out(1, '\0');
    out.push_back(static_cast<char>(snappy.size() & 0xFF));
    out.push_back(static_cast<char>((snappy.size() >> 8) & 0xFF));
    out.push_back(static_cast<char>((snappy.size() >> 16) & 0xFF));
    return out + snappy;
}
std::string zip_of(const std::vector<std::pair<std::string, std::string>>& files) {
    auto w = ZipWriter::to_memory(true);
    for (const auto& [n, d] : files) (void)w.add(n, d);
    (void)w.finish();
    return w.take();
}

Extracted read(const std::string& data, std::string_view name) {
    auto r = extract_text(bytes(data), name, Purpose::attachment);
    if (!r) {
        std::fprintf(stderr, "  %s: %s %s\n", std::string(name).c_str(), r.error().code.c_str(), r.error().message.c_str());
        return {};
    }
    return std::move(*r);
}

}   // namespace

TEST(old_office_documents_are_read) {
    const auto doc = read(more("dogs.doc"), "dogs.doc");   // written by macOS textutil
    CHECK_EQ(doc.kind, "doc");
    CHECK(has(doc.text, "Dogs Paper\nDogs are loyal companions.\n"));
    CHECK(has(doc.text, "Beagle\tSmall"));
    CHECK(!has(doc.text, "\xef\xbf\xbc"));   // the picture anchor is dropped

    const auto x = read(cfb({{"Workbook", xls()}}), "pets.xls");
    CHECK_EQ(x.kind, "xls");
    CHECK(has(x.text, "[Sheet: Pets]\nName\tKind\nRex\tdog\t3.5\nBeagle\n"));
    REQUIRE(x.sheets.has_value());
    CHECK_EQ(x.sheets->size(), 1u);
    // the same workbook padded past the mini-stream cutoff (a regular stream) and without an extension
    std::string big = xls();
    big.resize(9000, '\0');
    CHECK(has(read(cfb({{"Workbook", big}}), "noext").text, "Rex\tdog\t3.5"));

    const auto p = read(cfb({{"PowerPoint Document", ppt()}}), "deck.ppt");
    CHECK_EQ(p.kind, "ppt");
    CHECK(has(p.text, "[slide 1]\nPets of the year\nRex the dog\nDrawn caption\n"));
    CHECK_EQ(p.slides.value_or(0), 1u);

    const auto m = read(msg(), "visit.msg");
    CHECK_EQ(m.kind, "msg");
    CHECK(has(m.text, "Subject: Vet visit\nFrom: Alice\nDate: 2023-11-14"));
    CHECK(has(m.text, "Rex is due on Monday."));
    CHECK(has(m.text, "Attachments: notes.txt"));
    CHECK(has(m.text, "=== notes.txt ===\nbring the leash"));
    CHECK_EQ(m.title, "Vet visit");

    // password-protected OOXML (an OLE file holding EncryptedPackage), and an OLE file of no known kind
    auto locked = extract_text(bytes(cfb({{"EncryptionInfo", std::string(200, 'x')}, {"EncryptedPackage", std::string(5000, 'y')}})), "secret.docx");
    REQUIRE(!locked);
    CHECK(has(locked.error().message, "password-protected"));
    auto empty_ole = extract_text(bytes(cfb({{"Junk", std::string(100, '\x01')}})), "thing.vsd");
    CHECK(!empty_ole);
}

TEST(pictures_inside_old_office_streams_are_carved) {
    const std::string png = more("pic.png");
    const auto x = read(cfb({{"Workbook", xls()}, {"Pictures", "header" + png + "trailer"}}), "pets.xls");
    REQUIRE(x.pictures.size() == 1u);
    CHECK(x.pictures[0].data == png);
    // a JPEG with an EXIF thumbnail ends at its own end-of-image marker, not the thumbnail's
    const std::string jpg = more("preview.jpg");
    const auto y = read(cfb({{"Workbook", xls()}, {"Data", jpg + std::string(3000, '\0')}}), "pets.xls");
    REQUIRE(y.pictures.size() == 1u);
    CHECK(y.pictures[0].data == jpg);
}

TEST(opendocument_and_iwork_are_read) {
    const auto o = read(more("dogs.odt"), "dogs.odt");
    CHECK_EQ(o.kind, "odt");
    CHECK(has(o.text, "Dogs Paper\nDogs are loyal companions.\nBreed\tSize\nBeagle\tSmall\n"));
    const auto op = read(more("dogspic.odt"), "dogspic.odt");
    REQUIRE(op.pictures.size() == 1u);
    CHECK_EQ(op.pictures[0].name, "Pictures/p1.png");

    const std::string storage = pb_int(1, 0) + pb_bytes(3, "Hello from Pages\xe2\x80\xa9Second line\xef\xbf\xbc");
    const std::string pages = zip_of({{"Index/Document.iwa", iwa({{2001, storage}})},
                                      {"Index/DocumentStylesheet.iwa", iwa({{2001, pb_bytes(3, "Heading Style")}})},
                                      {"preview.jpg", more("preview.jpg")},
                                      {"Data/photo-12.png", more("pic.png")}});
    const auto pg = read(pages, "Essay.pages");
    CHECK_EQ(pg.kind, "pages");
    CHECK(has(pg.text, "Hello from Pages\nSecond line"));
    CHECK(!has(pg.text, "Heading Style"));   // stylesheets are left out
    REQUIRE(pg.pictures.size() == 2u);
    CHECK(has(pg.pictures[0].name, "preview"));

    const std::string list = pb_int(1, 1) + pb_bytes(3, pb_int(1, 1) + pb_int(2, 1) + pb_bytes(3, "Beagle")) +
                             pb_bytes(3, pb_int(1, 2) + pb_int(2, 1) + pb_bytes(3, "Collie"));
    const auto nb = read(zip_of({{"Index/Document.iwa", iwa({{2001, pb_bytes(3, "Sheet notes")}})},
                                 {"Index/Tables/DataList-1.iwa", iwa({{6005, list}})}}),
                         "Dogs.numbers");
    CHECK_EQ(nb.kind, "numbers");
    CHECK(has(nb.text, "Beagle\nCollie"));
    // a damaged IWA chunk is skipped, not fatal
    CHECK_EQ(read(zip_of({{"Index/Document.iwa", std::string("\0\xff\xff\x00garbage", 11)}}), "x.key").kind, "key");
}

TEST(databases_archives_and_binaries_are_read) {
    const auto db = read(more("db.sqlite"), "pets.sqlite");
    CHECK_EQ(db.kind, "sqlite");
    CHECK(has(db.text, "[Table: pets] 2 rows\nCREATE TABLE pets(name text, kind text, age int)\nname\tkind\tage\nRex\tdog\t3\nTom\tcat\t5\n"));
    CHECK(!extract_text(bytes(std::string("SQLite format 3\0", 16) + std::string(2000, '\x7f')), "bad.db"));

    for (const char* a : {"arc.7z", "arc.tar.gz", "arc.zip"}) {
        const auto r = read(more(a), a);
        CHECK_EQ(r.kind, "archive");
        CHECK(has(r.text, "3 files, 1 picture"));
        CHECK(has(r.text, "=== dogs.docx ===\nDogs Paper"));
        CHECK(has(r.text, "=== sub/notes.txt ===\nhello from the archive"));
        REQUIRE(r.pictures.size() == 1u);
        CHECK_EQ(r.pictures[0].name, "sub/pic.png");
    }
    for (const char* a : {"notes.txt.gz", "notes.txt.xz"}) {   // one compressed file: its own text and kind
        const auto r = read(more(a), a);
        CHECK_EQ(r.text, "hello from the archive\n");
        CHECK_EQ(r.kind, "text");
    }
    // archives inside archives, three deep at most; members that are programs are listed, not dumped
    std::string nested = zip_of({{"deep.txt", "bottom"}});
    for (int i = 0; i < 4; ++i) nested = zip_of({{"level.zip", nested}, {"tool.exe", "MZ" + std::string(300, '\0')}});
    const auto n = read(nested, "nested.zip");
    CHECK(has(n.text, "nested too deeply"));
    CHECK(has(n.text, "tool.exe: "));
    // damaged archive data
    CHECK(!extract_text(bytes(std::string("7z\xbc\xaf\x27\x1c", 6) + std::string(500, '\x55')), "broken.7z"));

    std::string prog = std::string("\xcf\xfa\xed\xfe", 4) + std::string(64, '\0') + "usage: tool [--verbose] file" + std::string(10, '\0') +
                       "/usr/lib/libSystem.B.dylib" + std::string(10, '\0') + "error: cannot open the file";
    const auto b = read(prog, "tool");
    CHECK_EQ(b.kind, "binary");
    CHECK(b.text.starts_with("This is a 64-bit Mach-O program or library (macOS)"));
    CHECK(has(b.text, "usage: tool [--verbose] file"));
    auto noise = extract_text(bytes(std::string("\xcf\xfa\xed\xfe", 4) + std::string(500, '\0')), "empty-tool");
    REQUIRE(!noise);
    CHECK(has(noise.error().message, "Mach-O"));
}

TEST(pictures_inside_documents_are_kept) {
    const auto d = read(more("dogspic.docx"), "dogspic.docx");
    REQUIRE(d.pictures.size() == 1u);
    CHECK_EQ(d.pictures[0].name, "word/media/image1.png");
    CHECK(d.pictures[0].data == more("pic.png"));
    const auto r = read(more("pict.rtf"), "pict.rtf");
    CHECK_EQ(r.text, "Hello RTF with picture.");
    REQUIRE(r.pictures.size() == 1u);
    CHECK(r.pictures[0].data == more("pic.png"));
    const auto h = read(more("inline.html"), "inline.html");
    REQUIRE(h.pictures.size() == 1u);
    CHECK(h.pictures[0].data == more("pic.png"));
    CHECK(has(h.text, "data:image/png;base64,…"));   // the base64 text is not sent as text
    CHECK(h.text.size() < 200);
    // a picture on its own (the server reads these itself, but the library keeps them as pictures)
    const auto p = read(more("pic.psd"), "art.psd");
    CHECK_EQ(p.kind, "image");
    CHECK_EQ(p.pictures.size(), 1u);
    // icons and bullets (under 1 KB) and duplicates are dropped
    const std::string tiny = std::string("\x89PNG\r\n\x1a\n", 8) + std::string(100, 'x') + "IEND" + std::string(4, '\0');
    CHECK(read(cfb({{"Workbook", xls()}, {"Data", tiny}}), "a.xls").pictures.empty());
    CHECK_EQ(read(zip_of({{"a.png", more("pic.png")}, {"b.png", more("pic.png")}}), "two.zip").pictures.size(), 1u);
}

TEST(mutation_loop_over_the_new_formats) {
    const std::vector<std::pair<std::string, std::string>> seeds = {
        {"a.doc", more("dogs.doc")},           {"a.xls", cfb({{"Workbook", xls()}})}, {"a.ppt", cfb({{"PowerPoint Document", ppt()}})},
        {"a.msg", msg()},                      {"a.odt", more("dogs.odt")},           {"a.sqlite", more("db.sqlite")},
        {"a.7z", more("arc.7z")},              {"a.tar.gz", more("arc.tar.gz")},     {"a.rtf", more("pict.rtf")},
        {"a.pages", zip_of({{"Index/Document.iwa", iwa({{2001, pb_bytes(3, "Hello")}})}})}};
    std::mt19937 rng(20261211);
    for (const auto& [name, seed] : seeds) {
        for (int i = 0; i < 150; ++i) {
            std::string m = seed;
            const int edits = 1 + static_cast<int>(rng() % 8);
            for (int k = 0; k < edits && !m.empty(); ++k) {
                const std::size_t at = rng() % m.size();
                switch (rng() % 3) {
                case 0: m[at] = static_cast<char>(rng() & 0xFF); break;
                case 1: m.erase(at, std::min<std::size_t>(m.size() - at, rng() % 64)); break;
                default: m.insert(at, std::string(rng() % 16, static_cast<char>(rng() & 0xFF))); break;
                }
            }
            (void)extract_text(bytes(m), name, Purpose::attachment);   // any result or error, never a crash or hang
        }
    }
    CHECK(true);
}
