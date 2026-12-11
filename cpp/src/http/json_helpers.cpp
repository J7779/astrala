// Json <-> HTTP glue. Python reference: fastapi.responses.JSONResponse (compact, ensure_ascii=False) and FastAPI's
// body parsing (invalid JSON -> 422).
#include "astrala/http/json_helpers.hpp"

namespace astrala::http {

Response json_response(const Json& value, int status) { return Response::json_text(value.dump(), status); }

Result<Json> json_body(Request& request, std::size_t max_depth) {
    auto body = request.body();
    if (!body) return std::unexpected(body.error());
    Json::ParseOptions o;
    o.max_depth = max_depth;
    o.max_bytes = body->size() + 1;
    auto j = Json::parse(*body, o);
    if (!j) return fail("invalid", "Invalid JSON body.", 422);
    return j;
}

}   // namespace astrala::http
