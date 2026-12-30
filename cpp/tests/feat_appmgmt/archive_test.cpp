// Strict tar / zip extraction: good archives, hostile archives, and a fixed-seed mutation loop (run it under
// ASan+UBSan: every mutated archive must be refused or extracted inside the folder, never crash).
#include <cstdio>
#include <filesystem>
#include <random>

#include "archive.hpp"
#include "astrala/docs/zip.hpp"
#include "helpers.hpp"
#include "test.hpp"

using namespace appmgmt_test;
using astrala::appmgmt::safe_extract;
namespace stdfs = std::filesystem;

namespace {

constexpr int kMutationIterations = 3000;   // fixed seed, see below

std::string extract_error(const std::string& name, std::string_view bytes) {
    const auto dir = scratch("arch-" + name);
    write_file(dir / name, bytes);
    auto r = safe_extract(dir / name, dir / "out");
    return r ? std::string() : r.error().code + ": " + r.error().message;
}

bool out_empty(const std::string& name) {
    std::error_code ec;
    const auto out = scratch("dummy").parent_path() / ("arch-" + name) / "out";
    return !stdfs::exists(out, ec) || stdfs::is_empty(out, ec);
}

std::string good_tar() {
    return tar_build({{'5', "llama-b1/", "", "", 0755},
                      {'0', "llama-b1/llama-server", "#!/bin/sh\necho version: 1\n", "", 0755},
#if !ASTRALA_WINDOWS   // symbolic links are refused there (see archive_good_tar_gz)
                      {'2', "llama-b1/libx.dylib", "", "libx.1.dylib", 0777},
#endif
                      {'0', "llama-b1/libx.1.dylib", "lib", "", 0644},
                      {'1', "llama-b1/copy", "", "llama-b1/libx.1.dylib", 0644}});
}

}   // namespace

TEST(archive_good_tar_gz) {
    const auto dir = scratch("arch-good");
    write_file(dir / "a.tar.gz", gzip(good_tar()));
    auto r = safe_extract(dir / "a.tar.gz", dir / "out");
    if (!r) std::fprintf(stderr, "  safe_extract: %s\n", r.error().message.c_str());
    REQUIRE(r.has_value());
    std::error_code ec;
#if ASTRALA_WINDOWS
    CHECK_EQ(r->size(), 4u);
    CHECK(extract_error("link.tar", tar_build({{'0', "a", "x", "", 0644}, {'2', "l", "", "a", 0777}})).find("not unpacked on Windows") !=
          std::string::npos);
    CHECK(out_empty("link.tar"));
#else
    CHECK_EQ(r->size(), 5u);
#endif
    CHECK(stdfs::is_regular_file(dir / "out/llama-b1/llama-server", ec));
#if !ASTRALA_WINDOWS
    CHECK(stdfs::is_symlink(dir / "out/llama-b1/libx.dylib", ec));
#endif
    CHECK(stdfs::is_regular_file(dir / "out/llama-b1/copy", ec));
    const auto perms = stdfs::status(dir / "out/llama-b1/llama-server").permissions();
    CHECK((perms & stdfs::perms::owner_exec) != stdfs::perms::none);
#if !ASTRALA_WINDOWS   // there the bits only say whether the file is read-only
    CHECK((stdfs::status(dir / "out/llama-b1/libx.1.dylib").permissions() & stdfs::perms::others_write) == stdfs::perms::none);
#endif
}

TEST(archive_good_zip) {
    auto w = astrala::docs::ZipWriter::to_memory(true);
    REQUIRE(w.add("d/llama-server", std::string_view("x")).has_value());
    REQUIRE(w.finish().has_value());
    const auto dir = scratch("arch-zip");
    write_file(dir / "a.zip", w.take());
    auto r = safe_extract(dir / "a.zip", dir / "out");
    REQUIRE(r.has_value());
    std::error_code ec;
    CHECK(stdfs::is_regular_file(dir / "out/d/llama-server", ec));
}

