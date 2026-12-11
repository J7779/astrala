// JSON glue between astrala::Json (base library) and the HTTP types. Kept out of the HTTP core: link astrala_http,
// which depends on astrala_base for these two functions only.
#pragma once

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/http/request.hpp"
#include "astrala/http/response.hpp"

namespace astrala::http {

// application/json response with the compact dump (FastAPI's JSONResponse separators ",", ":"; UTF-8 kept).
[[nodiscard]] Response json_response(const Json& value, int status = 200);

// Reads the request body (body_limit applies: 413) and parses it as JSON. An empty or invalid body is an Error with
// status 422 and message "Invalid JSON body." (the application renders FastAPI's exact 422 shape if it needs it).
[[nodiscard]] Result<Json> json_body(Request& request, std::size_t max_depth = 128);

}   // namespace astrala::http
