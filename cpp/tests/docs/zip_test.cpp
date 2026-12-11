// Zip reader/writer and gzip tests. Fixtures were written by CPython's zipfile (tests/docs/make_fixtures.py);
// archives written here are compared with goldens CPython read once (fixtures/cpp_written*).
#include <string>
#include <vector>

#include "astrala/docs/zip.hpp"
#include "fixture.hpp"
#include "test.hpp"

using namespace astrala::docs;
using docs_test::bytes;
using docs_test::fixture;

namespace {

std::string code_of(const astrala::Error& e) { return e.code; }

astrala::Result<std::string> read_named(ZipReader& z, std::string_view name) {
    const ZipEntry* e = z.find(name);
    if (e == nullptr) return astrala::fail("not_found", std::string(name));
    return z.read(*e);
}

// By value (CHECK_EQ binds references; a value inside a temporary Result would dangle).
std::string rd(ZipReader& z, std::string_view name) {
    auto r = read_named(z, name);
    return r ? *r : "<error " + r.error().code + ">";
}

}   // namespace

TEST(zip_reads_python_archive) {
    const std::string data = fixture("zip_basic.zip");
    auto z = ZipReader::open(bytes(data));
    REQUIRE(z.has_value());
    CHECK_EQ(z->entries().size(), std::size_t{5});
    CHECK_EQ(rd(*z, "stored.txt"), std::string("stored data"));
    std::string def;
    for (int i = 0; i < 1000; ++i) def += "deflated ";
    CHECK(rd(*z, "deflated.txt") == def);
    CHECK_EQ(rd(*z, "dir/café €.txt"), std::string("utf8 name"));
    CHECK_EQ(rd(*z, "empty.txt"), std::string());
    const ZipEntry* d = z->find("dir/");
    REQUIRE(d != nullptr);
    CHECK(d->is_dir);
    CHECK_EQ(d->dos_date, static_cast<std::uint16_t>(((2026 - 1980) << 9) | (1 << 5) | 2));
    CHECK_EQ(z->total_read(), std::uint64_t{11 + 9000 + 9});
}

TEST(zip_prepended_zip64_descriptor_cp437) {
    auto pre = fixture("zip_prepended.zip");
    auto z = ZipReader::open(bytes(pre));
    REQUIRE(z.has_value());
    CHECK_EQ(rd(*z, "stored.txt"), std::string("stored data"));

    auto big = fixture("zip_zip64.zip");
    auto z64 = ZipReader::open(bytes(big));
    REQUIRE(z64.has_value());
    std::string want;
    for (int i = 0; i < 100; ++i) want += "zip64 entry ";
    CHECK(rd(*z64, "big.bin") == want);

    auto desc = fixture("zip_descriptor.zip");
    auto zd = ZipReader::open(bytes(desc));
    REQUIRE(zd.has_value());
    CHECK((zd->entries()[0].flags & 0x8) != 0);
    CHECK(read_named(*zd, "desc.txt").has_value());

    auto cp = fixture("zip_cp437.zip");
    auto zc = ZipReader::open(bytes(cp));
    REQUIRE(zc.has_value());
    CHECK_EQ(zc->entries()[0].name, std::string("é.txt"));
}

TEST(zip_refuses_unsafe_names_links_encryption_duplicates_overlap) {
    for (const char* f : {"zip_name_dotdot.zip", "zip_name_abs.zip", "zip_name_drive.zip", "zip_name_backslash.zip",
                          "zip_name_nul.zip", "zip_name_inner_dotdot.zip", "zip_name_empty_part.zip", "zip_symlink.zip"}) {
        const std::string data = fixture(f);
        REQUIRE(!data.empty());
        auto z = ZipReader::open(bytes(data));
        CHECK(!z.has_value());
        if (!z) CHECK_EQ(code_of(z.error()), std::string("unsafe"));
    }
    auto enc = fixture("zip_encrypted.zip");
    auto ze = ZipReader::open(bytes(enc));
    REQUIRE(!ze.has_value());
    CHECK_EQ(ze.error().code, std::string("unsupported"));
    for (const char* f : {"zip_dup.zip", "zip_overlap.zip"}) {
        auto data = fixture(f);
        auto z = ZipReader::open(bytes(data));
        REQUIRE(!z.has_value());
        CHECK_EQ(z.error().code, std::string("damaged"));
    }
    CHECK(zip_name_problem("a/b/c.txt") == std::nullopt);
    CHECK(zip_name_problem("dir/") == std::nullopt);
    CHECK(zip_name_problem("a/./b").has_value());
    CHECK(zip_name_problem(std::string(2000, 'a')).has_value());
}

