// /v1/models, /v1/chat/completions, the Anthropic Messages API, the Responses API and the Ollama API.
// Python matched: server.py (v1_models, v1_chat), astrala/features/apicompat.py (_install_anthropic, _install_ollama),
// astrala/api_responses.py (install).
//
// Every stream is written as it is produced (StreamReply::raw: SSE through start_stream, Ollama's NDJSON through
// start_ndjson_stream); a client that goes away stops the generation.
#include <algorithm>
#include <cmath>
#include <format>

#include "astrala/app/events.hpp"
#include "astrala/base/clock.hpp"
#include "astrala/base/text.hpp"
#include "apicompat_internal.hpp"

namespace astrala::feat_apicompat {

using app::Context;
using app::HandlerResult;
using app::HttpError;
using app::http_error;
using K = app::ProviderEvent::Kind;

namespace {

std::string detail_text(const HttpError& e) { return e.detail.is_string() ? e.detail.str() : py_str(e.detail); }

std::vector<std::string> strings_of(const Json& arr) {
    std::vector<std::string> out;
    for (const auto& s : arr.items()) {
        if (s.is_string()) out.push_back(s.str());
    }
    return out;
}

app::ChatRequest chat_request(Json messages, Json tools, Json params) {
    app::ChatRequest r;
    r.messages = std::move(messages);
    r.tools = std::move(tools);
    r.params = std::move(params);
    return r;
}

// ---- error replies in each API's own shape
HandlerResult anthropic_err(LogInfo& info, int status, std::string_view message,
                            std::vector<std::pair<std::string, std::string>> headers = {}) {
    info.error = from_u32(std::u32string_view(to_u32(message)).substr(0, kLogErrorChars));
    return json_reply(shapes::anthropic_error_body(status, message), status, std::move(headers));
}
HandlerResult anthropic_err(LogInfo& info, const HttpError& e) { return anthropic_err(info, e.status, detail_text(e), e.headers); }

HandlerResult ollama_err(LogInfo& info, int status, std::string_view message,
                         std::vector<std::pair<std::string, std::string>> headers = {}) {
    info.error = from_u32(std::u32string_view(to_u32(message)).substr(0, kLogErrorChars));
    return json_reply(Json::object({{"error", message}}), status, std::move(headers));
}
HandlerResult ollama_err(LogInfo& info, const HttpError& e) { return ollama_err(info, e.status, detail_text(e), e.headers); }

HandlerResult responses_err(LogInfo& info, int status, std::string_view message,
                            std::vector<std::pair<std::string, std::string>> headers = {}) {
    info.error = from_u32(std::u32string_view(to_u32(message)).substr(0, kLogErrorChars));
    return json_reply(Json::object({{"error", Json::object({{"message", message},
                                                            {"type", status < 500 ? "invalid_request_error" : "server_error"},
                                                            {"code", Json()}, {"param", Json()}})}}),
                      status, std::move(headers));
}

// ------------------------------------------------------------------------------------------------ OpenAI
HandlerResult v1_models(Context& ctx) {
    return logged(ctx, [&](LogInfo&) -> HandlerResult {
        if (auto hit = published_v1_models(ctx)) return std::move(*hit);   // a published agent's web key
        auto caller = v1_principal(ctx);
        if (!caller) return std::unexpected(caller.error());
        auto m = models_of(ctx.services());
        const Json items = m->list_models();
        const std::string first = m->default_or_active();
        std::vector<Json> ordered;
        for (const auto& it : items.items()) {
            if (!it["embedding"].truthy()) ordered.push_back(it);
        }
        std::ranges::stable_sort(ordered, [&](const Json& a, const Json& b) {
            return (a["id"].str() == first) > (b["id"].str() == first);
        });
        Json data = Json::array();
        for (const auto& it : ordered) {
            if (caller->key["models"].truthy() && !shapes::model_allowed(caller->key, it["id"].str())) continue;
            const auto cs = m->context_size(it["id"].str());
            data.push_back(Json::object({{"id", it["id"]}, {"object", "model"}, {"owned_by", it["provider"]},
                                         {"context_window", cs && *cs ? Json(*cs) : it["context"]}}));
        }
        return json_reply(Json::object({{"object", "list"}, {"data", data}}));
    });
}

HandlerResult v1_chat(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        auto parsed = ctx.json_object();   // FastAPI `body: dict`: 422 shapes before the handler (logged, as Python)
        if (!parsed) return std::unexpected(parsed.error());
        const Json body = std::move(*parsed);
        app::Services& svc = ctx.services();
        if (auto hit = published_v1_chat(ctx, body)) return std::move(*hit);   // a published agent's web key
        auto caller = v1_principal(ctx, &body);
        if (!caller) return std::unexpected(caller.error());
        const app::Principal& p = caller->principal;
        if (auto q = account_quota(ctx, p); !q) return std::unexpected(q.error());
        auto m = models_of(svc);
        const Json& wanted = body["model"];
        (void)m->list_models();
        const std::string model_id = wanted.truthy() ? m->resolve(py_str(wanted)) : m->default_or_active();
        if (model_id.empty() || !m->has_provider(model_id.substr(0, model_id.find("::")))) {
            if (wanted.truthy()) return std::unexpected(http_error(404, "Unknown model: " + py_str(wanted)));
            return std::unexpected(http_error(503, "No model is selected."));
        }
        // Found by the real-model suite: "messages": "text" (or an object) was read as no messages and the model
        // generated from an empty prompt. A list is required (an empty list stays allowed, as before).
        if (body.contains("messages") && !body["messages"].is_array())
            return std::unexpected(http_error(400, "messages must be a list of message objects."));
        const Json ctx_value = body["context"].truthy() ? body["context"] : body["num_ctx"];
        auto context = m->context_arg(model_id, ctx_value);
        if (!context) return std::unexpected(context.error());
        Json messages = shapes::openai_messages(body["messages"].truthy() ? body["messages"] : Json::array(),
                                                m->supports_vision(model_id), image_saver(svc));
        // audioin: input_audio parts -> audio for models that hear, else transcripts (limits before the provider)
        if (auto a = v1_prepare_audio(svc, messages, model_id, p); !a) return std::unexpected(a.error());
        const Json tools = body["tools"].truthy() ? body["tools"] : Json();
        const Json s = svc.settings().settings();
        const Json preset = m->sampling(model_id);
        auto pick = [&](std::string_view k) -> Json {
            if (body.contains(k)) return body[k];
            if (preset.contains(k)) return preset[k];
            return s[k];
        };
        Json params = Json::object({{"temperature", pick("temperature")}, {"top_p", pick("top_p")}, {"top_k", pick("top_k")}});
        Json mt = body["max_completion_tokens"];
        if (!mt.truthy()) mt = body["max_tokens"];
        if (!mt.truthy()) mt = preset["max_tokens"];
        if (!mt.truthy()) mt = s["max_tokens"];
        params.set("max_tokens", mt);
        const Json& eff = body.contains("reasoning_effort") ? body["reasoning_effort"]
                          : preset.contains("reasoning")   ? preset["reasoning"]
                                                           : s["reasoning"];
        params.set("reasoning", shapes::openai_effort(py_str(eff)));
        for (std::string_view k : {"min_p", "repeat_penalty", "presence_penalty", "frequency_penalty", "seed"}) {
            if ((body.contains(k) && !body[k].is_null()) || (preset.contains(k) && !preset[k].is_null()))
                params.set(k, body.contains(k) ? body[k] : preset[k]);
        }
        // OpenAI's structured output and stop sequences (found by the real-model suite: they were dropped, so a
        // client asking for json_schema got free text). The providers pass them on (feat_providers request_options).
        if (auto rf = shapes::openai_response_format(body["response_format"]); !rf) return std::unexpected(http_error(400, rf.error()));
        else if (!rf->is_null()) params.set("response_format", *rf);
        if (auto st = shapes::openai_stop(body["stop"]); !st) return std::unexpected(http_error(400, st.error()));
        else if (!st->is_null()) params.set("stop", *st);
        const std::string cid = new_hex_id("chatcmpl-", 24);
        const std::int64_t created = clock::now_seconds();
        app::StreamOptions opts;
        opts.user = p.id;
        opts.context = *context;
        const app::ChatRequest req = chat_request(std::move(messages), tools, std::move(params));
        if (body["stream"].truthy()) {
            app::Services* sv = &svc;
            const app::Principal owner = p;
            const std::optional<std::int64_t> ctx_size = *context;
            return start_stream(ctx, p, info, [sv, m, owner, model_id, req, ctx_size, cid, created](
                                                  const FrameFn& frame, std::stop_token stop, LogInfo& li) {
                auto chunk = [&](Json delta, Json finish = Json(), Json extra = Json()) {
                    Json obj = Json::object({{"id", cid}, {"object", "chat.completion.chunk"}, {"created", created}, {"model", model_id},
                                             {"choices", jarr({Json::object({{"index", 0}, {"delta", std::move(delta)},
                                                                                     {"finish_reason", std::move(finish)}})})}});
                    for (const auto& [k, v] : extra.members()) obj.set(k, v);
                    return frame(dumps(obj, false), {});
                };
                bool gone = !chunk(Json::object({{"role", "assistant"}, {"content", ""}}));
                std::int64_t n_tools = 0;
                bool started = false;
                run_events(*sv, *m, owner, model_id, req, ctx_size,
                           [&](const app::ProviderEvent& ev) {
                               if (gone) return;
                               if (ev.kind == K::text) {
                                   const std::string value = started ? ev.text : py_strip(ev.text, true, false);
                                   if (!value.empty()) {
                                       started = true;
                                       gone = !chunk(Json::object({{"content", value}}));
                                   }
                               } else if (ev.kind == K::reasoning) {
                                   gone = !chunk(Json::object({{"reasoning_content", ev.text}}));
                               } else if (ev.kind == K::tool_call) {
                                   gone = !chunk(Json::object({{"tool_calls", jarr({shapes::openai_tool_obj(ev, n_tools)})}}));
                                   ++n_tools;
                               } else if (ev.kind == K::done) {
                                   gone = !chunk(Json::object(), shapes::openai_finish(ev.stats, n_tools),
                                                 Json::object({{"usage", shapes::openai_usage(ev.stats)}}));
                               } else if (ev.kind == K::error) {
                                   gone = !frame(dumps(Json::object({{"error", Json::object({{"message", ev.text}, {"type", "server_error"}})}}), false), {});
                               }
                           },
                           [&] { return gone; }, &li, stop);
                if (!gone) (void)frame("[DONE]", {});
            });
        }
        std::string text, think;
        Json calls = Json::array();
        app::GenerationStats stats;
        std::optional<std::string> error;
        m->stream(model_id, req, opts, [&](const app::ProviderEvent& ev) -> bool {
            if (error) return false;
            if (ev.kind == K::text) text += ev.text;
            else if (ev.kind == K::reasoning) think += ev.text;
            else if (ev.kind == K::tool_call) {
                Json obj = shapes::openai_tool_obj(ev, static_cast<std::int64_t>(calls.size()));
                obj.erase("index");
                calls.push_back(std::move(obj));
            } else if (ev.kind == K::done) {
                stats = ev.stats;
                record(svc, p, model_id, stats, static_cast<std::int64_t>(calls.size()), &info);
            } else if (ev.kind == K::error) {
                error = ev.text;
                return false;
            }
            return true;
        }, {});
        if (error) return std::unexpected(http_error(500, *error));
        const std::string content = py_strip(text, true, true);
        Json message = Json::object({{"role", "assistant"}, {"content", content.empty() ? Json() : Json(content)}});
        const std::string th = py_strip(think, true, true);
        if (!th.empty()) message.set("reasoning_content", th);
        if (calls.size() > 0) message.set("tool_calls", calls);
        return json_reply(Json::object({{"id", cid}, {"object", "chat.completion"}, {"created", created}, {"model", model_id},
                                        {"choices", jarr({Json::object({{"index", 0}, {"message", message},
                                                                                {"finish_reason", shapes::openai_finish(stats, static_cast<std::int64_t>(calls.size()))}})})},
                                        {"usage", shapes::openai_usage(stats)}}));
    });
}

