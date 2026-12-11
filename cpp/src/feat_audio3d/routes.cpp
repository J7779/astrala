// Routes of astrala/features/audiogen.py and audioin.py (3-D and text-to-speech were removed 2026-12-10): paths, status codes, texts and headers as Python.
// Every route that names an item, voice, clip, job or model looks it up with the caller's account id, so another
// account's id answers 404 exactly like an unknown one.
#include "routes.hpp"

#include <algorithm>
#include <format>
#include <mutex>

#include "astrala/app/context.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/db/database.hpp"
#include "astrala/media/audio.hpp"
#include "astrala/media/sniff.hpp"

namespace astrala::feat_audio3d {

namespace {

using app::Context;
using app::HandlerResult;
using app::JsonReply;

app::HttpError herr(int status, std::string_view msg) { return app::http_error(status, std::string(msg)); }
HandlerResult ok_json(Json body) { return JsonReply{std::move(body), 200, {}}; }
HandlerResult ok_true() { return ok_json(Json::object({{"ok", Json(true)}})); }
HandlerResult fail_of(const Error& e) { return std::unexpected(http_of(e)); }

std::mutex g_mu;
std::weak_ptr<State> g_state;

stdfs::path work_dir(app::Services& svc) { return stdfs::path(svc.paths().runtime) / "audio3d"; }

std::expected<std::pair<std::int64_t, std::int64_t>, app::HttpError> paging(Context& ctx) {
    auto o = ctx.query_int("offset");
    if (!o) return std::unexpected(o.error());
    auto l = ctx.query_int("limit");
    if (!l) return std::unexpected(l.error());
    return std::pair{std::max<std::int64_t>(0, o->value_or(0)), std::min<std::int64_t>(std::max<std::int64_t>(1, l->value_or(24)), 100)};
}

std::vector<std::pair<std::string, std::string>> audio_headers(std::string_view filename, bool download) {
    return {{"X-Content-Type-Options", "nosniff"},
            {"Cache-Control", "private, max-age=3600"},
            {"Content-Security-Policy", "default-src 'none'; sandbox"},
            {"Content-Disposition", std::format("{}; filename=\"{}\"", download ? "attachment" : "inline", filename)}};
}

std::string first8(std::string_view s) { return std::string(s.substr(0, std::min<std::size_t>(8, s.size()))); }

// FM._record_stt: speech-to-text is charged by audio length, 25 tokens per second (X7).
void record_stt(app::Services& svc, const app::Principal& p, const Json& r) {
    const double dur = r["duration"].double_or(0);
    record_usage(svc, p, r["model"].is_string() ? r["model"].str() : "",
                 Json::object({{"elapsed", Json(dur)},
                               {"prompt_tokens", Json(static_cast<long long>(audioin::estimate_tokens(dur)))}}));
}

}   // namespace

// ------------------------------------------------------------------------------------------------ state
State::State(app::Services& svc) {
    Storage st{stdfs::path(svc.paths().data)};
    auto over = svc.find<EngineOverrides>();
    setups = std::make_shared<Setups>(svc);
    audio = std::make_unique<audiogen::AudioGen>(svc, st, over && over->audio ? over->audio : audiogen::default_engine(svc),
                                                 setups);
    clips = std::make_shared<audioin::Clips>(svc, st);
}

Result<std::string> State::speak(const app::Principal& principal, std::string_view model_id, std::string_view text,
                                 std::string_view voice, double timeout) {
    return audio->speak(principal, model_id, text, voice, timeout);
}

Json State::admin_list() const {
    Json out = audio->admin_list();
    return out;
}

Status State::admin_cancel(std::string_view kind, std::string_view job_id) {
    if (kind == "audio") return audio->admin_cancel(job_id);
    return fail("not_found", "No such job", 404);
}

Result<std::shared_ptr<State>> state(app::Services& svc) {
    std::lock_guard lock(g_mu);
    if (auto s = svc.find<State>()) return s;
    auto s = std::make_shared<State>(svc);
    if (auto r = svc.provide<State>(s); !r) return std::unexpected(r.error());
    (void)svc.provide<SpeechService>(s);
    (void)svc.provide<GenerationJobs>(s);
    (void)svc.provide<AudioInput>(std::static_pointer_cast<AudioInput>(s->clips));
    g_state = s;
    return s;
}

// ------------------------------------------------------------------------------------------------ audiogen
Status install_audiogen(app::Routes& routes, app::Services& svc0) {
    auto st = state(svc0);
    if (!st) return std::unexpected(st.error());
    std::shared_ptr<State> S = *st;
    auto& A = *S->audio;

    if (auto r = routes.get("/api/audiogen/status", [S, &A](Context& ctx) -> HandlerResult {
            auto& svc = ctx.services();
            const app::Principal& p = ctx.me();
            const Json models = A.models();
            Json pub = Json::array();
            for (const Json& m : models.items()) {
                Json x = A.public_model(m);
                if (!p.is_admin()) {
                    x.erase("setup");
                    x.erase("revision");
                }
                pub.push_back(std::move(x));
            }
            const Json busy = gpu_status_public();
            Json b = Json::object();
            for (std::string_view k : {"busy", "kind", "seconds", "waiting"}) b.set(k, busy[k]);
            const Json settings = settings_of(svc);
            Json limits = Json::object({{"caption", Json(static_cast<long long>(audiogen::kMaxCaption))},
                                        {"lyrics", Json(static_cast<long long>(audiogen::kMaxLyrics))},
                                        {"daily_seconds", Json(setting_number(settings, "audiogen_daily_seconds", 0))},
                                        {"used_today", Json(pround(A.used_today(p.id), 1))}});
            return ok_json(Json::object({{"models", pub}, {"recognised", audiogen::recognised(6)}, {"busy", b},
                                         {"queued", Json(static_cast<unsigned long long>(A.queued()))}, {"limits", limits},
                                         {"lyric_tags", audiogen::lyric_tags()}, {"speech", Json(false)},
                                         {"m4a", Json(true)}, {"can_setup", Json(p.is_admin())}}));
        }); !r) return r;

    if (auto r = routes.post("/api/audiogen/jobs", [&A](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            if (auto pr = prepare_run(ctx); !pr) return std::unexpected(pr.error());
            auto req = audiogen::AudioRequest::parse(*body, A.models());
            if (!req) return fail_of(req.error());
            auto job = A.submit(ctx.me().id, std::move(*req), ctx.me());
            if (!job) return fail_of(job.error());
            return ok_json(A.job_json(**job));
        }); !r) return r;

    if (auto r = routes.get("/api/audiogen/jobs", [&A](Context& ctx) -> HandlerResult { return ok_json(A.jobs_json(ctx.me().id)); }); !r)
        return r;

    if (auto r = routes.get("/api/audiogen/jobs/{jid}", [&A](Context& ctx) -> HandlerResult {
            auto j = A.get(ctx.me().id, ctx.path_param("jid"));
            if (!j) return std::unexpected(herr(404, "No such job"));
            return ok_json(A.job_json(*j));
        }); !r) return r;

    if (auto r = routes.post("/api/audiogen/jobs/{jid}/cancel", [&A](Context& ctx) -> HandlerResult {
            if (!A.cancel(ctx.me().id, ctx.path_param("jid"))) return std::unexpected(herr(404, "No such running job"));
            return ok_true();
        }); !r) return r;

    if (auto r = routes.get("/api/audiogen/items", [&A](Context& ctx) -> HandlerResult {
            auto pg = paging(ctx);
            if (!pg) return std::unexpected(pg.error());
            auto out = A.list_items(ctx.me().id, pg->first, pg->second, ctx.query("kind").value_or(""));
            if (!out) return fail_of(out.error());
            return ok_json(std::move(*out));
        }); !r) return r;

    if (auto r = routes.get("/api/audiogen/items/{iid}", [&A](Context& ctx) -> HandlerResult {
            auto row = A.item(ctx.me().id, ctx.path_param("iid"));
            if (!row) return std::unexpected(herr(404, "No such item"));
            return ok_json(audiogen::public_item(*row));
        }); !r) return r;

    if (auto r = routes.get("/api/audiogen/items/{iid}/audio", [&A](Context& ctx) -> HandlerResult {
            auto dl = ctx.query_int("download");
            if (!dl) return std::unexpected(dl.error());
            const std::string fmt(ctx.query("fmt").value_or("wav"));
            if (fmt != "wav" && fmt != "m4a") return std::unexpected(herr(400, "fmt must be wav or m4a"));
            const std::string_view iid = ctx.path_param("iid");
            auto path = A.item_file(ctx.me().id, iid, fmt);
            if (!path) return std::unexpected(herr(404, "No such file"));
            return file_reply(*path, fmt == "wav" ? "audio/wav" : "audio/mp4",
                              audio_headers(std::format("astrala-{}.{}", first8(iid), fmt), dl->value_or(0) != 0));
        }); !r) return r;

    if (auto r = routes.del("/api/audiogen/items/{iid}", [&A](Context& ctx) -> HandlerResult {
            if (!A.delete_item(ctx.me().id, ctx.path_param("iid"))) return std::unexpected(herr(404, "No such item"));
            return ok_true();
        }); !r) return r;

    // Text-to-speech and voice cloning were removed with MLX: old clients get 410 and the reason, never a voice.
    const auto gone = [](Context&) -> HandlerResult { return std::unexpected(herr(410, std::string(audiogen::kSpeechRemoved))); };
    for (const char* path : {"/api/audiogen/voices", "/api/audiogen/voices/{vid}", "/api/audiogen/voices/{vid}/audio"}) {
        if (auto r = routes.get(path, gone); !r) return r;
        if (auto r = routes.post(path, gone); !r) return r;
        if (auto r = routes.patch(path, gone); !r) return r;
        if (auto r = routes.del(path, gone); !r) return r;
    }

    // Pinned download of the model and its companion repos through the local-models downloader (setup.hpp); 503 when
    // that package is not in the build.
    if (auto r = routes.post("/api/audiogen/setup", [&A](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json& m = (*body)["model"];
            auto out = A.start_setup(m.truthy() ? py_str(m) : "");
            if (!out) return fail_of(out.error());
            return ok_json(Json::object({{"ok", Json(true)}, {"setup", *out}}));
        }); !r) return r;
    return {};
}

// ------------------------------------------------------------------------------------------------ audioin
Status install_audioin(app::Routes& routes, app::Services& svc0) {
    auto st = state(svc0);
    if (!st) return std::unexpected(st.error());
    std::shared_ptr<audioin::Clips> C = (*st)->clips;
    auto last_sweep = std::make_shared<std::pair<std::mutex, std::map<std::string, double, std::less<>>>>();

    if (auto r = routes.get("/api/audioin/status", [C](Context& ctx) -> HandlerResult {
            auto& svc = ctx.services();
            auto eng = svc.find<MediaEngine>();
            const bool stt = eng && eng->stt_available();
            Json hears;
            if (auto model = ctx.query("model"); model && !model->empty()) hears = Json(C->native(*model));
            Json formats = Json::array();
            for (std::string_view f : audioin::kFormats) formats.push_back(Json(f));
            return ok_json(Json::object({{"stt", Json(stt)}, {"native", hears},
                                         {"max_seconds", Json(static_cast<long long>(audioin::kMaxSeconds))},
                                         {"max_mb", Json(static_cast<long long>(audioin::kMaxUploadMb))},
                                         {"recorder_seconds", Json(static_cast<long long>(audioin::kRecorderSeconds))},
                                         {"formats", formats},
                                         {"per_message", Json(static_cast<long long>(audioin::kMaxClipsPerMessage))}}));
        }); !r) return r;

    if (auto r = routes.post("/api/audioin/clips", [C, last_sweep](Context& ctx) -> HandlerResult {
            auto& svc = ctx.services();
            const app::Principal& p = ctx.me();
            if (auto pr = prepare_run(ctx); !pr) return std::unexpected(pr.error());
            const std::string user = p.id.empty() ? std::string("owner") : p.id;
            const std::string name(ctx.query("name").value_or("audio"));
            auto raw = ctx.bytes(audioin::kMaxUploadMb * 1024 * 1024);
            if (!raw) return std::unexpected(raw.error());
            const std::span<const std::uint8_t> b(reinterpret_cast<const std::uint8_t*>(raw->data()), raw->size());   // byte view
            auto fmt = audioin::sniff(b);
            if (!fmt)
                return std::unexpected(herr(415, "Not an audio file this server can read (WAV, MP3, FLAC, OGG/Vorbis, M4A, AIFF, CAF)."));
            auto norm = audioin::normalize(work_dir(svc), b, *fmt);
            if (!norm) return fail_of(norm.error());
            auto row = C->store(user, norm->wav, name, *fmt, norm->seconds);
            if (!row) return fail_of(row.error());
            const std::string cid = (*row)["id"].str();
            if (auto eng = svc.find<MediaEngine>()) {
                if (auto res = eng->transcribe(norm->wav, "clip.wav", {}); res) {
                    (void)svc.db().execute("UPDATE audioin_clips SET transcript=?, stt_model=? WHERE id=? AND user_id=?",
                                           {db::Value(strip((*res)["text"].is_string() ? (*res)["text"].str() : "")),
                                            (*res)["model"].is_string() ? db::Value((*res)["model"].str()) : db::Value(),
                                            db::Value(cid), db::Value(user)});
                    record_stt(svc, p, *res);
                } else {
                    (void)svc.db().execute("UPDATE audioin_clips SET stt_error=? WHERE id=? AND user_id=?",
                                           {db::Value(cut_chars(res.error().message, 300)), db::Value(cid), db::Value(user)});
                }
            } else {
                (void)svc.db().execute("UPDATE audioin_clips SET stt_error=? WHERE id=? AND user_id=?",
                                       {db::Value("Speech-to-text is not set up."), db::Value(cid), db::Value(user)});
            }
            bool sweep = false;
            {
                std::lock_guard lock(last_sweep->first);
                double& last = last_sweep->second[user];
                if (now() - last > audioin::kUserSweepEvery) {
                    last = now();
                    sweep = true;
                }
            }
            if (sweep) (void)C->sweep(std::nullopt, user);
            auto fresh = C->get(user, cid);
            return ok_json(audioin::public_clip(fresh ? *fresh : *row));
        }, {.max_body = audioin::kMaxUploadMb * 1024 * 1024}); !r) return r;

    if (auto r = routes.get("/api/audioin/clips/{cid}", [C](Context& ctx) -> HandlerResult {
            auto row = C->get(ctx.me().id, ctx.path_param("cid"));
            if (!row) return std::unexpected(herr(404, "No such audio clip"));
            return ok_json(audioin::public_clip(*row));
        }); !r) return r;

    if (auto r = routes.get("/api/audioin/clips/{cid}/audio", [C](Context& ctx) -> HandlerResult {
            const std::string user = ctx.me().id;
            const std::string_view cid = ctx.path_param("cid");
            auto row = C->get(user, cid);
            auto hit = row ? find_file(C->storage(), user, cid) : std::nullopt;
            if (!hit) return std::unexpected(herr(404, "No such audio clip"));
            return file_reply(hit->first, "audio/wav",
                              {{"X-Content-Type-Options", "nosniff"}, {"Cache-Control", "private, max-age=86400"},
                               {"Content-Disposition", "inline; filename=\"audio.wav\""},
                               {"Content-Security-Policy", "default-src 'none'; sandbox"}});
        }); !r) return r;

    if (auto r = routes.del("/api/audioin/clips/{cid}", [C](Context& ctx) -> HandlerResult {
            if (!C->remove(ctx.me().id, ctx.path_param("cid"))) return std::unexpected(herr(404, "No such audio clip"));
            return ok_true();
        }); !r) return r;
    return {};
}

}   // namespace astrala::feat_audio3d
