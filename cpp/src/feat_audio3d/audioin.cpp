// Python reference: astrala/audioin.py (sniff, normalize, clean_name, estimate_tokens, transcript_block, native,
// store_clip, get_clip, public, delete_clip, sweep, attach, turn_event), astrala/media.py (decode_audio with the
// round-6 cap: decoding never runs past the limit).
#include "audioin.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <mutex>
#include <system_error>

#include "astrala/app/provider.hpp"
#include "astrala/feat_localmodels/gguf.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "astrala/db/database.hpp"
#include "astrala/media/audio.hpp"
#include "astrala/media/sniff.hpp"

namespace astrala::feat_audio3d::audioin {

namespace {
Error err(std::string m, int status) { return Error{"audio", std::move(m), status}; }
const std::string kUnreadable = "Not an audio file this server can read (WAV, MP3, FLAC, OGG/Vorbis, M4A, AIFF, CAF).";
std::string too_long() { return std::format("The audio is longer than the limit of {:.0f} s.", kMaxSeconds); }
}   // namespace

std::optional<std::string> sniff(std::span<const std::uint8_t> data) {
    auto s = media::sniff_audio_in(data);
    if (!s) return std::nullopt;
    return std::string(*s);
}

Result<Normalized> normalize(const stdfs::path& work, std::span<const std::uint8_t> data, std::string_view fmt) {
    if (fmt == "webm")
        return std::unexpected(err("WebM/Opus cannot be decoded on this server (no ffmpeg). The browser converts recordings "
                                   "to WAV; convert this file to WAV, MP3, FLAC or M4A.", 415));
    if (std::find(std::begin(kFormats), std::end(kFormats), fmt) == std::end(kFormats)) return std::unexpected(err(kUnreadable, 415));
    // Round 6 (G1): the header is read first and a clip over the cap is refused before any sample is decoded.
    auto probe = probe_audio_child(work, data);
    if (!probe) {
        if (probe.error().code == "limit") return std::unexpected(err(too_long(), 413));
        if (probe.error().code == "unavailable") return std::unexpected(err(probe.error().message, 503));
        return std::unexpected(err("Could not decode this audio. Send WAV, MP3, FLAC or M4A.", 415));
    }
    if (probe->seconds > kMaxSeconds) return std::unexpected(err(too_long(), 413));
    auto wav = decode_wav_child(work, data, kRate);
    if (!wav) {
        if (wav.error().code == "limit") return std::unexpected(err(too_long(), 413));
        return std::unexpected(err("Could not decode this audio. Send WAV, MP3, FLAC or M4A.", 415));
    }
    auto pcm = media::read_wav(*wav, {.max_input_bytes = wav->size(), .max_seconds = kMaxSeconds + 1});
    if (!pcm) {
        if (pcm.error().code == "limit") return std::unexpected(err(too_long(), 413));
        return std::unexpected(err("Could not decode this audio. Send WAV, MP3, FLAC or M4A.", 415));
    }
    media::Pcm mono = media::to_mono(*pcm);
    if (mono.rate != kRate) return std::unexpected(err("Could not decode this audio. Send WAV, MP3, FLAC or M4A.", 415));
    const double seconds = static_cast<double>(mono.samples.size()) / kRate;
    if (seconds < kMinSeconds) return std::unexpected(err("The audio is empty.", 400));
    if (seconds > kMaxSeconds) return std::unexpected(err(too_long(), 413));
    auto out = media::write_wav(mono, media::WavFormat::pcm16);
    if (!out) return std::unexpected(err("Could not decode this audio. Send WAV, MP3, FLAC or M4A.", 415));
    return Normalized{std::move(*out), pround(seconds, 2)};
}

std::string clean_name(std::string_view name) {
    std::string kept;
    for (char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || c == '<' || c == '>' || c == '"' || c == '\'' || c == '&' || c == '\\' || c == '/') continue;
        kept.push_back(c);
    }
    std::string out = cut_chars(strip(kept), 80);
    return out.empty() ? std::string("audio") : out;
}

std::int64_t estimate_tokens(double seconds) {
    return static_cast<std::int64_t>(std::ceil(std::max(0.0, seconds) * kTokensPerSecond));
}

std::string transcript_block(std::string_view name, double seconds, std::string_view text) {
    std::string t = strip(text);
    if (t.empty()) t = "(no speech was recognised)";
    return std::format("<audio_transcript name=\"{}\" seconds=\"{:.1f}\">\n"
                       "[Speech-to-text transcript of an audio attachment. You did not hear the recording: tone, music and "
                       "other sounds are not in it, and words may be misheard.]\n{}\n</audio_transcript>",
                       clean_name(name), seconds, t);
}

Json public_clip(const Json& row) {
    return Json::object({{"id", row["id"]}, {"name", row["name"]}, {"format", row["fmt"]}, {"seconds", row["seconds"]},
                         {"bytes", row["bytes"]}, {"transcript", row["transcript"]}, {"transcript_error", row["stt_error"]},
                         {"url", Json(std::format("/api/audioin/clips/{}/audio", row["id"].str()))}});
}