// ------------------------------------------------------------------------------------------------ Anthropic
HandlerResult anthropic_count(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        auto body = read_json(ctx);
        if (!body) return anthropic_err(info, body.error());
        auto caller = v1_principal(ctx, &*body);
        if (!caller) return anthropic_err(info, caller.error());
        auto in = shapes::anthropic_to_internal(*body, false, {});
        if (!in) return anthropic_err(info, 400, in.error().message);
        return json_reply(Json::object({{"input_tokens", shapes::anthropic_count_tokens(in->messages, in->tools)}}));
    });
}

HandlerResult anthropic_messages(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        app::Services& svc = ctx.services();
        auto body = read_json(ctx);
        if (!body) return anthropic_err(info, body.error());
        auto m = models_of(svc);
        auto prep = prepare(ctx, *m, *body, (*body)["model"]);
        if (!prep) return anthropic_err(info, prep.error());
        const auto& [caller, model_id] = *prep;
        auto in = shapes::anthropic_to_internal(*body, m->supports_vision(model_id), image_saver(svc));
        if (!in) return anthropic_err(info, 400, in.error().message);
        const Json& mt = (*body)["max_tokens"];
        if (!mt.is_int() || mt.int_or(0) < 1) return anthropic_err(info, 400, "max_tokens: a positive integer is required");
        const Json params = build_params(svc, *m, model_id, in->extra);
        auto context = m->context_arg(model_id, Json());
        shapes::MessageStream ms(model_id, in->extra["reasoning"].str() != "off", strings_of(in->extra["stop"]));
        info.model = model_id;
        const app::ChatRequest req = chat_request(in->messages, in->tools, params);
        if ((*body)["stream"].truthy()) {
            app::Services* sv = &svc;
            const app::Principal owner = caller.principal;
            const std::optional<std::int64_t> ctx_size = context ? *context : std::nullopt;
            auto st = std::make_shared<shapes::MessageStream>(std::move(ms));
            return start_stream(ctx, owner, info, [sv, m, owner, model_id, req, ctx_size, st](
                                                      const FrameFn& frame, std::stop_token stop, LogInfo& li) {
                bool gone = false, failed = false;
                auto send = [&](const shapes::MessageStream::Out& out) {
                    for (const auto& [name, data] : out)
                        if (!gone) gone = !frame(dumps(data, false), name);
                };
                send(st->start());
                run_events(*sv, *m, owner, model_id, req, ctx_size,
                           [&](const app::ProviderEvent& ev) {
                               if (failed || gone) return;
                               if (ev.kind == K::error) {
                                   li.error = from_u32(std::u32string_view(to_u32(ev.text)).substr(0, kLogErrorChars));
                                   gone = !frame(dumps(shapes::anthropic_error_body(500, ev.text), false), "error");
                                   failed = true;
                                   return;
                               }
                               send(st->feed(ev));
                           },
                           [&] { return st->stopped() || failed || gone; }, &li, stop);
                if (!failed && !gone) send(st->finish());
            });
        }
        std::optional<std::string> error;
        run_events(svc, *m, caller.principal, model_id, req, context ? *context : std::nullopt,
                   [&](const app::ProviderEvent& ev) {
                       if (error) return;
                       if (ev.kind == K::error) {
                           error = ev.text;
                           return;
                       }
                       (void)ms.feed(ev);
                   },
                   [&] { return ms.stopped() || error.has_value(); }, &info);
        if (error) return anthropic_err(info, 500, *error);
        return json_reply(ms.message());
    });
}