TEST(zip_bombs_are_capped) {
    // Ratio: 60 MiB of zeros in ~60 KB.
    auto ratio = fixture("zip_bomb_ratio.zip");
    auto z = ZipReader::open(bytes(ratio), ZipLimits{.max_entry_bytes = 100ull << 20, .max_total_bytes = 200ull << 20});
    REQUIRE(z.has_value());
    auto r = z->read(z->entries()[0]);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("limit"));
    CHECK_EQ(z->total_read(), std::uint64_t{0});   // refused before anything was inflated
    // Default caps: the per-entry cap fires first.
    auto zdef = ZipReader::open(bytes(ratio));
    REQUIRE(zdef.has_value());
    CHECK(!zdef->read(zdef->entries()[0]).has_value());
    // Nested: the inner archive is read as bytes and is not expanded by anything here.
    auto nested = fixture("zip_bomb_nested.zip");
    auto zn = ZipReader::open(bytes(nested));
    REQUIRE(zn.has_value());
    auto inner = read_named(*zn, "inner.zip");
    REQUIRE(inner.has_value());
    CHECK(*inner == ratio);
    // Total: 130 members of 1 MiB with a 120 MiB total cap.
    auto total = fixture("zip_bomb_total.zip");
    auto zt = ZipReader::open(bytes(total));
    REQUIRE(zt.has_value());
    bool refused = false;
    for (const auto& e : zt->entries()) {
        auto got = zt->read(e);
        if (!got) {
            CHECK_EQ(got.error().code, std::string("limit"));
            refused = true;
            break;
        }
    }
    CHECK(refused);
    CHECK(zt->total_read() <= kZipMaxTotalBytes);
}

TEST(zip_lying_sizes_and_bad_crc) {
    for (const char* f : {"zip_lie_small.zip", "zip_lie_big.zip", "zip_bad_crc.zip"}) {
        auto data = fixture(f);
        auto z = ZipReader::open(bytes(data));
        REQUIRE(z.has_value());
        auto r = z->read(z->entries()[0]);
        CHECK(!r.has_value());
        if (!r) CHECK_EQ(r.error().code, std::string("damaged"));
    }
}

