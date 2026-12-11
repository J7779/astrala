// Hostile input for the parsers of feat_knowledge: safetensors headers, tokenizer.json, robots.txt, crawl URLs,
// model folders. Every case must end in a clean error (or a valid parse), never a crash, a hang or a huge allocation.
#include <cstring>
#include <filesystem>
#include <random>
#include <string>

#include "astrala/base/fs.hpp"
#include "astrala/feat_knowledge/bert.hpp"
#include "astrala/feat_knowledge/crawler.hpp"
#include "astrala/feat_knowledge/retrieval.hpp"
#include "astrala/feat_knowledge/text.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_knowledge;

namespace {

std::string le64(std::uint64_t v) {
    std::string s(8, '\0');
    for (int i = 0; i < 8; ++i) s[static_cast<std::size_t>(i)] = static_cast<char>((v >> (8 * i)) & 0xFF);
    return s;
}

std::string st_file(const std::string& header, std::size_t data_bytes) { return le64(header.size()) + header + std::string(data_bytes, '\x01'); }

// A valid two-tensor file: a F32 [2,2] (16 bytes) and b F16 [3] (6 bytes).
std::string good_header() {
    return R"({"__metadata__":{"format":"pt"},"a":{"dtype":"F32","shape":[2,2],"data_offsets":[0,16]},"b":{"dtype":"F16","shape":[3],"data_offsets":[16,22]}})";
}

}   // namespace

TEST(safetensors_accepts_a_valid_file) {
    auto st = SafeTensors::parse(st_file(good_header(), 22));
    REQUIRE(st.has_value());
    CHECK_EQ(st->tensors().size(), std::size_t{2});
    REQUIRE(st->find("a") != nullptr);
    auto f = st->to_f32(*st->find("b"));
    REQUIRE(f.has_value());
    CHECK_EQ(f->size(), std::size_t{3});
}

TEST(safetensors_refuses_hostile_headers) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"short file", std::string("\x10\0\0", 3)},
        {"huge header length", le64(~0ULL) + "{}"},
        {"header past the end", le64(1000) + "{}"},
        {"header above the cap", le64(kSafetensorsMaxHeader + 1) + std::string(64, ' ')},
        {"not json", st_file("{nope", 0)},
        {"not an object", st_file("[1,2]", 0)},
        {"overlap", st_file(R"({"a":{"dtype":"F32","shape":[2],"data_offsets":[0,8]},"b":{"dtype":"F32","shape":[2],"data_offsets":[4,12]}})", 12)},
        {"gap", st_file(R"({"a":{"dtype":"F32","shape":[1],"data_offsets":[0,4]},"b":{"dtype":"F32","shape":[1],"data_offsets":[8,12]}})", 12)},
        {"out of range", st_file(R"({"a":{"dtype":"F32","shape":[4],"data_offsets":[0,16]}})", 8)},
        {"trailing data", st_file(R"({"a":{"dtype":"F32","shape":[1],"data_offsets":[0,4]}})", 9)},
        {"begin after end", st_file(R"({"a":{"dtype":"F32","shape":[0],"data_offsets":[4,0]}})", 4)},
        {"wrong dtype", st_file(R"({"a":{"dtype":"F99","shape":[1],"data_offsets":[0,4]}})", 4)},
        {"dtype not a string", st_file(R"({"a":{"dtype":1,"shape":[1],"data_offsets":[0,4]}})", 4)},
        {"size mismatch", st_file(R"({"a":{"dtype":"F32","shape":[3],"data_offsets":[0,8]}})", 8)},
        {"negative dim", st_file(R"({"a":{"dtype":"F32","shape":[-1],"data_offsets":[0,4]}})", 4)},
        {"float dim", st_file(R"({"a":{"dtype":"F32","shape":[1.5],"data_offsets":[0,4]}})", 4)},
        {"overflowing shape", st_file(R"({"a":{"dtype":"F32","shape":[4294967296,4294967296,16],"data_offsets":[0,4]}})", 4)},
        {"rank too high", st_file(R"({"a":{"dtype":"U8","shape":[1,1,1,1,1,1,1,1,1],"data_offsets":[0,1]}})", 1)},
        {"duplicate key", st_file(R"({"a":{"dtype":"F32","shape":[1],"data_offsets":[0,4]},"a":{"dtype":"F32","shape":[1],"data_offsets":[4,8]}})", 8)},
        {"escaped duplicate key", st_file(R"({"a":{"dtype":"F32","shape":[1],"data_offsets":[0,4]},"a":{"dtype":"F32","shape":[1],"data_offsets":[4,8]}})", 8)},
        {"extra entry key", st_file(R"({"a":{"dtype":"F32","shape":[1],"data_offsets":[0,4],"x":1}})", 4)},
        {"missing offsets", st_file(R"({"a":{"dtype":"F32","shape":[1]}})", 4)},
        {"three offsets", st_file(R"({"a":{"dtype":"F32","shape":[1],"data_offsets":[0,4,8]}})", 4)},
        {"entry not an object", st_file(R"({"a":[1]})", 0)},
        {"invalid utf8 in header", st_file("{\"\xff\":{\"dtype\":\"F32\",\"shape\":[1],\"data_offsets\":[0,4]}}", 4)},
    };
    for (const auto& [name, bytes] : cases) {
        auto r = SafeTensors::parse(bytes);
        if (r) std::fprintf(stderr, "  accepted: %s\n", name.c_str());
        CHECK(!r.has_value());
    }
}