// ------------------------------------------------------------------------------------------------ Responses
HandlerResult responses_create(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        app::Services& svc = ctx.services();
        auto body = read_json(ctx);
        if (!body) return responses_err(info, body.error().status, detail_text(body.error()), body.error().headers);
        auto m = models_of(svc);
        auto prep = prepare(ctx, *m, *body, (*body)["model"]);
        if (!prep) return responses_err(info, prep.error().status, detail_text(prep.error()), prep.error().headers);
        const auto& [caller, model_id] = *prep;
        auto in = shapes::responses_to_internal(*body, m->supports_vision(model_id), image_saver(svc));
        if (!in) return responses_err(info, 400, in.error().message);
        const Json params = build_params(svc, *m, model_id, in->extra);
        auto context = m->context_arg(model_id, Json());
        shapes::ResponseBuilder rb(model_id, clock::now_seconds());
        info.model = model_id;
        const app::ChatRequest req = chat_request(in->messages, in->tools, params);
        if ((*body)["stream"].truthy()) {
            app::Services* sv = &svc;
            const app::Principal owner = caller.principal;
            const std::optional<std::int64_t> ctx_size = context ? *context : std::nullopt;
            auto st = std::make_shared<shapes::ResponseBuilder>(std::move(rb));
            return start_stream(ctx, owner, info, [sv, m, owner, model_id, req, ctx_size, st](
                                                      const FrameFn& frame, std::stop_token stop, LogInfo& li) {
                bool gone = false, failed = false;
                auto send = [&](const shapes::ResponseBuilder::Out& out) {
                    for (const auto& [name, data] : out)
                        if (!gone) gone = !frame(dumps(data, false), name);
                };
                send(st->start());
                run_events(*sv, *m, owner, model_id, req, ctx_size,
                           [&](const app::ProviderEvent& ev) {
                               if (failed || gone) return;
                               if (ev.kind == K::error) {
                                   li.error = from_u32(std::u32string_view(to_u32(ev.text)).substr(0, kLogErrorChars));
                                   auto [name, data] = st->ev("error", Json::object({{"message", ev.text}, {"code", "server_error"}, {"param", Json()}}));
                                   gone = !frame(dumps(data, false), name);
                                   failed = true;
                                   return;
                               }
                               send(st->feed(ev));
                           },
                           [&] { return failed || gone; }, &li, stop);
                if (!failed && !gone) send(st->finish());
            });
        }
        std::optional<std::string> error;
        run_events(svc, *m, caller.principal, model_id, req, context ? *context : std::nullopt,
                   [&](const app::ProviderEvent& ev) {
                       if (error) return;
                       if (ev.kind == K::error) error = ev.text;
                       else (void)rb.feed(ev);
                   },
                   [&] { return error.has_value(); }, &info);
        if (error) return responses_err(info, 500, *error);
        (void)rb.finish();
        return json_reply(rb.response());
    });
}