TEST(archive_hostile_tar) {
    CHECK(extract_error("up.tar", tar_build({{'0', "../evil", "x", "", 0644}})).find("path goes up") != std::string::npos);
    CHECK(out_empty("up.tar"));
    CHECK(extract_error("abs.tar", tar_build({{'0', "/etc/evil", "x", "", 0644}})).find("absolute or empty path") != std::string::npos);
    CHECK(extract_error("deep.tar", tar_build({{'0', "a/b/../../../x", "x", "", 0644}})).find("path goes up") != std::string::npos);
    CHECK(extract_error("lnabs.tar", tar_build({{'2', "l", "", "/etc/passwd", 0777}})).find("link to an absolute path") != std::string::npos);
    CHECK(extract_error("lnup.tar", tar_build({{'2', "a/l", "", "../../x", 0777}})).find("link points outside") != std::string::npos);
    CHECK(extract_error("dev.tar", tar_build({{'3', "dev", "", "", 0644}})).find("special file") != std::string::npos);
    CHECK(extract_error("fifo.tar", tar_build({{'6', "fifo", "", "", 0644}})).find("special file") != std::string::npos);
    CHECK(extract_error("bs.tar", tar_build({{'0', "a\\b", "x", "", 0644}})).find("unsafe_archive") != std::string::npos);
    // a symlink to a folder, then a file written "through" it
    const std::string through = tar_build({{'2', "a", "", ".", 0777}, {'2', "a/b", "", "..", 0777}, {'0', "a/b/x", "x", "", 0644}});
    CHECK(!extract_error("through.tar", through).empty());
    CHECK(out_empty("through.tar"));
    // chained links that resolve outside only together
    const std::string chain = tar_build({{'5', "d/", "", "", 0755}, {'2', "d/l1", "", "..", 0777}, {'2', "l2", "", "d/l1/..", 0777}});
    CHECK(!extract_error("chain.tar", chain).empty());
    CHECK(out_empty("chain.tar"));
    // hard link to a member that does not exist
    CHECK(!extract_error("hl.tar", tar_build({{'1', "h", "", "missing", 0644}})).empty());
    // pax path that goes up; global header setting the path
    std::string pax = pax_member("x", {{"path", "../../evil"}}) + tar_build({{'0', "ok", "x", "", 0644}});
    CHECK(extract_error("pax.tar", pax).find("path goes up") != std::string::npos);
    std::string gpax = pax_member("g", {{"path", "x"}}) + tar_build({{'0', "ok", "x", "", 0644}});
    CHECK(extract_error("gpax.tar", gpax).find("unsafe_archive") != std::string::npos);
    std::string sparse = pax_member("x", {{"GNU.sparse.major", "1"}}) + tar_build({{'0', "ok", "x", "", 0644}});
    CHECK(!extract_error("sparse.tar", sparse).empty());
    // bad checksum
    std::string bad = good_tar();
    bad[148] = '7';
    CHECK(!extract_error("cksum.tar", bad).empty());
    // truncated data
    std::string trunc = tar_build({{'0', "f", std::string(5000, 'a'), "", 0644}}, false);
    trunc.resize(2000);
    CHECK(!extract_error("trunc.tar", trunc).empty());
    CHECK(!extract_error("trunc.tar.gz", gzip(good_tar()).substr(0, 60)).empty());
    // gzip with trailing garbage after the tar end blocks: like tarfile, reading stops at the end marker
    CHECK(extract_error("garbage.tar.gz", gzip(good_tar()) + "GARBAGE").empty());
    CHECK_EQ(extract_error("x.bin", "hello").find("not a zip or tar archive") != std::string::npos, true);
}

TEST(archive_size_limits) {
    const auto dir = scratch("arch-limit");
    write_file(dir / "big.tar.gz", gzip(tar_build({{'0', "f", std::string(200000, 'a'), "", 0644}})));
    astrala::appmgmt::ExtractLimits lim;
    lim.max_total = 100000;
    lim.max_member = 100000;
    auto r = safe_extract(dir / "big.tar.gz", dir / "out", lim);
    REQUIRE(!r.has_value());
    std::error_code ec;
    CHECK(!stdfs::exists(dir / "out/f", ec));
    // a gzip bomb: the decoder stops at the limit
    write_file(dir / "bomb.tar.gz", gzip(tar_build({{'0', "z", std::string(4 * 1024 * 1024, '\0'), "", 0644}})));
    lim.max_total = 1024 * 1024;
    lim.max_member = 1024 * 1024;
    CHECK(!safe_extract(dir / "bomb.tar.gz", dir / "out2", lim).has_value());
    CHECK(!stdfs::exists(dir / "out2/z", ec));
}

TEST(archive_hostile_zip) {
    auto w = astrala::docs::ZipWriter::to_memory(true);
    astrala::docs::ZipEntryOptions link;
    link.external_attr = (0120777U << 16);
    REQUIRE(w.add("l", std::string_view("/etc/passwd"), link).has_value());
    REQUIRE(w.finish().has_value());
    CHECK(extract_error("ln.zip", w.take()).find("unsafe_archive") != std::string::npos);
    CHECK(out_empty("ln.zip"));
}

TEST(archive_mutation_loop) {
    // Fixed seed: the same 3000 mutated archives every run (bit flips, byte overwrites, truncation, duplicated
    // blocks) of a tar holding files, folders, symlinks, hard links and a pax record.
    std::mt19937_64 rng(0x5EED2023ULL);
    const std::string base_tar = pax_member("x", {{"path", "llama-b1/long-name-file"}}) + good_tar();
    const auto dir = scratch("arch-mut");
    int extracted = 0, refused = 0;
    for (int i = 0; i < kMutationIterations; ++i) {
        std::string t = base_tar;
        const int ops = 1 + static_cast<int>(rng() % 4);
        for (int k = 0; k < ops; ++k) {
            switch (rng() % 5) {
                case 0: t[rng() % t.size()] ^= static_cast<char>(1U << (rng() % 8)); break;
                case 1: t[rng() % t.size()] = static_cast<char>(rng() % 256); break;
                case 2: t.resize(rng() % t.size()); if (t.empty()) t = "x"; break;
                case 3: { const auto at = (rng() % (t.size() / 512 + 1)) * 512; if (at < t.size()) t.insert(at, t.substr(at, 512)); } break;
                default: { const auto at = (rng() % (t.size() / 512 + 1)) * 512 + 124; if (at + 12 <= t.size()) t.replace(at, 11, "77777777777"); } break;
            }
        }
        const bool gz = (i % 2) == 1;
        const auto file = dir / (gz ? "m.tar.gz" : "m.tar");
        write_file(file, gz ? gzip(t) : t);
        const auto out = dir / std::format("o{}", i % 4);
        std::error_code ec;
        stdfs::remove_all(out, ec);
        auto r = safe_extract(file, out);
        if (r) {
            ++extracted;
            // everything written stays inside `out`
            for (auto it = stdfs::recursive_directory_iterator(out, ec); !ec && it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
                if (it->is_symlink(ec)) {
                    const auto real = stdfs::weakly_canonical(it->path(), ec);
                    const auto root = stdfs::weakly_canonical(out, ec);
                    CHECK(real.string().starts_with(root.string()));
                }
            }
        } else {
            ++refused;
        }
    }
    std::printf("  mutation loop: %d iterations, %d extracted, %d refused\n", kMutationIterations, extracted, refused);
    CHECK(refused > 0);
    CHECK(extracted + refused == kMutationIterations);
}
