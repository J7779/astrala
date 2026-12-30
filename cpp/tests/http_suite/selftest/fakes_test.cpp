// The kit's fakes against their Python originals' behaviour: fake_openai_server.py, mock_oidc.py,
// appupdate_fake_feed.py, engines_fake_index.py, fake_mcp_stdio.py (captured transcript), fake_audiogen_engine.py,
// fake_sd_video.py (the 3-D engine fake was dropped with 3-D generation).
#include <sstream>

#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/ed25519.hpp"
#include "astrala/crypto/signature.hpp"
#include "astrala/crypto/update_feed.hpp"
#include "kit/fake_feeds.hpp"
#include "kit/kit.hpp"
#include "kit/mock_oidc.hpp"
#include "kit/test_crypto.hpp"

using namespace astrala::kit;
namespace crypto = astrala::crypto;

namespace {
std::array<std::uint8_t, 32> hex32(std::string_view h) {
    auto b = crypto::codec::hex_decode(h);
    std::array<std::uint8_t, 32> out{};
    for (std::size_t i = 0; i < 32 && b && i < b->size(); ++i) out[i] = std::to_integer<std::uint8_t>((*b)[i]);
    return out;
}
std::string hex(const auto& arr) {
    return crypto::codec::hex_encode(std::as_bytes(std::span(arr.data(), arr.size())));
}
std::string b64url_decode(std::string_view s) {
    auto b = crypto::codec::base64url_decode(s);
    return b ? std::string(reinterpret_cast<const char*>(b->data()), b->size()) : std::string();
}
}   // namespace

// ------------------------------------------------------------------------------------------------- signing
TEST(ed25519_signs_rfc8032_test_vectors) {
    // RFC 8032 §7.1 TEST 1 (empty message) and TEST 2 (one byte 0x72).
    auto k1 = Ed25519Key::from_seed(hex32("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60"));
    CHECK_EQ(hex(k1.public_key()), std::string("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"));
    CHECK_EQ(hex(k1.sign("")), std::string("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"));
    auto k2 = Ed25519Key::from_seed(hex32("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb"));
    CHECK_EQ(hex(k2.public_key()), std::string("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c"));
    CHECK_EQ(hex(k2.sign("\x72")), std::string("92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"));
}

TEST(ed25519_random_keys_verify_with_the_product_verifier) {
    for (int i = 0; i < 8; ++i) {
        auto k = Ed25519Key::generate();
        const std::string msg = std::format("message {}", i);
        auto sig = k.sign(msg);
        auto pub = std::as_bytes(std::span(k.public_key()));
        CHECK(crypto::ed25519_verify(pub, crypto::as_bytes(msg), std::as_bytes(std::span(sig))));
        sig[5] ^= 1;
        CHECK(!crypto::ed25519_verify(pub, crypto::as_bytes(msg), std::as_bytes(std::span(sig))));
    }
}

// -------------------------------------------------------------------------------------------------- update feed
TEST(fake_feed_publishes_a_feed_the_product_accepts) {
    FakeFeed feed;
    const Json f = feed.publish({.version = "99.2.0", .critical = true});
    CHECK(f["downloads"][platform_key()]["sha256"].str().starts_with("abab"));
    auto r = http_get(feed.base() + "/feed.json");
    REQUIRE(r.status_code == 200);
    auto ok = crypto::verify_update_feed(r.text, feed.pub());
    CHECK(ok.has_value());
    // a feed signed by another key is refused by the product
    FakeFeed other;
    CHECK(!crypto::verify_update_feed(r.text, other.pub()).has_value());
    CHECK_EQ(feed.feed_requests().size(), std::size_t{1});
    CHECK_EQ(http_get(feed.base() + "/redirect-private").location(), std::string("http://10.0.0.1/feed.json"));
    CHECK_EQ(http_get(feed.base() + "/big").text.size(), std::size_t{300002});
    CHECK_EQ(http_get(feed.base() + "/status/503").status_code, 503);
    const auto env = feed.env();
    CHECK_EQ(env[0].second, feed.base() + "/feed.json");
}