// ------------------------------------------------------------------------------------------------ Ollama
HandlerResult ollama_root(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        auto caller = v1_principal(ctx);
        if (!caller) return ollama_err(info, caller.error());
        app::RawReply r;
        r.content_type = "text/plain; charset=utf-8";
        r.body = std::string("Ollama is running");
        return r;
    });
}

HandlerResult ollama_version(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        auto caller = v1_principal(ctx);
        if (!caller) return ollama_err(info, caller.error());
        return json_reply(Json::object({{"version", kOllamaVersion}}));
    });
}

Json size_int(const Json& v) {
    if (!v.truthy()) return Json(0);
    if (v.is_int()) return v;
    const double d = v.double_or(0);
    return std::isfinite(d) && std::fabs(d) < 9.0e18 ? Json(static_cast<std::int64_t>(d)) : Json(0);
}

HandlerResult ollama_tags(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        auto caller = v1_principal(ctx);
        if (!caller) return ollama_err(info, caller.error());
        auto m = models_of(ctx.services());
        Json out = Json::array();
        for (const auto& it : m->list_models().items()) {
            if (!shapes::model_allowed(caller->key, it["id"].str())) continue;
            out.push_back(Json::object({{"name", it["id"]}, {"model", it["id"]}, {"modified_at", shapes::ollama_now_iso()},
                                        {"size", size_int(it["size"])}, {"digest", ""}, {"details", shapes::ollama_model_details(it)}}));
        }
        return json_reply(Json::object({{"models", out}}));
    });
}

