// multipart/form-data and urlencoded forms: corpus, hostile boundaries, every split, limits, temp files, mutation.
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "astrala/base/fs.hpp"
#include "astrala/http/http.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::http;

namespace {

const std::filesystem::path kScratch = std::filesystem::path(ASTRALA_HTTP_TEST_DATA) / "multipart";

std::string body_of(std::string_view boundary, const std::vector<std::string>& parts, std::string_view preamble = "",
                    std::string_view epilogue = "") {
    std::string out(preamble);
    for (const auto& p : parts) out += std::format("--{}\r\n{}\r\n", boundary, p);
    out += std::format("--{}--\r\n{}", boundary, epilogue);
    return out;
}

Result<Form> form_of(std::string_view content_type, std::string body, FormOptions opts = {}) {
    Headers h;
    h.add("Content-Type", std::string(content_type));
    auto r = Request::synthetic("POST", "/upload", std::move(h), std::move(body));
    if (!r) return std::unexpected(r.error());
    r->set_body_limit(64u << 20);
    return read_form(*r, opts);
}

struct Collected {
    std::vector<std::string> names;
    std::vector<std::string> data;
};

Result<Collected> parse_split(std::string_view boundary, std::string_view body, std::size_t step, MultipartLimits lim = {}) {
    MultipartParser p{std::string(boundary), lim};
    Collected c;
    MultipartParser::Events ev;
    ev.begin = [&](const PartInfo& i) -> Status {
        c.names.push_back(i.name + (i.filename ? "|" + *i.filename : ""));
        c.data.emplace_back();
        return {};
    };
    ev.data = [&](std::string_view d) -> Status {
        c.data.back() += d;
        return {};
    };
    ev.end = []() -> Status { return {}; };
    for (std::size_t i = 0; i < body.size(); i += step) {
        if (auto st = p.feed(body.substr(i, step), ev); !st) return std::unexpected(st.error());
    }
    if (auto st = p.finish(); !st) return std::unexpected(st.error());
    return c;
}

}   // namespace

TEST(multipart_boundary_validation) {
    CHECK_EQ(multipart_boundary("multipart/form-data; boundary=abc").value_or(""), std::string("abc"));
    CHECK_EQ(multipart_boundary("Multipart/Form-Data; charset=utf-8; BOUNDARY=\"a b'()+_,-./:=?\"").value_or(""), std::string("a b'()+_,-./:=?"));
    CHECK_EQ(multipart_boundary("multipart/form-data; boundary=----WebKitFormBoundary7MA4YWxkTrZu0gW").value_or(""),
             std::string("----WebKitFormBoundary7MA4YWxkTrZu0gW"));
    for (std::string_view bad : {"multipart/form-data", "multipart/form-data; boundary=", "multipart/form-data; boundary=\"\"",
                                 "multipart/mixed; boundary=a", "text/plain; boundary=a",
                                 "multipart/form-data; boundary=\"ends \"", "multipart/form-data; boundary=a\x01",
                                 "multipart/form-data; boundary=\"a\"b\"", "multipart/form-data; boundary=a;b",
                                 "multipart/form-data; boundary=\"unterminated"}) {
        auto r = multipart_boundary(bad);
        CHECK(!r.has_value());
        if (r) std::fputs(std::format("    accepted: {:?} -> {:?}\n", bad, *r).c_str(), stderr);
    }
    CHECK(multipart_boundary(std::format("multipart/form-data; boundary={}", std::string(70, 'b'))).has_value());
    CHECK(!multipart_boundary(std::format("multipart/form-data; boundary={}", std::string(71, 'b'))).has_value());
}

TEST(multipart_corpus_every_split) {
    const std::string b = "XyZ";
    const std::string body = body_of(b, {
        "Content-Disposition: form-data; name=\"agent_id\"\r\n\r\n42",
        "Content-Disposition: form-data; name=\"file\"; filename=\"ref.wav\"\r\nContent-Type: audio/wav\r\n\r\nRIFF\r\n--XyY\r\n-XyZ\n--XyZ\r\n--Xy",
        "content-disposition: form-data; name=\"empty\"\r\n\r\n",
        "Content-Disposition: form-data; name=\"q\\\"uote\"; filename=\"a\\\\b.txt\"\r\n\r\nx",
    }, "preamble ignored\r\n", "epilogue ignored");
    for (std::size_t step = 1; step <= body.size(); step += (step < 16 ? 1 : 13)) {
        auto c = parse_split(b, body, step);
        REQUIRE(c.has_value());
        REQUIRE(c->names.size() == 4);
        CHECK_EQ(c->names[0], std::string("agent_id"));
        CHECK_EQ(c->data[0], std::string("42"));
        CHECK_EQ(c->names[1], std::string("file|ref.wav"));
        CHECK_EQ(c->data[1], std::string("RIFF\r\n--XyY\r\n-XyZ\n--XyZ\r\n--Xy"));
        CHECK_EQ(c->data[2], std::string(""));
        CHECK_EQ(c->names[3], std::string("q\"uote|a\\b.txt"));
    }
    // the first boundary may start the body without CRLF, and transport padding after a delimiter is allowed
    auto c = parse_split("b", "--b  \r\nContent-Disposition: form-data; name=a\r\n\r\nv\r\n--b--", 3);
    REQUIRE(c.has_value());
    CHECK_EQ(c->data[0], std::string("v"));
}