TEST(zip_writer_roundtrip_and_determinism) {
    auto build = [] {
        ZipWriter w = ZipWriter::to_memory(true);
        CHECK(w.add("a.txt", std::string_view("hello")).has_value());
        CHECK(w.add("stored.bin", std::string_view("raw raw"), {.method = ZipMethod::stored}).has_value());
        CHECK(w.add_directory("sub").has_value());
        CHECK(w.add("sub/café.txt", std::string_view("utf8")).has_value());
        CHECK(w.add("big/zip64.txt", std::string_view("forced"), {.force_zip64 = true}).has_value());
        CHECK(w.begin("stream.txt").has_value());
        for (int i = 0; i < 1000; ++i) CHECK(w.write(bytes("streamed chunk ")).has_value());
        CHECK(w.end().has_value());
        CHECK(!w.add("a.txt", std::string_view("dup")).has_value());
        CHECK(!w.add("../evil", std::string_view("x")).has_value());
        CHECK(w.finish().has_value());
        return w.take();
    };
    const std::string one = build();
    const std::string two = build();
    CHECK(one == two);   // deterministic timestamps
    auto z = ZipReader::open(bytes(one));
    REQUIRE(z.has_value());
    CHECK_EQ(z->entries().size(), std::size_t{6});
    CHECK_EQ(rd(*z, "a.txt"), std::string("hello"));
    CHECK_EQ(rd(*z, "stored.bin"), std::string("raw raw"));
    CHECK_EQ(rd(*z, "sub/café.txt"), std::string("utf8"));
    CHECK((z->find("sub/café.txt")->flags & 0x800) != 0);
    CHECK_EQ(rd(*z, "big/zip64.txt"), std::string("forced"));
    CHECK_EQ(read_named(*z, "stream.txt")->size(), std::size_t{15000});
    CHECK(z->find("sub/")->is_dir);

    // Byte-identical to fixtures/cpp_written.zip: that archive, written by this code on 2026-12-10, was read back by
    // CPython's zipfile (testzip clean; names, contents, DOS times and methods as written).
    auto path = docs_test::scratch() / "written.zip";
    std::filesystem::remove(path);
    auto fw = ZipWriter::to_file(path, true);
    REQUIRE(fw.has_value());
    CHECK(fw->add("hello.txt", std::string_view("hello from C++")).has_value());
    CHECK(fw->add("dir/über.txt", std::string_view("umlaut"), {.mtime = DosTime{2024, 2, 29, 13, 37, 42}}).has_value());
    CHECK(fw->add("zip64.bin", std::string_view("zip64 local extra"), {.force_zip64 = true}).has_value());
    CHECK(fw->add("stored.txt", std::string_view("stored"), {.method = ZipMethod::stored}).has_value());
    CHECK(fw->finish().has_value());
    CHECK(!ZipWriter::to_file(path).has_value());   // never overwrites
    auto back = ZipReader::open_file(path);
    REQUIRE(back.has_value());
    CHECK_EQ(rd(*back, "dir/über.txt"), std::string("umlaut"));
    CHECK(docs_test::slurp(path).value_or("") == fixture("cpp_written.zip"));
    auto many = ZipWriter::to_memory(true);
    for (int i = 0; i < 70000; ++i) CHECK(many.add(std::format("f{}", i), std::string_view(""), {.method = ZipMethod::stored}).has_value());
    CHECK(many.finish().has_value());
    const std::string m = many.take();
    auto zm = ZipReader::open(bytes(m));   // more than 65535 entries: zip64 end records
    REQUIRE(zm.has_value());
    CHECK_EQ(zm->entries().size(), std::size_t{70000});
    // The 70000-entry archive CPython's zipfile read on 2026-12-10 (6137878 bytes): same size, same first and last
    // 512 bytes (local headers of the first entries; zip64 end record, locator and end record).
    CHECK_EQ(m.size(), std::size_t{6137878});
    CHECK(m.size() >= 512 && m.substr(0, 512) == fixture("cpp_written_many.head"));
    CHECK(m.size() >= 512 && m.substr(m.size() - 512) == fixture("cpp_written_many.tail"));
    auto mp = docs_test::scratch() / "written_many.zip";
    std::filesystem::remove(mp);
    std::ofstream(mp, std::ios::binary) << m;
}

TEST(zip_truncated_at_every_offset) {
    const std::string data = fixture("zip_basic.zip");
    for (std::size_t n = 0; n < data.size(); ++n) {
        auto z = ZipReader::open(bytes(std::string_view(data).substr(0, n)));
        if (z) {
            for (const auto& e : z->entries()) (void)z->read(e);
        }
    }
    // Cutting the front off is prepended-data in reverse: never a crash.
    for (std::size_t n = 1; n < data.size(); n += 7) {
        auto z = ZipReader::open(bytes(std::string_view(data).substr(n)));
        if (z) for (const auto& e : z->entries()) (void)z->read(e);
    }
    CHECK(true);
}

TEST(zip_mutation_loop) {
    docs_test::Rng rng(0x5eed0001);
    const std::string seeds[] = {fixture("zip_basic.zip"), fixture("zip_zip64.zip"), fixture("zip_descriptor.zip"),
                                 fixture("report.docx")};
    std::size_t opened = 0;
    for (int i = 0; i < 6000; ++i) {
        const std::string m = docs_test::mutate(seeds[static_cast<std::size_t>(i) % std::size(seeds)], rng);
        auto z = ZipReader::open(bytes(m));
        if (!z) continue;
        ++opened;
        for (const auto& e : z->entries()) (void)z->read(e);
    }
    CHECK(opened > 0);
}