TEST(safetensors_mutation_loop) {
    const std::string base = st_file(good_header(), 22);
    std::mt19937_64 rng(0x5AFE7E5);
    std::size_t accepted = 0;
    for (int i = 0; i < 20000; ++i) {
        std::string m = base;
        const int edits = 1 + static_cast<int>(rng() % 4);
        for (int e = 0; e < edits; ++e) {
            const std::size_t pos = rng() % m.size();
            switch (rng() % 4) {
                case 0: m[pos] = static_cast<char>(rng() & 0xFF); break;
                case 1: m.erase(pos, 1 + rng() % 4); break;
                case 2: m.insert(pos, 1, static_cast<char>("{}[]\",:0123456789-eE."[rng() % 22])); break;
                default: m.resize(pos); break;
            }
            if (m.empty()) m = "x";
        }
        auto r = SafeTensors::parse(m);
        if (r) {
            ++accepted;
            for (const auto& t : r->tensors()) (void)r->to_f32(t);
        }
    }
    // Truncation at every offset
    for (std::size_t n = 0; n < base.size(); ++n) CHECK(!SafeTensors::parse(base.substr(0, n)).has_value());
    CHECK(accepted < 20000);
}

TEST(tokenizer_json_refuses_hostile_input) {
    const std::vector<std::string> cases = {
        "null", "[]", R"({"model":null})", R"({"model":{"type":"BPE","vocab":{}}})",
        R"({"model":{"type":"WordPiece","vocab":[1,2]}})",
        R"({"model":{"type":"WordPiece","vocab":{"a":-1}}})",
        R"({"model":{"type":"WordPiece","vocab":{"a":0},"unk_token":"[UNK]"},"normalizer":{"type":"Precompiled"}})",
        R"({"model":{"type":"WordPiece","vocab":{"a":0}},"pre_tokenizer":{"type":"Metaspace"}})",
        R"({"model":{"type":"WordPiece","vocab":{"a":0},"max_input_chars_per_word":-5}})",
        R"({"model":{"type":"WordPiece","vocab":{"a":0}},"post_processor":{"type":"RobertaProcessing"}})",
        R"({"model":{"type":"WordPiece","vocab":{"a":99999999999}}})",
        R"({"model":{"type":"WordPiece","vocab":{"a":0}},"added_tokens":[{"id":"x"}]})",
    };
    for (const auto& c : cases) {
        auto j = Json::parse(c);
        REQUIRE(j.has_value());
        auto t = WordPieceTokenizer::from_json(*j);
        if (t) {   // whatever is accepted must still encode without crashing
            (void)t->encode("hello world \xE4\xB8\xAD", 0);
        }
    }
    // a valid fixture tokenizer survives a mutation loop of its JSON text (parse or clean refusal)
    auto raw = fs::read_file(std::filesystem::path(ASTRALA_KB_FIXTURES) / "tok-uncased" / "tokenizer.json", 64u << 20);
    REQUIRE(raw.has_value());
    std::mt19937_64 rng(42);
    for (int i = 0; i < 300; ++i) {
        std::string m = *raw;
        for (int e = 0; e < 3; ++e) m[rng() % m.size()] = static_cast<char>("{}[]\",:0x-"[rng() % 10]);
        auto j = Json::parse(m);
        if (!j) continue;
        auto t = WordPieceTokenizer::from_json(*j);
        if (t) (void)t->encode("The quick brown fox, jumps! \xC3\xA9t\xC3\xA9", 16);
    }
}