// ---------------------------------------------------------------------------------------------------- mock OIDC
TEST(mock_oidc_code_flow_with_pkce_and_a_verifiable_rs256_token) {
    MockOIDC m;
    m.start();
    Http c(m.issuer());
    auto disc = c.get("/.well-known/openid-configuration").json();
    CHECK_EQ(disc["issuer"].str(), m.issuer());
    CHECK_EQ(c.get("/common/v2.0/.well-known/openid-configuration").json()["issuer"].str(), m.issuer() + "/{tenantid}/v2.0");
    const std::string verifier = "a-verifier-of-enough-length-1234567890";
    const std::string challenge = b64url(sha256_raw(verifier));
    auto bad = c.get("/authorize", {.params = {{"client_id", "x"}}});
    CHECK_EQ(bad.status_code, 400);
    auto a = c.get("/authorize", {.params = {{"client_id", m.client_id}, {"response_type", "code"},
                                             {"redirect_uri", "http://127.0.0.1:1/cb"}, {"code_challenge", challenge},
                                             {"code_challenge_method", "S256"}, {"state", "st"}, {"nonce", "n-1"}}});
    REQUIRE(a.status_code == 302);
    const std::string loc = a.location();
    const auto cpos = loc.find("code=");
    REQUIRE(cpos != std::string::npos);
    const std::string code = url_unquote(loc.substr(cpos + 5, loc.find('&', cpos) - cpos - 5));
    CHECK(loc.find("state=st") != std::string::npos);
    auto wrong = c.post("/token", {.data = {{"grant_type", "authorization_code"}, {"code", code}, {"client_id", m.client_id},
                                            {"client_secret", "nope"}, {"redirect_uri", "http://127.0.0.1:1/cb"}, {"code_verifier", verifier}}});
    CHECK_EQ(wrong.status_code, 401);
    auto t = c.post("/token", {.data = {{"grant_type", "authorization_code"}, {"code", code}, {"client_id", m.client_id},
                                        {"client_secret", m.client_secret}, {"redirect_uri", "http://127.0.0.1:1/cb"}, {"code_verifier", verifier}}});
    REQUIRE(t.status_code == 200);
    const std::string idt = t.json()["id_token"].str();
    const auto d1 = idt.find('.'), d2 = idt.rfind('.');
    const Json claims = J(b64url_decode(idt.substr(d1 + 1, d2 - d1 - 1)));
    CHECK_EQ(claims["nonce"].str(), std::string("n-1"));
    CHECK_EQ(claims["aud"].str(), m.client_id);
    CHECK_EQ(claims["email"].str(), std::string("alice@example.com"));
    const Json jwk = c.get("/jwks").json()["keys"][0];
    const std::string n = b64url_decode(jwk["n"].str()), e = b64url_decode(jwk["e"].str());
    auto pk = crypto::PublicKey::rsa_from_components(crypto::as_bytes(n), crypto::as_bytes(e));
    REQUIRE(pk.has_value());
    CHECK(pk->verify_rsa_pkcs1_sha256(crypto::as_bytes(idt.substr(0, d2)), crypto::as_bytes(b64url_decode(idt.substr(d2 + 1)))).has_value());
    // codes are single use; userinfo needs the access token
    auto again = c.post("/token", {.data = {{"grant_type", "authorization_code"}, {"code", code}, {"client_id", m.client_id},
                                            {"client_secret", m.client_secret}, {"redirect_uri", "http://127.0.0.1:1/cb"}, {"code_verifier", verifier}}});
    CHECK_EQ(again.status_code, 400);
    CHECK_EQ(c.get("/userinfo").status_code, 401);
    CHECK_EQ(c.get("/userinfo", {.headers = {{"Authorization", "Bearer " + t.json()["access_token"].str()}}}).json()["sub"].str(),
             std::string("mock-subject-1"));
    // knobs: a wrong signature no longer verifies; alg none has no signature
    m.set_knob("wrong_signature", true);
    const std::string bad_tok = m.id_token(Json("n"));
    const auto b2 = bad_tok.rfind('.');
    CHECK(!pk->verify_rsa_pkcs1_sha256(crypto::as_bytes(bad_tok.substr(0, b2)), crypto::as_bytes(b64url_decode(bad_tok.substr(b2 + 1)))).has_value());
    m.set_knob("alg", "none");
    CHECK(m.id_token(Json("n")).ends_with("."));
    m.reset();
    CHECK(m.knob("alg") == Json("RS256"));
    CHECK_EQ(m.jwks_fetches(), 0);
    m.stop();
}

// The archive checks read the archives with /usr/bin/unzip (always there on macOS). Elsewhere a missing unzip skips
// the test with the reason (the Linux build image does not install it).
namespace {
void require_unzip() {
#if !ASTRALA_MACOS
    if (!path_exists("/usr/bin/unzip")) skip("/usr/bin/unzip is not installed");
#endif
}
}   // namespace