TEST(multipart_truncated_at_every_offset) {
    const std::string body = body_of("bb", {"Content-Disposition: form-data; name=\"a\"\r\n\r\nvalue",
                                            "Content-Disposition: form-data; name=\"f\"; filename=\"x\"\r\n\r\ndata"});
    for (std::size_t i = 0; i + 2 < body.size(); ++i) {   // the final CRLF is optional (epilogue)
        auto c = parse_split("bb", std::string_view(body).substr(0, i), 1);
        CHECK(!c.has_value());
    }
    CHECK(parse_split("bb", body, 5).has_value());
}

TEST(multipart_hostile) {
    auto bad = [](std::string_view body, int status = 400, MultipartLimits lim = {}) {
        auto c = parse_split("B", body, 7, lim);
        CHECK(!c.has_value());
        if (c) std::fputs(std::format("    accepted: {:?}\n", body).c_str(), stderr);
        if (!c) CHECK_EQ(c.error().status, status);
    };
    bad("--B\r\n\r\nno disposition\r\n--B--");
    bad("--B\r\nContent-Disposition: attachment; name=a\r\n\r\nx\r\n--B--");
    bad("--B\r\nContent-Disposition: form-data\r\n\r\nx\r\n--B--");
    bad("--B\r\nContent-Disposition: form-data; name=a\r\nContent-Disposition: form-data; name=b\r\n\r\nx\r\n--B--");
    bad("--B\r\nContent-Disposition: form-data; name=a\r\n folded\r\n\r\nx\r\n--B--");
    bad("--B\r\nContent-Disposition: form-data; name=a\nX: y\r\n\r\nx\r\n--B--");
    bad("--B\r\nContent-Disposition: form-data; name=\"a\x01\"\r\n\r\nx\r\n--B--");
    bad("--B\r\nContent-Disposition: form-data; name=\"a\\\x01\"\r\n\r\nx\r\n--B--");
    bad("--B\r\nContent-Disposition: form-data; name=\"unterminated\r\n\r\nx\r\n--B--");
    bad("--B\r\nBad Header: x\r\nContent-Disposition: form-data; name=a\r\n\r\nx\r\n--B--");
    bad("--Bjunk\r\nContent-Disposition: form-data; name=a\r\n\r\nx\r\n--B--");
    bad("--B" + std::string(100, ' ') + "\r\nContent-Disposition: form-data; name=a\r\n\r\nx\r\n--B--");
    bad("--B\r\nContent-Disposition: form-data; name=\"\xFF\"\r\n\r\nx\r\n--B--");
    bad("--B\r\nX: " + std::string(9000, 'h') + "\r\n\r\n");
    std::string many = "--B\r\n";
    for (int i = 0; i < 20; ++i) many += std::format("X-{}: v\r\n", i);
    bad(many + "Content-Disposition: form-data; name=a\r\n\r\nx\r\n--B--");
    // field size, field count, file count
    MultipartLimits lim;
    lim.max_field_bytes = 10;
    bad("--B\r\nContent-Disposition: form-data; name=a\r\n\r\n" + std::string(11, 'x') + "\r\n--B--", 413, lim);
    lim = {};
    lim.max_fields = 2;
    bad("--B\r\nContent-Disposition: form-data; name=a\r\n\r\n1\r\n--B\r\nContent-Disposition: form-data; name=b\r\n\r\n2\r\n"
        "--B\r\nContent-Disposition: form-data; name=c\r\n\r\n3\r\n--B--", 400, lim);
    lim = {};
    lim.max_files = 1;
    bad("--B\r\nContent-Disposition: form-data; name=a; filename=x\r\n\r\n1\r\n--B\r\nContent-Disposition: form-data; name=b; filename=y\r\n\r\n2\r\n--B--", 400, lim);
    lim = {};
    lim.max_file_bytes = 3;
    bad("--B\r\nContent-Disposition: form-data; name=a; filename=x\r\n\r\n1234\r\n--B--", 413, lim);
    // a boundary that never appears: the parser keeps only a delimiter's worth of the preamble
    MultipartParser p("B");
    for (int i = 0; i < 1000; ++i) REQUIRE(p.feed(std::string(4096, 'q'), {}).has_value());
    CHECK(!p.finish().has_value());
}

