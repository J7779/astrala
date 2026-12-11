// WP-19: hostile input for the parsers (pmset / sysctl / memory_pressure output, settings bodies,
// Ollama manifests, LM Studio folders): fixed-seed mutation loops, run under ASan/UBSan in
// the sanitizer build. Nothing may crash, hang or throw; results keep their shapes.
#include <random>

#include "astrala/feat_modelsx/logic.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_modelsx;

namespace {

constexpr int kRounds = 3000;

std::string mutate(std::string s, std::mt19937_64& rng) {
    static constexpr std::string_view kBits[] = {"%", "%|", ":", "\n", "\xff", "\xc3", "-of-", "99999999999999999999", "{", "[", "\"", "\\",
                                                 "Battery Power", "AC Power", "free percentage:", "\0", "e309", "-1", "1e400"};
    const int n = static_cast<int>(rng() % 6) + 1;
    for (int i = 0; i < n; ++i) {
        const std::size_t at = s.empty() ? 0 : rng() % (s.size() + 1);
        switch (rng() % 4) {
            case 0: s.insert(at, kBits[rng() % std::size(kBits)]); break;
            case 1: if (at < s.size()) s.erase(at, rng() % 8); break;
            case 2: if (at < s.size()) s[at] = static_cast<char>(rng() % 256); break;
            default: s.insert(at, std::string(rng() % 64, static_cast<char>('0' + rng() % 10))); break;
        }
    }
    return s;
}

}   // namespace

TEST(fuzz_text_parsers) {
    std::mt19937_64 rng(0x19'5EED);
    const std::string seeds[] = {"Now drawing from 'Battery Power'\n -InternalBattery-0 (id=1)\t87%; discharging; 4:01 remaining",
                                 "System-wide memory free percentage: 23%", "2\n",
                                 "Fetching 9 files:  33%|###       | 3/9", "[INFO] Saving 100%|##########| 1/1"};
    for (int i = 0; i < kRounds; ++i) {
        const std::string s = mutate(seeds[static_cast<std::size_t>(i) % std::size(seeds)], rng);
        const Json p = parse_pmset(s);
        CHECK(p.contains("on_battery"));
        (void)parse_pressure_sysctl(s);
        (void)parse_memory_pressure(s);
        (void)rough_tokens(s);
        (void)gguf_parts(s);
        (void)import_section_name(Json::object({{"source", "ollama"}, {"name", s}}));
    }
}

TEST(fuzz_json_bodies) {
    std::mt19937_64 rng(0x19'B0D1);
    const std::string seeds[] = {
        R"({"fit_mode":"refuse","ram_fraction":0.5,"preload":[{"model":"mlx::a","time":"07:00","days":[1,2]}],"routing":{"small_max_tokens":5}})",
        R"({"repo":"org/model","bits":4,"group_size":64,"target":"folder","name":"x"})",
        R"({"fallback":["mlx::a","ollama::b"],"helper_model":"llamacpp::q","battery_max_gb":"12"})"};
    int parsed = 0;
    for (int i = 0; i < kRounds; ++i) {
        const std::string s = mutate(seeds[static_cast<std::size_t>(i) % std::size(seeds)], rng);
        auto j = Json::parse(s);
        if (!j) continue;
        ++parsed;
        auto c = clean_settings(*j, default_settings());
        if (c) CHECK(c->is_object());
        (void)fallback_order("mlx::a", *j, {"mlx::a"});
        RouteInput ri;
        ri.rules = *j;
        ri.tokens = static_cast<std::int64_t>(rng() % 100000);
        ri.vision_ok = [](std::string_view) { return true; };
        (void)route(ri);
        std::map<std::string, std::string> fired;
        (void)due_preloads((*j)["preload"], LocalTime{2026, 12, 9, 7, 0, 2}, fired);
        (void)disk_report(j->is_array() ? *j : Json::array(), {}, 0, 30);
    }
    CHECK(parsed > 0);
}

TEST(fuzz_external_model_folders) {
    // Ollama manifests and LM Studio folders written with hostile contents: the scan never follows them outside.
    std::mt19937_64 rng(0x19'0F0F);
    const auto home = wp19::scratch("fuzz-home");
    const auto man = home / ".ollama" / "models" / "manifests" / "registry.ollama.ai" / "library" / "m";
    (void)fs::create_directories(man, 0755);
    (void)fs::create_directories(home / ".ollama" / "models" / "blobs", 0755);
    (void)fs::create_directories(home / ".lmstudio" / "models" / "pub" / "repo", 0755);
    (void)fs::write_file_atomic(home / ".lmstudio" / "models" / "pub" / "repo" / "m.gguf", "GGUF\x03", 0644);
    const std::string seed =
        R"({"layers":[{"mediaType":"application/vnd.ollama.image.model","digest":"sha256:abc","size":5},{"mediaType":"application/vnd.ollama.image.projector","digest":"sha256:../../../etc/passwd"}]})";
    for (int i = 0; i < 300; ++i) {
        (void)fs::write_file_atomic(man / "latest", mutate(seed, rng), 0644);
        const ExternalRoots r = external_roots(home, std::nullopt);
        const Json o = scan_ollama(r.ollama);
        for (const auto& it : o.items()) CHECK(it["path"].str().starts_with((home / ".ollama").string()));
        (void)scan_lmstudio(r.lmstudio);
    }
}