// --------------------------------------------------------------------------------------------- package index
TEST(fake_index_serves_wheels_and_llama_archives_real_tools_can_read) {
    FakeIndex idx;
    Http c(idx.base());
    auto pj = c.get("/pypi/DDGS/json").json();
    CHECK(has_keys(pj["releases"], {"1.0.0", "2.0.0", "3.0.0"}));
    CHECK_EQ(c.get("/pypi/nope/json").status_code, 404);
    auto simple = c.get("/simple/ddgs/");
    CHECK(simple.text.find("ddgs-3.0.0-py3-none-any.whl#sha256=") != std::string::npos);
    auto gh = c.get("/gh/repos/ggml-org/llama.cpp/releases").json();
    CHECK_EQ(gh[0]["tag_name"].str(), std::string("b7001"));
    CHECK_EQ(c.get("/gh/repos/a/b/releases").json()[0]["tag_name"].str(), std::string("v1.2.3"));
    const auto dir = tmp_path();
    require_unzip();
    write_file(dir / "w.whl", c.get("/files/ddgs-3.0.0-py3-none-any.whl").text);
    auto unzip = run_command({"/usr/bin/unzip", "-p", (dir / "w.whl").string(), "ddgs/__init__.py"}, {});
    CHECK_EQ(unzip.returncode, 0);
    CHECK(unzip.output.find("raise ImportError('this test version is broken')") != std::string::npos);
    auto rec = run_command({"/usr/bin/unzip", "-p", (dir / "w.whl").string(), "ddgs-3.0.0.dist-info/RECORD"}, {});
    CHECK(rec.output.find("ddgs/__init__.py,sha256=") != std::string::npos);
    write_file(dir / "l.tgz", c.get(gh[0]["assets"][0]["browser_download_url"].str()).text);
    auto tar = run_command({"/usr/bin/tar", "-xzf", (dir / "l.tgz").string(), "-C", dir.string()}, {});
    CHECK_EQ(tar.returncode, 0);
    auto ver = run_command({(dir / "llama-b7001/llama-server").string()}, {});
    CHECK_EQ(ver.output, std::string("version: 7001 (fake0000)\nbuilt with test for Darwin arm64\n"));
}

