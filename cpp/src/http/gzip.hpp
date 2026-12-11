// gzip (RFC 1952) compression of response bodies through the system zlib (internal to the http library).
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"

namespace astrala::http {

class Gzip {
public:
    Gzip();
    Gzip(Gzip&&) noexcept;
    Gzip& operator=(Gzip&&) noexcept;
    Gzip(const Gzip&) = delete;
    Gzip& operator=(const Gzip&) = delete;
    ~Gzip();
    // Compresses `data`; with finish=false the output is flushed (Z_SYNC_FLUSH) so a stream's client sees it now.
    [[nodiscard]] Result<std::string> update(std::string_view data, bool finish);

private:
    struct State;
    std::unique_ptr<State> s_;
};

}   // namespace astrala::http
