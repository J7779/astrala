// The image and video services: per-account job queues (one worker each, one heavy generation at a time across all
// generators through feat_providers::heavy), quotas, the storage cap, the galleries and the admin job view.
// Python reference: astrala/imagegen.py (Job, ImageGen), astrala/videogen.py (Job, VideoGen),
// astrala/features/imagegen.py (generate, _admin_job, _source_image), astrala/features/videogen.py (_first_frame).
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

#include "astrala/app/principal.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_audio3d/audio3d.hpp"
#include "common.hpp"
#include "requests.hpp"

namespace astrala::feat_imagegen {

inline constexpr std::size_t kImageMaxPending = 3;    // imagegen.MAX_PENDING_PER_USER
inline constexpr std::size_t kVideoMaxPending = 1;    // videogen.MAX_PENDING_PER_USER
inline constexpr double kJobKeep = 3600;              // JOB_KEEP

// Seams for tests: the engine binary and the guardian executable (empty = the defaults).
struct EngineHooks {
    std::function<std::optional<stdfs::path>()> binary;
    stdfs::path guardian_exe;
    std::function<void()> before_local;               // ImageGen.before_local (tests)
};

struct ImageJob {
    std::string id, user, model;
    ImageRequest req;
    std::string status = "queued", phase = "queued";
    std::int64_t step = 0, steps = 0, index = 0;
    std::optional<std::string> error, error_detail;
    Json images = Json::array();
    double created = 0;
    std::optional<double> started, finished, limit;
    std::string preview;                              // the running job's preview file (empty: none)
    std::uint64_t peak_rss = 0;
    std::atomic<pid_t> pid{0};   // read without the lock by status checks
    std::optional<app::Principal> principal;          // X4: who is charged (a personal key's caller on /v1)
    std::stop_source cancel;
};

struct VideoJob {
    std::string id, user, model;
    VideoRequest req;
    Json settings;                                    // VideoRequest.resolved(model)
    std::string status = "queued", phase = "queued";
    std::int64_t step = 0, steps = 0;
    std::optional<std::string> error, error_detail;
    Json video;                                       // null until done
    double created = 0;
    std::optional<double> started, finished, limit, sampling_since, first_step_at, sec_per_step;
    std::vector<std::pair<std::string, double>> marks;
    std::uint64_t peak_rss = 0;
    std::atomic<pid_t> pid{0};   // read without the lock by status checks
    std::optional<app::Principal> principal;
    std::stop_source cancel;
};

// Unloads the chat models and speech engines before a heavy generation (ImageGen.free_memory).
void free_memory(app::Services& svc) noexcept;
// server._v1_record through feat_audio3d::UsageRecorder when provided, else the `replies` row it writes first.
void record_usage(app::Services& svc, const app::Principal& p, std::string_view model, const Json& stats) noexcept;
// The library scan (empty on failure / without feat_localmodels).
[[nodiscard]] Json library_items(app::Services& svc);
// {"kind","id","user","status","phase","age","running_for","limit","error","error_detail"}
[[nodiscard]] Json admin_job(std::string_view kind, std::string_view id, std::string_view user, std::string_view status,
                             std::string_view phase, double created, std::optional<double> started,
                             std::optional<double> limit, const std::optional<std::string>& error,
                             const std::optional<std::string>& error_detail);

class ImageGen final : public feat_audio3d::ImageMaker, public std::enable_shared_from_this<ImageGen> {
public:
    ImageGen(app::Services& svc, EngineHooks hooks = {});
    ~ImageGen() override;
    ImageGen(const ImageGen&) = delete;
    ImageGen& operator=(const ImageGen&) = delete;

    [[nodiscard]] Json local();
    [[nodiscard]] Json models();                                   // without server paths
    [[nodiscard]] Json remote();                                   // the configured OpenAI-compatible image endpoint
    [[nodiscard]] std::optional<Json> pick(std::string_view wanted = {});
    [[nodiscard]] bool engine_available() const;
    [[nodiscard]] std::optional<stdfs::path> binary() const;

    [[nodiscard]] Result<std::shared_ptr<ImageJob>> submit(std::string_view user, ImageRequest req,
                                                           std::optional<app::Principal> principal = std::nullopt);
    [[nodiscard]] std::shared_ptr<ImageJob> get(std::string_view user, std::string_view jid);
    [[nodiscard]] bool cancel(std::string_view user, std::string_view jid);
    [[nodiscard]] Json public_job(const ImageJob& j);              // with "position"
    [[nodiscard]] Json jobs_of(std::string_view user);
    [[nodiscard]] bool busy();
    [[nodiscard]] std::int64_t queued();
    // Waits until the job ends, `stop` is requested or `timeout` passes ("timeout").
    [[nodiscard]] Status wait(const std::shared_ptr<ImageJob>& job, double timeout, std::stop_token stop = {});
    // features.imagegen.generate: submit + wait; the job's images (with "_user") or the HTTP error of the route.
    [[nodiscard]] Result<Json> generate(std::string_view user, ImageRequest req, std::optional<app::Principal> principal,
                                        double timeout = 1800, std::stop_token stop = {});
    // Preview bytes of the caller's running job (PNG), or nullopt.
    [[nodiscard]] std::optional<std::string> preview(std::string_view user, std::string_view jid);

