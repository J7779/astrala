// The sd-cli child: one process per job in its own process group, under a sandbox profile (no network; writes only in
// the job's own folder), recorded for the next start (G10) and watched by the guardian so it dies with the server,
// stopped (SIGTERM to the group, 5 s, then every descendant killed) on cancel and at the job's time limit (G4).
// Outputs are accepted only from the job folder (directory opened once, files opened relative to it without
// following links, the folder's device+inode re-checked) and probed before anything stores them.
// Python reference: astrala/imagegen.py (sdcpp_binary, SdCppEngine.run, _child_env, _stop, _watch_memory),
// astrala/videogen.py (SdCppVideoEngine.run, avi_read, avi_to_webm_wav, webm_from_vp8), astrala/media.py (supervise).
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/services.hpp"
#include "astrala/base/result.hpp"
#include "astrala/proc/sandbox.hpp"

namespace astrala::feat_imagegen {

inline constexpr std::string_view kSdcppRepo = "https://github.com/leejet/stable-diffusion.cpp";
inline constexpr std::string_view kSdcppRelease = "master-1206-baf0da0";
inline constexpr std::string_view kSdcppAsset = "sd-master-baf0da0-bin-Darwin-macOS-26.7.2-arm64.zip";
inline constexpr std::string_view kSdcppSha256 = "04093bda28eec97511b173a573e39575f2c26f68b326cb54318acf8a5a204e2f";
inline constexpr std::size_t kMaxOutputFile = 256u * 1024 * 1024;   // one image / clip read back from the job folder
inline constexpr std::size_t kMaxOutputFiles = 16;
inline constexpr std::chrono::milliseconds kStopGrace{5000};         // imagegen._stop: SIGTERM, 5 s, SIGKILL
// Working memory of an image/video job on top of its weights (activations, VAE decode), for the 1 GiB reserve check.
inline constexpr std::uint64_t kEngineWorkMemory = std::uint64_t{2} << 30;

// The sd-cli command: platform::engine_command("sd-cli") = {astrala-engine, "sd-cli"} (ASTRALA_ENGINES_DIR, the user
// engines folder, the app bundle, the repository build). Never PATH.
[[nodiscard]] std::optional<std::vector<std::string>> sdcpp_command(const app::Paths& paths);
// The Seatbelt profile of one job: default allow, no network, file writes only below `work` (and /dev/null, ttys).
[[nodiscard]] std::string sdcpp_sandbox_profile(const std::filesystem::path& work);
// The sandbox of one job for `argv` (the full command): sdcpp_sandbox_profile() on macOS; on Linux (bubblewrap) the
// engine and every existing absolute path named in argv read-only, `work` writable, no network.
[[nodiscard]] proc::SandboxPolicy sdcpp_sandbox_policy(const std::filesystem::path& work, const std::vector<std::string>& argv);

// A private job folder <data>/runtime/sdcpp/<prefix><token> (0700) with its device and inode.
struct WorkDir {
    std::filesystem::path path;
#if ASTRALA_WINDOWS
    std::uint64_t dev = 0;   // volume serial number
    std::uint64_t ino = 0;   // file index
#else
    dev_t dev = 0;
    ino_t ino = 0;
#endif
    WorkDir() = default;
    WorkDir(const WorkDir&) = delete;
    WorkDir& operator=(const WorkDir&) = delete;
    WorkDir(WorkDir&& o) noexcept;
    WorkDir& operator=(WorkDir&&) = delete;
    ~WorkDir();   // removes the folder and its profile
};
[[nodiscard]] Result<WorkDir> make_work_dir(const std::filesystem::path& data, std::string_view prefix);
// Writes a file the job's child reads (reference picture, first frame): created here, 0600, never through a link.
[[nodiscard]] Status write_work_file(const WorkDir& work, std::string_view name, std::string_view bytes);
// Regular files of the job folder whose names start with `prefix` and end with `suffix`, sorted by name, read
// relative to the folder (no links followed), at most kMaxOutputFiles of kMaxOutputFile bytes each. "escape" if the
// folder is no longer the one created.
[[nodiscard]] Result<std::vector<std::pair<std::string, std::string>>> collect_outputs(const WorkDir& work, std::string_view prefix,
                                                                                    std::string_view suffix);

struct EngineRun {
    std::vector<std::string> argv;               // the sd-cli command (argv[0] absolute) + arguments
    double limit_seconds = 0;                    // 0 = none
    std::function<void(std::string_view)> on_line;   // every cleaned, non-empty line
    std::function<void(pid_t)> on_start;
    std::filesystem::path guardian_exe;          // empty: the server binary when this is astrala-server, else none
};
struct EngineOutcome {
    int returncode = 0;                          // exit code or -signal
    bool cancelled = false, timed_out = false;
    bool out_of_memory = false;                  // stopped: the Mac stayed under the 1 GiB reserve (proc/memguard.hpp)
    std::vector<std::string> tail;               // the last 40 lines
    std::uint64_t peak_rss = 0;
};
// Runs the child to the end (or until `stop` / the limit). Errors: spawn failures ("io", "not_found").
[[nodiscard]] Result<EngineOutcome> run_engine(app::Services& svc, const WorkDir& work, const EngineRun& run, std::stop_token stop);

// videogen.avi_read: video frames (##dc/##db), PCM chunks (##wb) and the audio format (WAVEFORMATEX).
struct AviParts {
    std::vector<std::string> frames, pcm;
    std::optional<std::string> wfx;
};
[[nodiscard]] Result<AviParts> avi_read(std::string_view data);
// videogen.webm_from_vp8: a minimal WebM, one VP8 track, every frame a key frame.
[[nodiscard]] std::string webm_from_vp8(const std::vector<std::string>& frames, std::uint32_t w, std::uint32_t h, std::int64_t fps);
// videogen.avi_to_webm_wav: (WebM of VP8 key frames, WAV of the sound track or nullopt). Frames are decoded and
// re-encoded as WebP through the media library; "unsupported" when this system's ImageIO cannot write WebP.
[[nodiscard]] Result<std::pair<std::string, std::optional<std::string>>> avi_to_webm_wav(std::string_view data, std::int64_t fps);

}   // namespace astrala::feat_imagegen
