// server.py: /api/preset, /api/presets, /api/hub/search|repo|download|downloads|local.
#include "routes.hpp"

#include <format>

#include "astrala/app/context.hpp"
#include "astrala/app/errors.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_localmodels/modelsafety.hpp"

namespace astrala::feat_localmodels {

namespace {

using app::Context;
using app::HandlerResult;

HandlerResult ok(Json body) { return app::Reply(app::JsonReply{std::move(body), 200, {}}); }

// re.match(r"^[\w.\-]+/[\w.\-]+$", s): \w is Unicode in Python, so any non-ASCII byte counts as a word byte.
bool repo_id_ok(std::string_view s) {
    const auto slash = s.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 == s.size()) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (i == slash) continue;
        const bool word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                          c == '-' || c >= 0x80;
        if (!word) return false;
    }
    return true;
}

// re.match(r"^[A-Za-z0-9_.\-]+$", k) (a trailing newline also matches in Python).
bool value_key_ok(std::string_view k) {
    if (k.ends_with('\n')) k.remove_suffix(1);
    if (k.empty()) return false;
    for (char c : k) {
        const bool okc = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        if (!okc) return false;
    }
    return true;
}

Json string_list(const std::vector<std::string>& v) {
    Json a = Json::array();
    for (const auto& s : v) a.push_back(Json(s));
    return a;
}

Json kv_json(const KeyValues& kv) { return kv_to_json(kv); }

Json preset_payload(const LocalModels& lm, const std::string& model) {
    const std::string section = model == "*" ? "*" : section_for(model);
    Json out = Json::object({{"model", Json(model)}, {"section", Json(section)}, {"exists", Json(lm.presets->has(section))},
                             {"values", kv_json(lm.presets->get(section))}, {"raw", Json(lm.presets->raw(section))},
                             {"form", form_for(model == "*" ? std::nullopt : std::optional<std::string_view>(model))},
                             {"warnings", Json::array()}});
    if (model != "*" && model.starts_with("llamacpp::")) {
        out.set("inherited", kv_json(lm.presets->get("*")));
        if (lm.presets->has(section)) {
            const LlamaOptions options = llama_options(lm.llama_runtime);
            out.set("warnings", string_list(lm.presets->llama_args(section, options).second));
        }
    }
    return out;
}

std::string error_text(const Error& e) { return e.message; }

Json query_loc(std::string_view name) {
    Json loc = Json::array();
    loc.push_back(Json("query"));
    loc.push_back(Json(name));
    return loc;
}

}   // namespace