TEST(gzip_roundtrip_multi_member_and_limits) {
    const std::string payload(100000, 'g');
    auto c = gzip_compress(bytes(payload));
    REQUIRE(c.has_value());
    auto d = gzip_decompress(bytes(*c), 1 << 20);
    REQUIRE(d.has_value());
    CHECK(*d == payload);
    CHECK(!gzip_decompress(bytes(*c), 1000).has_value());
    auto multi = fixture("multi.gz");
    CHECK(gzip_decompress(bytes(multi), 100).value_or("") == "first second");
    auto plain = fixture("plain.gz");
    auto p = gzip_decompress(bytes(plain), 1 << 20);
    REQUIRE(p.has_value());
    CHECK_EQ(p->size(), std::size_t{650});
    CHECK(gzip_decompress(bytes(plain + std::string(16, '\0')), 1 << 20).has_value());
    CHECK(!gzip_decompress(bytes(plain + "junk"), 1 << 20).has_value());
    for (std::size_t n = 0; n < plain.size(); ++n) (void)gzip_decompress(bytes(std::string_view(plain).substr(0, n)), 1 << 20);
    docs_test::Rng rng(7);
    for (int i = 0; i < 3000; ++i) (void)gzip_decompress(bytes(docs_test::mutate(plain, rng)), 1 << 20);
    CHECK_EQ(crc32(bytes("123456789")), 0xCBF43926u);   // the CRC-32 check value
}

TEST(zip_invalid_utf8_names_and_overflowing_sizes) {
    auto make = [] {
        auto w = ZipWriter::to_memory(true);
        CHECK(w.add("ab.txt", std::string_view("payload")).has_value());
        CHECK(w.finish().has_value());
        return w.take();
    };
    const std::string good = make();
    const std::size_t cd = good.rfind("PK\x01\x02");
    const std::size_t lh = good.find("PK\x03\x04");
    REQUIRE(cd != std::string::npos && lh == 0);
    // UTF-8 flag with bytes that are not UTF-8.
    std::string bad = good;
    bad[lh + 7] = static_cast<char>(bad[lh + 7] | 0x08);
    bad[cd + 9] = static_cast<char>(bad[cd + 9] | 0x08);
    bad.replace(lh + 30, 2, "\xff\xfe");
    bad.replace(cd + 46, 2, "\xff\xfe");
    auto z = ZipReader::open(bytes(bad));
    REQUIRE(!z.has_value());
    CHECK_EQ(z.error().code, std::string("damaged"));
    // A declared size near 4 GiB: refused by the cap before anything is allocated or inflated.
    std::string huge = good;
    huge.replace(cd + 24, 4, std::string("\xfe\xff\xff\xff", 4));
    auto zh = ZipReader::open(bytes(huge));
    REQUIRE(zh.has_value());
    auto r = zh->read(zh->entries()[0]);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("limit"));
    // 0xFFFFFFFF without a zip64 extra field is taken literally (as CPython does) and refused by the cap.
    std::string z64 = good;
    z64.replace(cd + 24, 4, std::string("\xff\xff\xff\xff", 4));
    auto z6 = ZipReader::open(bytes(z64));
    REQUIRE(z6.has_value());
    CHECK(z6->read(z6->entries()[0]).error().code == "limit");
    // A local header offset pointing past the directory, and an entry count that cannot fit.
    std::string off = good;
    off.replace(cd + 42, 4, std::string("\xf0\xff\xff\x7f", 4));
    CHECK(!ZipReader::open(bytes(off)).has_value());
    std::string count = good;
    const std::size_t eocd = good.rfind("PK\x05\x06");
    count.replace(eocd + 8, 4, std::string("\xff\xff\xff\xff", 4));
    CHECK(!ZipReader::open(bytes(count)).has_value());
    // Embedded NUL bytes in the data are just data.
    auto w = ZipWriter::to_memory(true);
    CHECK(w.add("nul.bin", std::string_view("a\0b", 3)).has_value());
    CHECK(w.finish().has_value());
    const std::string nul = w.take();
    auto zn = ZipReader::open(bytes(nul));
    REQUIRE(zn.has_value());
    CHECK(zn->read(zn->entries()[0]).value_or("") == std::string_view("a\0b", 3));
}
