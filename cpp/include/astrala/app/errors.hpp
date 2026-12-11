// FastAPI-compatible error and reply helpers (ARCHITECTURE §9, §10). Python sources: server.py (_download,
// _number_out_of_range, the 404 handler), FastAPI / pydantic v2 validation bodies, Starlette defaults.
#pragma once

#include <string>
#include <string_view>

#include "astrala/app/context.hpp"
#include "astrala/base/json.hpp"

namespace astrala::app {

// A JSON response body as FastAPI writes it: json.dumps(ensure_ascii=False, separators=(",", ":")).
[[nodiscard]] std::string response_json(const Json& value);

// One pydantic v2 validation error as a 422 HttpError: {"detail":[{"type","loc","msg","input"[,"ctx"]}]}.
// `ctx` is left out when null.
[[nodiscard]] HttpError validation_error(std::string_view type, Json loc, std::string_view msg, Json input,
                                         Json ctx = Json());
// The 422 bodies of ARCHITECTURE §9 ("missing" with loc [where, name] / ["body"], "int_parsing", ...).
[[nodiscard]] HttpError missing_error(Json loc);
// 400 {"detail":"A number in the request is out of range."} (server.py _number_out_of_range).
[[nodiscard]] HttpError number_out_of_range();

// The 413 body of security.BodyLimitMiddleware, byte for byte.
inline constexpr std::string_view kBodyTooLargeMessage = "Request body too large.";
inline constexpr std::string_view kBodyTooLargeJson =
    R"({"error":"Request body too large.","detail":"Request body too large."})";

// server._download(content, media, filename): an attachment with a sanitised file name
// (re.sub(r"[^A-Za-z0-9._-]+", "-", filename).strip("-") or "export").
[[nodiscard]] RawReply download_reply(std::string content, std::string media_type, std::string_view filename);
[[nodiscard]] std::string safe_download_name(std::string_view filename);

}   // namespace astrala::app