Status install_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<LocalModels> lm) {
    app::Services* s = &svc;

    if (auto st = routes.get("/api/preset", [lm](Context& ctx) -> HandlerResult {
            auto model = ctx.query("model");
            if (!model) return std::unexpected(app::missing_error(query_loc("model")));
            return ok(preset_payload(*lm, std::string(*model)));
        }); !st) return st;

    if (auto st = routes.put("/api/preset", [lm, s](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const std::string model(body->contains("model") && (*body)["model"].truthy() ? (*body)["model"].string_or("") : "");
            if (model.empty()) return std::unexpected(app::http_error(400, "model is required"));
            const std::string section = model == "*" ? "*" : section_for(model);
            Status st;
            if (body->contains("raw") && !(*body)["raw"].is_null()) {
                const Json& raw = (*body)["raw"];
                st = lm->presets->set_raw(section, raw.is_string() ? std::string(raw.str()) : raw.dump());
            } else if ((*body)["values"].is_object()) {
                Json patch = Json::object();
                for (const auto& [k, v] : (*body)["values"].members())
                    if (value_key_ok(k)) patch.set(k, v);
                st = lm->presets->update(section, patch);
            }
            if (!st) return std::unexpected(app::to_http_error(st.error()));
            bool reloaded = false;
            if ((*body)["reload"].truthy() && lm->llamacpp) {
                for (const auto& name : lm->llamacpp->loaded()) {
                    if ("llamacpp::" + name == model || model == "*") {
                        (void)lm->llamacpp->load(name, std::nullopt);
                        reloaded = true;
                    }
                }
            }
            (void)s;
            lm->library->invalidate();
            Json out = preset_payload(*lm, model);
            out.set("reloaded", Json(reloaded));
            return ok(std::move(out));
        }); !st) return st;

    if (auto st = routes.get("/api/presets", [lm](Context&) -> HandlerResult {
            Json sections = Json::array();
            for (const auto& sec : lm->presets->sections()) {
                const auto id = model_id_for(sec);
                sections.push_back(Json::object({{"section", Json(sec)}, {"model", id ? Json(*id) : Json()}}));
            }
            return ok(Json::object({{"path", Json(lm->presets->path().string())}, {"text", Json(lm->presets->text())},
                                    {"sections", sections}}));
        }); !st) return st;

    if (auto st = routes.put("/api/presets", [lm](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json& t = (*body)["text"];
            const std::string text = !t.truthy() ? std::string() : (t.is_string() ? std::string(t.str()) : t.dump());
            if (auto st2 = lm->presets->set_text(text); !st2) return std::unexpected(app::to_http_error(st2.error()));
            return ok(Json::object({{"ok", Json(true)}, {"text", Json(lm->presets->text())}}));
        }); !st) return st;

    if (auto st = routes.get("/api/hub/search", [lm](Context& ctx) -> HandlerResult {
            auto limit = ctx.query_int("limit");
            if (!limit) return std::unexpected(limit.error());
            const std::string q(ctx.query("q").value_or(""));
            const std::string kind(ctx.query("type").value_or("all"));
            const std::string sort(ctx.query("sort").value_or("downloads"));
            auto r = lm->hub->search(q, kind, sort, limit->value_or(24));
            if (!r) return std::unexpected(app::http_error(502, std::format("Hugging Face search failed: {}", error_text(r.error()))));
            return ok(std::move(*r));
        }); !st) return st;

    if (auto st = routes.get("/api/hub/repo", [lm](Context& ctx) -> HandlerResult {
            auto id = ctx.query("id");
            if (!id) return std::unexpected(app::missing_error(query_loc("id")));
            if (!repo_id_ok(*id)) return std::unexpected(app::http_error(400, "Expected a repo id like org/name"));
            auto r = lm->hub->repo(*id);
            if (!r) return std::unexpected(app::http_error(502, std::format("Could not read {}: {}", *id, error_text(r.error()))));
            return ok(std::move(r->json));
        }); !st) return st;

    if (auto st = routes.post("/api/hub/download", [lm](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const std::string repo(text::trim((*body)["repo"].truthy() ? (*body)["repo"].string_or("") : ""));
            if (!repo_id_ok(repo)) return std::unexpected(app::http_error(400, "Expected a repo id like org/name"));
            auto info = lm->hub->repo(repo);
            if (!info) return std::unexpected(app::http_error(502, std::format("Could not read {}: {}", repo, error_text(info.error()))));
            const std::string kind(info->json["type"].string_or(""));
            // whisper.cpp models (ggml-*.bin, GGML data checked again before every run) are downloaded by file name
            // from any repository, whatever the classifier says about the rest of it (ggerganov/whisper.cpp holds
            // dozens of them plus Core ML archives).
            std::vector<DownloadFile> whisper;
            if ((*body)["files"].truthy()) {
                bool all = true;
                for (const auto& f : (*body)["files"].items()) {
                    const std::string name(f.string_or(""));
                    auto it = info->sizes.find(name);
                    if (name.contains('/') || !whisper_ggml_name(name) || it == info->sizes.end()) { all = false; break; }
                    whisper.push_back({name, it->second, info->commit});
                }
                if (!all) whisper.clear();
            }
            if (kind == "unsupported" && whisper.empty()) {
                const Json& reason = info->json["reason"];
                return std::unexpected(app::http_error(400, reason.truthy() ? std::string(reason.string_or("")) : "This repo cannot be run here."));
            }
            std::vector<DownloadFile> files = whisper.empty() ? plan_download(*info, (*body)["files"]) : std::move(whisper);
            if (files.empty()) return std::unexpected(app::http_error(400, "Nothing to download."));
            const Json& label = (*body)["label"];
            auto job = lm->downloads->start(repo, std::move(files), kind, label.truthy() ? std::string(label.string_or("")) : "", true);
            if (!job) return std::unexpected(app::to_http_error(job.error()));
            return ok(std::move(*job));
        }); !st) return st;

    if (auto st = routes.get("/api/hub/downloads", [lm](Context&) -> HandlerResult {
            return ok(Json::object({{"downloads", lm->downloads->list()}, {"dir", Json(lm->library->download_root().string())}}));
        }); !st) return st;

    if (auto st = routes.post("/api/hub/downloads/{job_id}/cancel", [lm](Context& ctx) -> HandlerResult {
            return ok(Json::object({{"ok", Json(lm->downloads->cancel(ctx.path_param("job_id")))}}));
        }); !st) return st;

    if (auto st = routes.post("/api/hub/downloads/{job_id}/resume", [lm](Context& ctx) -> HandlerResult {
            auto job = lm->downloads->resume(ctx.path_param("job_id"));
            if (!job) return std::unexpected(app::http_error(404, "No such download"));
            return ok(std::move(*job));
        }); !st) return st;

    if (auto st = routes.del("/api/hub/downloads/{job_id}", [lm](Context& ctx) -> HandlerResult {
            auto discard = ctx.query_int("discard");
            if (!discard) return std::unexpected(discard.error());
            lm->downloads->dismiss(ctx.path_param("job_id"), discard->value_or(0) != 0);
            return ok(Json::object({{"ok", Json(true)}}));
        }); !st) return st;

    return routes.get("/api/hub/local", [lm](Context& ctx) -> HandlerResult {
        auto refresh = ctx.query_int("refresh");
        if (!refresh) return std::unexpected(refresh.error());
        Json items = lm->library->scan(refresh->value_or(0) != 0 ? 0.0 : kLibraryCacheSeconds);
        Json roots = Json::array();
        for (const auto& r : lm->library->roots()) roots.push_back(Json(r.string()));
        return ok(Json::object({{"models", items}, {"roots", roots}, {"download_dir", Json(lm->library->download_root().string())},
                                {"embeddings_dir", Json(lm->library->embeddings_dir().string())}}));
    });
}

}   // namespace astrala::feat_localmodels