TEST(read_form_multipart_and_urlencoded) {
    std::filesystem::create_directories(kScratch);
    const std::string body = body_of("zz", {
        "Content-Disposition: form-data; name=\"prompt\"\r\n\r\npaint it blue",
        "Content-Disposition: form-data; name=\"size\"\r\n\r\n512x512",
        "Content-Disposition: form-data; name=\"file\"; filename=\"me.wav\"\r\nContent-Type: audio/wav\r\n\r\n" + std::string(100000, 'W'),
    });
    std::filesystem::path kept;
    {
        FormOptions o;
        o.temp_dir = kScratch;
        auto f = form_of("multipart/form-data; boundary=zz", body, o);
        REQUIRE(f.has_value());
        CHECK_EQ(f->field("prompt").value_or(""), std::string_view("paint it blue"));
        CHECK_EQ(f->field("size").value_or(""), std::string_view("512x512"));
        const UploadedFile* file = f->file("file");
        REQUIRE(file != nullptr);
        CHECK_EQ(file->filename, std::string("me.wav"));
        CHECK_EQ(file->content_type, std::string("audio/wav"));
        CHECK_EQ(file->size, 100000u);
        CHECK(!file->in_memory());
        kept = file->file.path();
        CHECK_EQ(std::filesystem::file_size(kept), 100000u);
#if ASTRALA_WINDOWS   // the DACL, read back as permission bits (std::filesystem only sees the read-only attribute)
        const auto kept_mode = astrala::fs::get_mode(kept);
        CHECK(kept_mode.has_value() && (*kept_mode & 077) == 0);
#else
        CHECK((std::filesystem::status(kept).permissions() & std::filesystem::perms::others_read) == std::filesystem::perms::none);
#endif
    }
    CHECK(!std::filesystem::exists(kept));   // deleted with the form
    // in memory without a temp dir
    auto mem = form_of("multipart/form-data; boundary=zz", body);
    REQUIRE(mem.has_value());
    CHECK(mem->file("file")->in_memory());
    CHECK_EQ(mem->file("file")->data.size(), 100000u);
    FormOptions small;
    small.max_memory_file_bytes = 1000;
    CHECK(!form_of("multipart/form-data; boundary=zz", body, small).has_value());
    // custom sink
    struct Count final : FileSink {
        std::size_t n = 0;
        bool done = false;
        Status write(std::string_view d) override {
            n += d.size();
            return {};
        }
        Status finish() override {
            done = true;
            return {};
        }
    };
    FormOptions custom;
    custom.sink_factory = [](const PartInfo&) -> Result<std::shared_ptr<FileSink>> { return std::make_shared<Count>(); };
    auto cs = form_of("multipart/form-data; boundary=zz", body, custom);
    REQUIRE(cs.has_value());
    const auto* sink = dynamic_cast<const Count*>(cs->file("file")->sink.get());
    REQUIRE(sink != nullptr);
    CHECK_EQ(sink->n, 100000u);
    CHECK(sink->done);
    // control characters in a file name are refused
    const std::string evil = body_of("zz", {"Content-Disposition: form-data; name=\"f\"; filename=\"a\\\rb\"\r\n\r\nx"});
    auto e = form_of("multipart/form-data; boundary=zz", evil);
    REQUIRE(!e.has_value());
    CHECK_EQ(e.error().status, 400);
    // urlencoded and other types
    auto u = form_of("application/x-www-form-urlencoded", "a=1&b=x+y&c=%E2%82%AC&a=2");
    REQUIRE(u.has_value());
    CHECK_EQ(u->field("a").value_or(""), std::string_view("2"));
    CHECK_EQ(u->field("b").value_or(""), std::string_view("x y"));
    auto none = form_of("application/json", "{}");
    REQUIRE(none.has_value());
    CHECK(none->fields.empty());
    CHECK(!form_of("multipart/form-data", "x").has_value());
}

TEST(multipart_mutation_loop) {
    const std::string seed = body_of("Bnd", {
        "Content-Disposition: form-data; name=\"a\"\r\n\r\nvalue",
        "Content-Disposition: form-data; name=\"f\"; filename=\"x.bin\"\r\nContent-Type: application/octet-stream\r\n\r\n\r\n--Bn\r\n",
    });
    std::uint64_t s = 0xC0FFEE123456789ull;
    auto rnd = [&] {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    };
    constexpr int kIterations = 20000;
    int ok = 0;
    for (int i = 0; i < kIterations; ++i) {
        std::string m = seed;
        const int edits = 1 + static_cast<int>(rnd() % 5);
        for (int e = 0; e < edits && !m.empty(); ++e) {
            const auto pos = static_cast<std::size_t>(rnd() % m.size());
            switch (rnd() % 4) {
                case 0: m[pos] = static_cast<char>(rnd() & 0xff); break;
                case 1: m.insert(pos, 1, "\r\n-\";=B"[rnd() % 7]); break;
                case 2: m.erase(pos, 1 + rnd() % 3); break;
                default: m.insert(pos, m.substr(pos, rnd() % 12)); break;
            }
        }
        MultipartLimits lim;
        lim.max_field_bytes = 64;
        auto c = parse_split("Bnd", m, 1 + rnd() % 9, lim);
        if (c) ++ok;
        (void)multipart_boundary(std::format("multipart/form-data; boundary=\"{}\"", m.substr(0, rnd() % 80)));
    }
    std::fputs(std::format("    multipart mutation loop: {} iterations, {} parsed\n", kIterations, ok).c_str(), stderr);
}