    [[nodiscard]] Json list_images(std::string_view user, std::int64_t offset, std::int64_t limit);
    [[nodiscard]] std::optional<Json> image_row(std::string_view user, std::string_view iid) override;
    [[nodiscard]] bool delete_image(std::string_view user, std::string_view iid);
    std::int64_t purge(double days);

    [[nodiscard]] Json admin_list();
    [[nodiscard]] Status admin_cancel(std::string_view jid);
    void shutdown();

    // feat_audio3d::ImageMaker
    [[nodiscard]] bool available() override;
    [[nodiscard]] Result<Json> generate(const app::Principal& principal, std::string_view prompt, std::string_view image_model,
                                        std::int64_t seed, std::stop_token stop) override;
    [[nodiscard]] Result<Json> generate_request(const app::Principal& principal, const Json& request, std::stop_token stop) override;

private:
    void work(std::stop_token st);
    void run(const std::shared_ptr<ImageJob>& job);
    [[nodiscard]] Result<std::vector<std::string>> run_engine_job(const std::shared_ptr<ImageJob>& job, const Json& model);
    void finish_images(const std::shared_ptr<ImageJob>& job, const std::vector<std::string>& datas, const Json& settings);
    [[nodiscard]] Result<std::vector<std::string>> run_remote_job(const std::shared_ptr<ImageJob>& job, const Json& model);
    [[nodiscard]] Result<Json> store_image(const std::shared_ptr<ImageJob>& job, const std::string& data, std::int64_t i);
    void finish(ImageJob& j, std::string status, std::optional<std::string> error = std::nullopt);   // under mu_
    void prune();                                                                                     // under mu_
    [[nodiscard]] std::int64_t position(const ImageJob& j) const;                                     // under mu_

    app::Services& svc_;
    EngineHooks hooks_;
    std::mutex mu_;
    std::condition_variable_any cv_;
    std::map<std::string, std::shared_ptr<ImageJob>, std::less<>> jobs_;
    std::deque<std::shared_ptr<ImageJob>> queue_;
    std::shared_ptr<ImageJob> current_;
    bool stopping_ = false;
    std::jthread worker_;
};

class VideoGen final {
public:
    VideoGen(app::Services& svc, EngineHooks hooks = {});
    ~VideoGen();
    VideoGen(const VideoGen&) = delete;
    VideoGen& operator=(const VideoGen&) = delete;

    [[nodiscard]] Json local();
    [[nodiscard]] Json models();
    [[nodiscard]] std::optional<Json> pick(std::string_view wanted = {});
    [[nodiscard]] bool engine_available() const;

    [[nodiscard]] Result<std::shared_ptr<VideoJob>> submit(std::string_view user, VideoRequest req);
    [[nodiscard]] std::shared_ptr<VideoJob> get(std::string_view user, std::string_view jid);
    [[nodiscard]] bool cancel(std::string_view user, std::string_view jid);
    [[nodiscard]] Json public_job(const VideoJob& j);
    [[nodiscard]] Json list_jobs(std::string_view user);
    [[nodiscard]] Status wait(const std::shared_ptr<VideoJob>& job, double timeout);

    [[nodiscard]] Json list_videos(std::string_view user, std::int64_t offset, std::int64_t limit);
    [[nodiscard]] std::optional<Json> video_row(std::string_view user, std::string_view vid);
    [[nodiscard]] bool delete_video(std::string_view user, std::string_view vid);
    std::int64_t purge(double days);

    [[nodiscard]] Json admin_list();
    [[nodiscard]] Status admin_cancel(std::string_view jid);
    void shutdown();

private:
    void work(std::stop_token st);
    void run(const std::shared_ptr<VideoJob>& job);
    [[nodiscard]] Result<std::pair<std::string, std::optional<std::string>>> run_engine_job(const std::shared_ptr<VideoJob>& job,
                                                                                          const Json& model);
    [[nodiscard]] Result<Json> store_video(const std::shared_ptr<VideoJob>& job, const std::string& webm,
                                           const std::optional<std::string>& wav);
    void finish(VideoJob& j, std::string status, std::optional<std::string> error = std::nullopt);
    void prune();
    [[nodiscard]] std::int64_t position(const VideoJob& j) const;
    [[nodiscard]] Json public_locked(const VideoJob& j) const;

    app::Services& svc_;
    EngineHooks hooks_;
    std::mutex mu_;
    std::condition_variable_any cv_;
    std::map<std::string, std::shared_ptr<VideoJob>, std::less<>> jobs_;
    std::deque<std::shared_ptr<VideoJob>> queue_;
    bool stopping_ = false;
    std::jthread worker_;
};

[[nodiscard]] Json public_image(const Json& row);
[[nodiscard]] Json public_video(const Json& row);

}   // namespace astrala::feat_imagegen