// ------------------------------------------------------------------------------------------- fake OpenAI server
TEST(fake_openai_backends_behave_like_the_python_module) {
    fake::reset();
    auto ol = fake::start("ollama", 0);
    auto cu = fake::start("custom", 0);
    auto lm = fake::start("lmstudio", 0);
    Http o(ol->base()), cc(cu->base()), l(lm->base());
    CHECK_EQ(o.get("/api/tags").json()["models"].size(), std::size_t{3});
    const auto n0 = fake::bodies_size();
    auto chat = o.post("/api/chat", {.json = J(R"({"model": "fake-native", "think": true, "options": {"num_ctx": 4096},
                                                   "messages": [{"role": "system", "content": "SYS"}, {"role": "user", "content": "hi"}]})")});
    auto lines = ndjson_lines(chat.text);
    REQUIRE(lines.size() == 9);   // 3 thinking + 5 words + done
    CHECK_EQ(lines[0]["message"]["thinking"].str(), std::string("Native "));
    CHECK(lines.back()["done"] == Json(true));
    auto mine = fake::bodies_since(n0);
    REQUIRE(mine.size() == 1);
    CHECK_EQ(mine[0]["_system"].str(), std::string("SYS"));
    CHECK_EQ(mine[0]["options"]["num_ctx"].int_or(0), 4096);
    CHECK(!mine[0].contains("messages"));
    CHECK_EQ(o.get("/api/ps").json()["models"][0]["context_length"].int_or(0), 4096);
    CHECK_EQ(o.post("/api/chat", {.json = J(R"({"model": "fake-tags", "think": true, "messages": []})")}).status_code, 400);
    // strict custom server: key and standard fields only
    CHECK_EQ(cc.get("/v1/models").status_code, 401);
    cc.headers().set("Authorization", "Bearer test-key");
    auto strict = cc.post("/v1/chat/completions", {.json = J(R"({"model": "fake-native", "messages": [], "seed": 1, "think": 1})")});
    CHECK_EQ(strict.status_code, 400);
    CHECK_EQ(strict.json()["error"]["message"].str(), std::string("unknown fields: ['seed', 'think']"));
    auto sse = cc.post("/v1/chat/completions", {.json = J(R"({"model": "fake-native", "messages": [{"role": "user", "content": "x"}],
                                                            "tools": [{"type": "function", "function": {"name": "look"}}]})")});
    auto evs = sse_events(sse.text);
    REQUIRE(!evs.empty());
    CHECK_EQ(evs.back()["choices"][0]["finish_reason"].str(), std::string("tool_calls"));
    // fake-tags splits its text in 7-character chunks
    auto tags = l.post("/v1/chat/completions", {.json = J(R"({"model": "fake-tags", "messages": [{"role": "user", "content": "x"}]})")});
    std::string text;
    for (const auto& e : sse_events(tags.text)) text += e["choices"][0]["delta"]["content"].str();
    CHECK_EQ(text, std::string("<think>Tag style reasoning here.</think>Hello from fake-tags on lmstudio."));
    // LM Studio unload API switch
    CHECK_EQ(l.post("/api/v1/models/unload", {.json = obj({{"instance_id", "fake-tags"}})}).status_code, 200);
    fake::set_has_unload_api(false);
    CHECK_EQ(l.post("/api/v1/models/unload", {.json = obj({{"instance_id", "fake-tags"}})}).status_code, 404);
    // media stubs
    auto speech = o.post("/v1/audio/speech", {.json = obj({{"response_format", "wav"}})});
    CHECK(speech.text.starts_with("RIFF"));
    CHECK_EQ(speech.text.size(), std::size_t{44 + 6400});
    auto tr = o.post("/v1/audio/transcriptions", {.data = {{"model", "w"}, {"response_format", "text"}}, .files = {{"file", "a.wav", "abc"}}});
    CHECK(tr.text.starts_with("fake transcript ("));
    fake::reset();
}

// ---------------------------------------------------------------------------------------- MCP stdio transcript
TEST(fake_mcp_stdio_answers_as_the_python_server_did) {
    const std::string requests = read_file(kit_fixture("mcp_stdio_requests.jsonl"));
    const auto expected = ndjson_lines(read_file(kit_fixture("mcp_stdio_responses.jsonl")));
    auto r = run_command({tool_path("fake-mcp-stdio")}, {}, {}, requests, std::chrono::seconds(20));
    CHECK_EQ(r.returncode, 0);
    std::vector<Json> got;
    std::istringstream in(r.output);
    std::string line;
    while (std::getline(in, line))
        if (line.starts_with("{")) got.push_back(J(line));
    CHECK_EQ(got.size(), expected.size());
    for (const auto& want : expected) {
        if (want["id"] == Json(7)) continue;   // deliberate difference: pydantic's validation text
        bool found = false;
        for (const auto& g : got)
            if (g["id"] == want["id"]) {
                found = true;
                CHECK_EQ(g, want);
            }
        CHECK(found);
    }
    auto crash = run_command({tool_path("fake-mcp-stdio")}, {},
                             {}, R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"crash","arguments":{}}})" "\n");
    CHECK_EQ(crash.returncode, 3);
    const auto dir = tmp_path();
    write_file(dir / "desc.txt", "  New description.\n");
    auto desc = run_command({tool_path("fake-mcp-stdio")}, {{"FAKE_MCP_DESC_FILE", (dir / "desc.txt").string()}}, {},
                            R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})" "\n");
    CHECK(desc.output.find("\"description\":\"New description.\"") != std::string::npos);
}

// ------------------------------------------------------------------------------------------------ engine fakes
TEST(fake_audiogen_engine_protocol) {
    const auto dir = tmp_path();
    auto r = run_command({tool_path("fake-audiogen-engine"), "ignored-worker.py"}, {}, {},
                         python_json_dumps(obj({{"kind", "speech"}, {"text", "hello there, this is speech"}, {"out", (dir / "o.wav").string()}})));
    CHECK_EQ(r.returncode, 0);
    CHECK(r.output.find(R"({"event": "phase", "phase": "loading"})") != std::string::npos);
    CHECK(r.output.find(R"({"event": "progress", "done": 3, "total": 3})") != std::string::npos);
    const std::string wav = read_file(dir / "o.wav");
    CHECK(wav.starts_with("RIFF"));
    CHECK_EQ(wav.size(), std::size_t{44 + 2 * 46285});   // 27 chars / 14 = 1.93 s at 24 kHz
    auto boom = run_command({tool_path("fake-audiogen-engine")}, {}, {},
                            python_json_dumps(obj({{"kind", "music"}, {"caption", "explode"}, {"out", (dir / "x.wav").string()}})));
    CHECK_EQ(boom.returncode, 1);
    CHECK(boom.output.find("the fake engine exploded") != std::string::npos);
}

