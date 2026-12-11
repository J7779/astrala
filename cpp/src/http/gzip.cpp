// gzip response compression. Python reference: starlette.middleware.gzip.GZipMiddleware as server.py adds it
// (minimum_size=1024, event streams excluded).
#define ZLIB_CONST
#include "gzip.hpp"

#include <zlib.h>

#include <array>

namespace astrala::http {

namespace {
constexpr int kWindowBitsGzip = 15 + 16;   // 15-bit window, gzip wrapper
constexpr int kMemLevel = 8;
constexpr int kLevel = 6;
constexpr std::size_t kOutChunk = 16 * 1024;
}   // namespace

struct Gzip::State {
    z_stream z{};
    bool ok = false;
    bool ended = false;
    State() { ok = deflateInit2(&z, kLevel, Z_DEFLATED, kWindowBitsGzip, kMemLevel, Z_DEFAULT_STRATEGY) == Z_OK; }
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    ~State() {
        if (ok) deflateEnd(&z);
    }
};

Gzip::Gzip() : s_(std::make_unique<State>()) {}
Gzip::Gzip(Gzip&&) noexcept = default;
Gzip& Gzip::operator=(Gzip&&) noexcept = default;
Gzip::~Gzip() = default;

Result<std::string> Gzip::update(std::string_view data, bool finish) {
    if (!s_ || !s_->ok || s_->ended) return fail("io", "Compressor unavailable.");
    z_stream& z = s_->z;
    // C API boundary: zlib takes bytes as Bytef (unsigned char); same object representation as char.
    z.next_in = reinterpret_cast<const Bytef*>(data.data());
    z.avail_in = static_cast<uInt>(data.size());
    if (data.size() != z.avail_in) return fail("limit", "Chunk too large to compress.");
    std::string out;
    std::array<unsigned char, kOutChunk> buf{};
    const int flush = finish ? Z_FINISH : Z_SYNC_FLUSH;
    for (;;) {
        z.next_out = buf.data();
        z.avail_out = static_cast<uInt>(buf.size());
        const int rc = deflate(&z, flush);
        if (rc == Z_STREAM_ERROR) return fail("io", "Compression failed.");
        const std::size_t produced = buf.size() - z.avail_out;
        out.append(reinterpret_cast<const char*>(buf.data()), produced);   // C API boundary (bytes back to char)
        if (finish && rc == Z_STREAM_END) {
            s_->ended = true;
            break;
        }
        if (!finish && z.avail_in == 0 && z.avail_out != 0) break;
    }
    return out;
}

}   // namespace astrala::http