Clips::Clips(app::Services& svc, Storage storage) : svc_(svc), storage_(std::move(storage)) {}

Result<Json> Clips::store(std::string_view user, std::span<const std::uint8_t> wav, std::string_view name,
                          std::string_view fmt, double seconds) {
    auto used = one_json(svc_, "SELECT COALESCE(SUM(bytes), 0) AS n FROM audioin_clips WHERE user_id=?", {db::Value(user)});
    if (!used) return std::unexpected(used.error());
    const std::int64_t n = used->value_or(Json::object())["n"].int_or(0);
    if (static_cast<std::uint64_t>(std::max<std::int64_t>(n, 0)) + wav.size() > kMaxAccountBytes)
        return std::unexpected(err("Your stored audio is over its limit. Delete chats with audio to make room.", 413));
    auto fid = save_file(storage_, user, wav, "wav");
    if (!fid) return std::unexpected(fid.error());
    const double t = now();
    (void)svc_.db().execute("INSERT INTO audioin_ledger (fid, owner, created) VALUES (?,?,?)",
                            {db::Value(*fid), db::Value(user), db::Value(t)});
    auto ins = svc_.db().execute(
        "INSERT INTO audioin_clips (id, user_id, name, fmt, seconds, bytes, created) VALUES (?,?,?,?,?,?,?)",
        {db::Value(*fid), db::Value(user), db::Value(clean_name(name)), db::Value(fmt), db::Value(seconds),
         db::Value(static_cast<long long>(wav.size())), db::Value(t)});
    if (!ins) return std::unexpected(ins.error());
    auto row = get(user, *fid);
    if (!row) return std::unexpected(err("The clip could not be stored.", 500));
    return *row;
}

std::optional<Json> Clips::get(std::string_view user, std::string_view cid) {
    if (!media_id_ok(cid)) return std::nullopt;
    auto r = one_json(svc_, "SELECT id, name, fmt, seconds, bytes, transcript, stt_model, stt_error, created FROM audioin_clips "
                            "WHERE id=? AND user_id=?", {db::Value(cid), db::Value(user)});
    if (!r || !*r) return std::nullopt;
    return **r;
}

bool Clips::remove(std::string_view user, std::string_view cid) {
    if (!media_id_ok(cid)) return false;
    auto hit = find_file(storage_, user, cid);
    if (hit) {
        std::error_code ec;
        stdfs::remove(hit->first, ec);
    }
    auto n = svc_.db().execute("DELETE FROM audioin_clips WHERE id=? AND user_id=?", {db::Value(cid), db::Value(user)});
    (void)svc_.db().execute("DELETE FROM audioin_ledger WHERE fid=? AND owner=?", {db::Value(cid), db::Value(user)});
    return (n && n->rowcount > 0) || hit.has_value();
}

std::int64_t Clips::sweep(std::optional<double> at, std::optional<std::string> user, double grace, double used_margin) {
    const double t = at.value_or(now());
    std::int64_t n = 0;
    auto rows = user ? query_json(svc_, "SELECT id, user_id FROM audioin_clips WHERE (created < ? OR (used IS NOT NULL AND used < ?)) "
                                        "AND user_id=?",
                                  {db::Value(t - grace), db::Value(t - used_margin), db::Value(*user)})
                     : query_json(svc_, "SELECT id, user_id FROM audioin_clips WHERE (created < ? OR (used IS NOT NULL AND used < ?))",
                                  {db::Value(t - grace), db::Value(t - used_margin)});
    if (rows) {
        for (const Json& r : *rows) {
            auto mentioned = svc_.db().one(
                "SELECT 1 AS x FROM sessions WHERE COALESCE(user_id, 'owner')=? AND instr(transcript, ?) > 0 LIMIT 1",
                {db::Value(r["user_id"].str()), db::Value(r["id"].str())});
            if (!mentioned || *mentioned) continue;   // a chat mentions it (or chats cannot be read): keep it
            n += remove(r["user_id"].str(), r["id"].str()) ? 1 : 0;
        }
    }
    auto orphans = query_json(svc_, "SELECT fid, owner FROM audioin_ledger l WHERE NOT EXISTS "
                                    "(SELECT 1 FROM audioin_clips c WHERE c.id=l.fid)", {});
    if (orphans) {
        for (const Json& r : *orphans) {
            if (auto hit = find_file(storage_, r["owner"].str(), r["fid"].str())) {
                std::error_code ec;
                if (stdfs::remove(hit->first, ec)) ++n;
            }
            (void)svc_.db().execute("DELETE FROM audioin_ledger WHERE fid=?", {db::Value(r["fid"].str())});
        }
    }
    return n;
}

