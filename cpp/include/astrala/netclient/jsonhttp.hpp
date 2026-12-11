// JSON over the guarded client: request bodies written with astrala::Json, responses parsed with it (model server
// APIs, the Hub API, update feeds, OIDC discovery and JWKS, webhooks).
#pragma once

#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/netclient/client.hpp"

namespace astrala::netclient {

struct JsonResponse {
    ResponseHead head;
    Json body;          // the parsed body; null when the body was empty or not JSON (see `raw`)
    std::string raw;    // the body as received (capped by Limits::max_body)
    bool parsed = false;
};

// GET url with "Accept: application/json". Transport errors as Client::fetch; a 2xx body that is not JSON is
// error "parse"; other statuses are returned (body parsed when it is JSON) for the caller to judge.
[[nodiscard]] Result<JsonResponse> get_json(const Client& client, std::string url, std::vector<Header> headers = {},
                                            const Limits& limits = {}, std::stop_token stop = {});

// POST `body` as application/json; the same rules for the answer.
[[nodiscard]] Result<JsonResponse> post_json(const Client& client, std::string url, const Json& body,
                                             std::vector<Header> headers = {}, const Limits& limits = {},
                                             std::stop_token stop = {});

// The message of an error body (openai_compat._error_text): error.message, else the error value, else the body;
// at most 500 bytes, cut on a UTF-8 boundary.
[[nodiscard]] std::string error_text(std::string_view body);

}   // namespace astrala::netclient