HandlerResult ollama_ps(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        auto caller = v1_principal(ctx);
        if (!caller) return ollama_err(info, caller.error());
        auto m = models_of(ctx.services());
        Json out = Json::array();
        for (const auto& s : m->loaded_public().items()) {
            if (s["state"].string_or("") != "ready" || !shapes::model_allowed(caller->key, s["model"].str())) continue;
            const double gb = s["memory_gb"].truthy() ? s["memory_gb"].double_or(0) : 0.0;
            const Json size = size_int(Json(gb * 1e9));
            out.push_back(Json::object({{"name", s["model"]}, {"model", s["model"]}, {"size", size}, {"size_vram", size}, {"digest", ""},
                                        {"details", shapes::ollama_model_details(m->model_entry(s["model"].str()).value_or(Json()))},
                                        {"expires_at", shapes::ollama_now_iso()},
                                        {"context_length", s["context"].truthy() ? s["context"] : Json(0)}}));
        }
        return json_reply(Json::object({{"models", out}}));
    });
}

HandlerResult ollama_show(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        auto body = read_json(ctx);
        if (!body) return ollama_err(info, body.error());
        auto caller = v1_principal(ctx, &*body);
        if (!caller) return ollama_err(info, caller.error());
        auto m = models_of(ctx.services());
        (void)m->list_models();
        const Json wanted = (*body)["model"].truthy() ? (*body)["model"] : (*body)["name"];
        const std::string model_id = wanted.truthy() ? m->resolve(py_str(wanted)) : std::string();
        const std::optional<Json> entry = model_id.empty() ? std::nullopt : m->model_entry(model_id);
        if (!entry || !entry->truthy()) return ollama_err(info, 404, std::format("model '{}' not found", py_str(wanted)));
        if (auto ok = check_model(caller->key, model_id); !ok) return ollama_err(info, ok.error());
        Json caps = (*entry)["embedding"].truthy() ? jarr({"embedding"}) : jarr({"completion", "tools"});
        if (!(*entry)["embedding"].truthy() && m->supports_vision(model_id)) caps.push_back("vision");
        const auto cs = m->context_size(model_id);
        const Json ctxlen = cs && *cs ? Json(*cs) : ((*entry)["context"].truthy() ? (*entry)["context"] : Json(0));
        const std::string arch = (*entry)["family"].truthy() ? py_str((*entry)["family"]) : "llama";
        return json_reply(Json::object({{"modelfile", ""}, {"parameters", ""}, {"template", ""},
                                        {"details", shapes::ollama_model_details(*entry)},
                                        {"model_info", Json::object({{"general.architecture", arch}, {arch + ".context_length", ctxlen}})},
                                        {"capabilities", caps}, {"modified_at", shapes::ollama_now_iso()}}));
    });
}