TEST(fake_sd_video_writes_a_webm) {
    const auto dir = tmp_path();
    std::vector<std::string> base{tool_path("fake-sd-video"), "-M", "vid_gen", "--diffusion-model", "d", "--vae", "v", "--t5xxl", "t",
                                  "--steps", "3", "--video-frames", "9", "-o", (dir / "out.webm").string()};
    auto ok = base;
    ok.insert(ok.end(), {"-p", "a cat"});
    auto r = run_command(ok, {{"FAKE_VIDEO_DELAY", "0.01"}});
    CHECK_EQ(r.returncode, 0);
    CHECK(r.output.find("3/3") != std::string::npos);
    const std::string v = read_file(dir / "out.webm");
    CHECK(v.starts_with("\x1a\x45\xdf\xa3"));
    CHECK(v.find("V_VP8") != std::string::npos);
    CHECK(path_exists(dir / "pid"));
    auto bad = base;
    bad.insert(bad.end(), {"-p", "please fail"});
    CHECK_EQ(run_command(bad, {{"FAKE_VIDEO_DELAY", "0.01"}}).returncode, 3);
    CHECK_EQ(run_command({tool_path("fake-sd-video"), "-M", "img_gen"}, {}).returncode, 2);
}

TEST(archives_round_trip_through_system_tools) {
    require_unzip();
    const auto dir = tmp_path();
    write_file(dir / "a.zip", make_zip({{"x/y.txt", std::string(5000, 'q')}}));
    auto z = run_command({"/usr/bin/unzip", "-t", (dir / "a.zip").string()}, {});
    CHECK_EQ(z.returncode, 0);
}

TEST(fake_sd_cli_writes_pngs_with_its_command_line) {
    const auto dir = tmp_path();
    std::vector<std::string> argv{tool_path("fake-sd-cli"), "--diffusion-model", "m.gguf", "-W", "512", "-H", "256", "-b", "2",
                                  "--steps", "2", "-p", "a cat", "-o", (dir / "img-%d.png").string()};
    auto r = run_command(argv, {});
    CHECK_EQ(r.returncode, 0);
    CHECK(r.output.find("sampling started: method=euler, steps=2") != std::string::npos);
    const std::string p = read_file(dir / "img-1.png");
    CHECK(p.starts_with("\x89PNG"));
    CHECK(p.find(std::string("sdargs\0[\"--diffusion-model\", \"m.gguf\"", 32)) != std::string::npos);
    CHECK(path_exists(dir / "pid"));
    argv[12] = "please fail";
    CHECK_EQ(run_command(argv, {}).returncode, 3);
    argv[12] = "x";
    CHECK(run_command(argv, {{"SECRET_FOR_TEST", "1"}}).output.find("leaked env") != std::string::npos);
}

TEST(run_command_split_keeps_stdout_and_stderr_apart) {
#if ASTRALA_WINDOWS
    skip("needs /bin/sh");
#endif
    auto r = run_command_split({"/bin/sh", "-c", "echo out; echo err >&2; echo \"[$ASTRALA_KIT_STDERR]\"; exit 4"}, {});
    CHECK_EQ(r.returncode, 4);
    CHECK_EQ(r.out, std::string("out\n[]\n"));
    CHECK_EQ(r.err, std::string("err\n"));
}

TEST(fake_loaded_is_a_plain_read) {
    fake::reset();
    fake::set_loaded("ollama", "m", obj({{"num_ctx", 4096}, {"keep_alive", 0}, {"t", 0.0}}));
    CHECK(fake::loaded("ollama").contains("m"));
    CHECK(fake::loaded("ollama").contains("m"));   // reading twice does not expire it (Python LOADED is a dict)
    fake::reset();
}

TEST(kit_is_offline_by_default) {
    if (real_models_allowed()) skip("the lead enabled real models for this run");
    CHECK(!lfm_files().has_value());
    Server s(make_data("offline-check", {.lfm = false}));
    bool offline = false, home = false;
    for (const auto& [k, v] : s.full_env()) {
        if (k == "ASTRALA_TEST_OFFLINE" && v == "1") offline = true;
        if (k == "HOME" && v.find(".test-data") != std::string::npos) home = true;
    }
    CHECK(offline);
    CHECK(home);
}