TEST(bert_folder_refuses_bad_models) {
    namespace stdfs = std::filesystem;
    const stdfs::path dir = stdfs::path(ASTRALA_APP_SCRATCH) / "badmodel";
    std::error_code ec;
    stdfs::remove_all(dir, ec);
    stdfs::create_directories(dir);
    CHECK(!BertEmbedder::load(dir).has_value());   // nothing there
    stdfs::copy(stdfs::path(ASTRALA_KB_FIXTURES) / "model-mean", dir, stdfs::copy_options::recursive | stdfs::copy_options::overwrite_existing);
    REQUIRE(BertEmbedder::load(dir).has_value());
    auto write = [&](const char* name, const std::string& s) { REQUIRE(fs::write_file_atomic(dir / name, s, 0600).has_value()); };
    write("config.json", R"({"model_type":"roberta","hidden_size":32})");
    CHECK(!BertEmbedder::load(dir).has_value());
    stdfs::copy(stdfs::path(ASTRALA_KB_FIXTURES) / "model-mean" / "config.json", dir / "config.json", stdfs::copy_options::overwrite_existing);
    write("config.json", R"({"model_type":"bert","hidden_size":33,"num_attention_heads":4,"num_hidden_layers":2,"intermediate_size":64,"vocab_size":10})");
    CHECK(!BertEmbedder::load(dir).has_value());   // shapes no longer match the weights
    stdfs::copy(stdfs::path(ASTRALA_KB_FIXTURES) / "model-mean" / "config.json", dir / "config.json", stdfs::copy_options::overwrite_existing);
    write("model.safetensors", st_file(good_header(), 22));
    CHECK(!BertEmbedder::load(dir).has_value());   // valid file, wrong tensors
    stdfs::remove_all(dir, ec);
}

TEST(robots_and_crawl_urls) {
    RobotsTxt rp;
    rp.parse("User-agent: *\nDisallow: /private\nAllow: /private/ok\nCrawl-delay: 3\n\nUser-agent: AstralaBot\nDisallow: /nobot\n");
    CHECK(!rp.can_fetch("AstralaBot", "http://x/nobot/a"));
    CHECK(rp.can_fetch("AstralaBot", "http://x/private"));   // its own group applies, not *
    CHECK(!rp.can_fetch("Other", "http://x/private/a"));
    CHECK(rp.can_fetch("Other", "http://x/public"));
    CHECK(!rp.crawl_delay("AstralaBot").has_value());
    CHECK(rp.crawl_delay("Other").value_or(0) == 3.0);
    // urlsplit-based normalisation
    CHECK_EQ(normalize_url("HTTP://Example.COM:80/a?b=2&utm_x=1&a=1#frag").value_or(""), std::string("http://example.com/a?a=1&b=2"));
    CHECK(!normalize_url("http://user:pw@example.com/").has_value());
    CHECK(!normalize_url("http://127.0.0.1:18851\\@example.com/").has_value());
    CHECK(!normalize_url("ftp://example.com/").has_value());
    CHECK(!normalize_url("http://[::1/").has_value());
    CHECK(!normalize_url("http://example.com:99999/").has_value());
    CHECK(same_site("https://www.example.com/", "https://docs.example.com/x"));
    CHECK(!same_site("https://example.com/", "https://example.com.evil.net/"));
    // a mutation loop over robots.txt and URLs: no crash, no hang
    std::mt19937_64 rng(7);
    const std::string seed = "User-agent: *\nDisallow: /a%2Fb\nAllow: /\nCrawl-delay: 10\nRequest-rate: 1/5\n";
    for (int i = 0; i < 3000; ++i) {
        std::string m = seed;
        for (int e = 0; e < 4; ++e) m[rng() % m.size()] = static_cast<char>(rng() & 0xFF);
        RobotsTxt r;
        r.parse(m);
        (void)r.can_fetch("AstralaBot", "http://h/a/b?c#d");
        (void)r.crawl_delay("AstralaBot");
        std::string u = "http://user@[::1]:80/p?q=1#f";
        for (int e = 0; e < 3; ++e) u[rng() % u.size()] = static_cast<char>(rng() & 0xFF);
        (void)normalize_url(u);
        (void)site_of(u);
    }
    auto o = CrawlOptions::from_json(Json::parse(R"({"depth":"9","max_pages":0,"delay":0,"max_bytes":1,"same_site":false})").value(), true);
    REQUIRE(o.has_value());
    CHECK_EQ(o->depth, std::int64_t{5});
    CHECK_EQ(o->max_pages, std::int64_t{1});
    CHECK(o->delay == 0.5);
    CHECK_EQ(o->max_bytes, std::int64_t{10000});
    CHECK(o->same_site);
    CHECK(!CrawlOptions::from_json(Json::parse(R"({"depth":"two"})").value(), false).has_value());
}