HandlerResult ollama_run(Context& ctx, std::string_view kind) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        app::Services& svc = ctx.services();
        auto body = read_json(ctx);
        if (!body) return ollama_err(info, body.error());
        auto m = models_of(svc);
        auto prep = prepare(ctx, *m, *body, (*body)["model"]);
        if (!prep) return ollama_err(info, prep.error());
        const auto& [caller, model_id] = *prep;
        const bool vision = m->supports_vision(model_id);
        Json msgs = Json::array();
        Json tools;
        if (kind == "chat") {
            auto cm = shapes::ollama_chat_messages((*body)["messages"].truthy() ? (*body)["messages"] : Json::array(), vision, image_saver(svc));
            if (!cm) return ollama_err(info, 400, cm.error().message);
            msgs = std::move(*cm);
            if ((*body)["tools"].truthy()) tools = (*body)["tools"];
        } else {
            if ((*body)["system"].truthy()) msgs.push_back(Json::object({{"role", "system"}, {"content", py_str((*body)["system"])}}));
            const std::string prompt = (*body)["prompt"].truthy() ? py_str((*body)["prompt"]) : std::string();
            Json user = Json::object({{"role", "user"}, {"content", prompt}});
            const Json imgs = shapes::ollama_images((*body)["images"], vision, image_saver(svc));
            if (imgs.size() > 0) user.set("images", imgs);
            msgs.push_back(user);
            if (prompt.empty() && imgs.size() == 0)
                return json_reply(Json::object({{"model", (*body)["model"].truthy() ? (*body)["model"] : Json(model_id)},
                                                {"created_at", shapes::ollama_now_iso()}, {"response", ""}, {"done", true},
                                                {"done_reason", "load"}}));
        }
        const shapes::OllamaParams op = shapes::ollama_params_of(*body);
        const Json params = build_params(svc, *m, model_id, op.extra);
        auto context = m->context_arg(model_id, op.num_ctx ? Json(*op.num_ctx) : Json());
        if (!context) return ollama_err(info, context.error());
        const std::string shown = (*body)["model"].truthy() ? py_str((*body)["model"]) : model_id;
        shapes::Collector col(shown, std::string(kind), op.stops);
        info.model = model_id;
        const app::ChatRequest req = chat_request(std::move(msgs), tools, params);
        const bool streaming = !(*body).contains("stream") || (*body)["stream"].truthy();
        if (streaming) {
            app::Services* sv = &svc;
            const app::Principal owner = caller.principal;
            const std::optional<std::int64_t> ctx_size = *context;
            auto st = std::make_shared<shapes::Collector>(std::move(col));
            return start_ndjson_stream(ctx, owner, info, [sv, m, owner, model_id, req, ctx_size, st](
                                                             const LineFn& line, std::stop_token stop, LogInfo& li) {
                bool gone = false, failed = false;
                run_events(*sv, *m, owner, model_id, req, ctx_size,
                           [&](const app::ProviderEvent& ev) {
                               if (failed || gone) return;
                               if (ev.kind == K::error) {
                                   li.error = from_u32(std::u32string_view(to_u32(ev.text)).substr(0, kLogErrorChars));
                                   gone = !line(Json::object({{"error", ev.text}}), true);   // json.dumps default: ASCII
                                   failed = true;
                                   return;
                               }
                               for (const auto& c : st->feed(ev))
                                   if (!gone) gone = !line(c, false);
                           },
                           [&] { return st->stopped() || failed || gone; }, &li, stop);
                if (!failed && !gone) (void)line(st->finish(), false);
            });
        }
        std::optional<std::string> error;
        run_events(svc, *m, caller.principal, model_id, req, *context,
                   [&](const app::ProviderEvent& ev) {
                       if (error) return;
                       if (ev.kind == K::error) error = ev.text;
                       else (void)col.feed(ev);
                   },
                   [&] { return col.stopped() || error.has_value(); }, &info);
        if (error) return ollama_err(info, 500, *error);
        return json_reply(col.whole());
    });
}

