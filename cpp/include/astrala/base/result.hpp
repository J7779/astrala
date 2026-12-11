// Errors as values. Every fallible function of the Astrala core returns Result<T>; exceptions are for programming
// errors and out-of-memory only and never cross a library boundary as control flow.
#pragma once

#include <expected>
#include <string>
#include <utility>

namespace astrala {

struct Error {
    std::string code;      // stable, machine readable: "not_found", "invalid", "forbidden", "io", "limit", "parse", ...
    std::string message;   // for people; safe to show to the caller (no secrets, no file-system paths of other users)
    int status = 0;        // suggested HTTP status when the error reaches a route (0 = let the route decide)
};

template <class T>
using Result = std::expected<T, Error>;

using Status = Result<void>;

[[nodiscard]] inline std::unexpected<Error> fail(std::string code, std::string message, int status = 0) {
    return std::unexpected<Error>(Error{std::move(code), std::move(message), status});
}

}   // namespace astrala