bool gguf_has_audio(const stdfs::path& path) {
    std::error_code ec;
    const auto mtime = stdfs::last_write_time(path, ec);
    if (ec) return false;
    static std::mutex mu;
    static std::map<std::pair<std::string, stdfs::file_time_type>, bool> cache;   // _GGUF_CACHE
    const auto key = std::pair{path.string(), mtime};
    {
        std::lock_guard lock(mu);
        if (auto it = cache.find(key); it != cache.end()) return it->second;
    }
    feat_localmodels::GgufOptions o;
    o.want_prefixes = {"clip.has_audio_encoder"};
    auto meta = feat_localmodels::read_gguf_metadata(path, o);
    const bool found = meta && (*meta)["clip.has_audio_encoder"].truthy();
    std::lock_guard lock(mu);
    if (cache.size() > 256) cache.clear();
    cache[key] = found;
    return found;
}

bool Clips::native(std::string_view model_id) {
    const auto sep = model_id.find("::");
    if (model_id.empty() || sep == std::string_view::npos) return false;
    const std::string_view pid = model_id.substr(0, sep), name = model_id.substr(sep + 2);
    auto prov = svc_.models().provider(pid);
    if (!prov) return false;
    const std::string_view kind = prov->kind();
    if (kind == "llamacpp") {
        auto lm = svc_.find<feat_localmodels::LocalModels>();
        if (!lm) return false;
        if (lm->llamacpp) {
            const Json props = lm->llamacpp->props(name);
            if (const Json& mods = props["modalities"]; mods.is_object()) return mods["audio"].truthy();   // loaded
        }
        if (!lm->presets) return false;
        const auto kv = lm->presets->get(name);
        const std::string* mmproj = feat_localmodels::kv_find(kv, "mmproj");
        return mmproj != nullptr && !mmproj->empty() && gguf_has_audio(*mmproj);   // what the projector file says
    }
    if (kind != "lmstudio" && kind != "custom" && kind != "openai") return false;
    return prov->request_features(name).contains("audio");
}

void Clips::attach(Json& msg, const Json& m, std::string_view user, bool audio_ok, bool mark_used, Json& info) {
    if (!info.contains("audio")) info.set("audio", Json::array());
    Json* report = info.find_mutable("audio");
    Json paths = Json::array();
    std::vector<std::string> blocks;
    std::size_t taken = 0;
    for (const Json& ref : m["audio"].items()) {
        if (!ref.is_object()) continue;
        if (taken++ >= kMaxClipsPerMessage) break;
        const std::string cid = ref["id"].truthy() ? py_str(ref["id"]) : "";
        auto row = get(user, cid);
        auto hit = row ? find_file(storage_, user, cid) : std::nullopt;
        if (!row) {
            blocks.emplace_back("[An audio attachment that is no longer available.]");
            report->push_back(Json::object({{"id", Json(cid)}, {"via", Json("missing")}}));
        } else if (audio_ok && hit) {
            paths.push_back(Json(hit->first.string()));
            report->push_back(Json::object({{"id", Json(cid)}, {"via", Json("audio")}, {"seconds", (*row)["seconds"]},
                                            {"tokens", Json(static_cast<long long>(estimate_tokens((*row)["seconds"].double_or(0))))}}));
        } else if (!(*row)["transcript"].is_null()) {
            blocks.push_back(transcript_block((*row)["name"].str(), (*row)["seconds"].double_or(0), (*row)["transcript"].str()));
            report->push_back(Json::object({{"id", Json(cid)}, {"via", Json("transcript")}, {"seconds", (*row)["seconds"]},
                                            {"transcript", (*row)["transcript"]}}));
        } else {
            blocks.push_back(std::format("[An audio attachment \"{}\" ({:.0f} s) that this model cannot hear; no transcript is "
                                         "available because no speech-to-text model is set up.]",
                                         (*row)["name"].str(), (*row)["seconds"].double_or(0)));
            report->push_back(Json::object({{"id", Json(cid)}, {"via", Json("none")}, {"seconds", (*row)["seconds"]}}));
        }
    }
    if (mark_used)
        for (const Json& r : report->items())
            if (r["via"].str() != "missing")
                (void)svc_.db().execute("UPDATE audioin_clips SET used=? WHERE id=? AND user_id=?",
                                        {db::Value(now()), db::Value(r["id"].str()), db::Value(user)});
    if (paths.size() > 0) msg.set("audio", paths);
    if (!blocks.empty()) {
        const std::string text = msg["content"].is_string() ? msg["content"].str() : "";
        if (!text.empty()) blocks.push_back(text);
        std::string joined;
        for (const auto& b : blocks) joined += (joined.empty() ? "" : "\n\n") + b;
        msg.set("content", Json(joined));
    }
}

Json Clips::turn_event(const Json& info) const {
    const Json& clips = info["audio"];
    if (clips.size() == 0) return Json();
    long long tokens = 0;
    for (const Json& c : clips.items()) tokens += c["tokens"].int_or(0);
    return Json::object({{"type", Json("audio_input")}, {"clips", clips}, {"tokens", Json(tokens)}});
}

}   // namespace astrala::feat_audio3d::audioin