HandlerResult ollama_embed(Context& ctx, bool legacy) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        auto body = read_json(ctx);
        if (!body) return ollama_err(info, body.error());
        auto caller = v1_principal(ctx, &*body);
        if (!caller) return ollama_err(info, caller.error());
        auto m = models_of(ctx.services());
        (void)m->list_models();
        const Json& wanted = (*body)["model"];
        const std::string model_id = wanted.truthy() ? m->resolve(py_str(wanted)) : std::string();
        const std::optional<Json> entry = model_id.empty() ? std::nullopt : m->model_entry(model_id);
        if (!entry || !(*entry)["embedding"].truthy())
            return ollama_err(info, 404, std::format("model '{}' not found or not an embedding model", py_str(wanted)));
        if (auto ok = check_model(caller->key, model_id); !ok) return ollama_err(info, ok.error());
        Json texts = legacy ? jarr({(*body)["prompt"].truthy() ? (*body)["prompt"] : Json("")}) : (*body)["input"];
        if (texts.is_string()) texts = jarr({texts});
        bool ok = texts.is_array() && texts.size() > 0 && texts.size() <= kMaxEmbedInputs;
        for (const auto& t : texts.items()) ok = ok && t.is_string();
        if (!ok) return ollama_err(info, 400, "input must be a string or a list of up to 512 strings");
        info.model = model_id;
        const double t0 = clock::now_unix();
        std::vector<std::vector<float>> vecs;
        std::vector<std::string> all;
        for (const auto& t : texts.items()) all.push_back(t.str());
        for (std::size_t i = 0; i < all.size(); i += 32) {
            const std::vector<std::string> part(all.begin() + static_cast<std::ptrdiff_t>(i),
                                                all.begin() + static_cast<std::ptrdiff_t>(std::min(all.size(), i + 32)));
            auto r = m->embed(model_id, part, {});
            if (!r) return ollama_err(info, 500, std::format("RuntimeError: {}", r.error().message));
            for (auto& v : *r) vecs.push_back(std::move(v));
        }
        std::size_t chars = 0;
        for (const auto& t : all) chars += text::utf8_length(t);
        const auto n_tok = static_cast<std::int64_t>(chars / 4);
        info.pt = n_tok;
        info.ot = 0;
        auto vec_json = [](const std::vector<float>& v, bool norm) {
            double ss = 0;
            for (float x : v) ss += static_cast<double>(x) * static_cast<double>(x);
            const double n = norm && std::sqrt(ss) != 0 ? std::sqrt(ss) : 1.0;
            Json a = Json::array();
            for (float x : v) a.push_back(Json(static_cast<double>(x) / n));
            return a;
        };
        if (legacy) return json_reply(Json::object({{"embedding", vecs.empty() ? Json::array() : vec_json(vecs[0], false)}}));
        Json norm = Json::array();
        for (const auto& v : vecs) norm.push_back(vec_json(v, true));
        return json_reply(Json::object({{"model", wanted}, {"embeddings", norm},
                                        {"total_duration", static_cast<std::int64_t>((clock::now_unix() - t0) * 1e9)},
                                        {"load_duration", 0}, {"prompt_eval_count", n_tok}}));
    });
}

}   // namespace

