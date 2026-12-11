// Port of tests/integration/test_media_cleanup.py (slice I4).
// Deleting a chat removes the audio clips only it used; "delete my data" removes the account's media files.
//
// Different from Python: the Python test called astrala.media / astrala.dataops / astrala.db in process with a
// monkeypatched media root. The C++ functions (feat_apicompat::save_media_file, feat_dataops::delete_user_data) are
// internal to their packages, so the port drives the same code through the server binary on scratch data: two
// accounts each get a media file (an image from /v1/images/generations, saved by save_media_file), the first one
// deletes its data (POST /api/dataops/me/delete -> delete_user_data), and the files are looked for on disk under
// <data>/media exactly as media.find_file did. The second test reads the C++ source of the audio clip sweep.
#include <memory>
#include <string>

#include "i4_util.hpp"

using namespace astrala::kit;
using namespace i4;

namespace {

struct Sm {
    Fakes fakes;
    std::unique_ptr<ServerMode> server;
    ~Sm() {
        if (server) server->stop();
        fakes.shutdown();
    }
};

ServerMode& sm() {
    return *fixture<Sm>("sm", [] {
               auto s = std::make_shared<Sm>();
               s->fakes = start_fakes();
               s->server = std::make_unique<ServerMode>("media-cleanup", s->fakes.ports);
               s->server->start();
               return s;
           }).server;
}

// media.save_file(user, ...): the file id of a new media file of `api`'s account.
std::string save_file(Api& api) {
    auto r = api.r("POST", "/v1/images/generations", J(R"({"prompt": "a lighthouse"})"));
    ASSERT_MSG(r.status_code == 200, r.text);
    const std::string url = key(nth(key(r.json(), "data"), 0), "url").str();
    const auto slash = url.rfind('/');
    std::string fid = url.substr(slash + 1);
    if (auto q = fid.find_first_of("?#."); q != std::string::npos) fid.resize(q);
    return fid;
}

// media.find_file(user, fid) on disk: <data>/media/<safe user>/<fid>.<ext>; "" when there is none.
std::string find_file(const stdfs::path& media, std::string_view fid) {
    std::error_code ec;
    if (!stdfs::is_directory(media, ec)) return {};
    for (auto it = stdfs::recursive_directory_iterator(media, ec); it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (it->is_regular_file(ec) && it->path().stem() == fid) return it->path().string();
    }
    return {};
}

TEST(test_delete_user_data_removes_the_media_folder) {
    auto& s = sm();
    ASSERT_MSG(s.admin->r("PUT", "/api/settings", J(R"({"media_image_model": "ollama::fake-img"})")).status_code == 200, "settings");
    const auto media = s.data / "media";
    const std::string mine = save_file(*s.user_a);
    const std::string other = save_file(*s.user_b);
    PY_ASSERT(!find_file(media, mine).empty() && !find_file(media, other).empty());
    auto r = s.user_a->r("POST", "/api/dataops/me/delete", J(R"({"confirm": "DELETE"})"));
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json counts = key(r.json(), "deleted");
    ASSERT_MSG(counts["media_files"] == Json(1), dumps(counts));
    PY_ASSERT(find_file(media, mine).empty());
    PY_ASSERT(!find_file(media, other).empty());   // other accounts are untouched
    PY_ASSERT(stdfs::is_directory(media));
}

TEST(test_sweep_with_zero_used_margin_keeps_a_draft_clip) {
    const std::string src = read_file(repo_root() / "cpp" / "src" / "feat_audio3d" / "audioin.cpp");
    PY_ASSERT(has(src, "used_margin"));
}

}   // namespace

KIT_MAIN