Status install_v1(app::Routes& routes, app::Services& svc) {
    if (auto st = provide_mcp_gate(svc); !st) return st;
    if (auto st = routes.get("/v1/models", v1_models); !st) return st;
    return routes.post("/v1/chat/completions", v1_chat, app::RouteOptions{.stream = true});
}

Status install_ollama_and_shapes(app::Routes& routes) {
    if (auto st = routes.post("/v1/messages/count_tokens", anthropic_count); !st) return st;
    if (auto st = routes.post("/v1/messages", anthropic_messages, app::RouteOptions{.stream = true}); !st) return st;
    const app::MethodSet gh = app::methods(app::Method::get) | app::methods(app::Method::head);
    if (auto st = routes.add(gh, "/ollama", ollama_root); !st) return st;
    if (auto st = routes.add(gh, "/ollama/", ollama_root); !st) return st;
    if (auto st = routes.get("/ollama/api/version", ollama_version); !st) return st;
    if (auto st = routes.get("/ollama/api/tags", ollama_tags); !st) return st;
    if (auto st = routes.get("/ollama/api/ps", ollama_ps); !st) return st;
    if (auto st = routes.post("/ollama/api/show", ollama_show); !st) return st;
    if (auto st = routes.post("/ollama/api/chat", [](Context& c) { return ollama_run(c, "chat"); }, app::RouteOptions{.stream = true}); !st) return st;
    if (auto st = routes.post("/ollama/api/generate", [](Context& c) { return ollama_run(c, "generate"); }, app::RouteOptions{.stream = true}); !st) return st;
    if (auto st = routes.post("/ollama/api/embed", [](Context& c) { return ollama_embed(c, false); }); !st) return st;
    if (auto st = routes.post("/ollama/api/embeddings", [](Context& c) { return ollama_embed(c, true); }); !st) return st;
    return routes.post("/v1/responses", responses_create, app::RouteOptions{.stream = true});
}

}   // namespace astrala::feat_apicompat
