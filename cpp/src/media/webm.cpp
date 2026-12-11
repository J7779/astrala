// EBML/WebM reading and the VP8 -> WebP poster. A line-by-line port of astrala/videogen.py (_vint, webm_info,
// vp8_to_webp, poster_from_webm) with every read bounds-checked and two extra limits (nesting depth, element count).
#include "detail.hpp"

#include <astrala/media/audio.hpp>
#include <astrala/media/webm.hpp>
#include <astrala/base/saturating.hpp>

#include <array>
#include <bit>
#include <numeric>
#include <cmath>

namespace astrala::media {
namespace {

constexpr std::uint64_t kIdSegment = 0x18538067, kIdCluster = 0x1F43B675, kIdTracks = 0x1654AE6B, kIdTrackEntry = 0xAE,
                        kIdVideo = 0xE0, kIdBlockGroup = 0xA0;
constexpr std::uint64_t kIdTrackNumber = 0xD7, kIdTrackType = 0x83, kIdPixelWidth = 0xB0, kIdPixelHeight = 0xBA,
                        kIdCodecId = 0x86, kIdTimecodeScale = 0x2AD7B1, kIdDuration = 0x4489, kIdClusterTimecode = 0xE7,
                        kIdSimpleBlock = 0xA3, kIdBlock = 0xA1;

struct Vint {
    std::uint64_t value = 0;
    std::size_t next = 0;
    bool unknown = false;
};

Result<Vint> vint(Bytes b, std::size_t i, bool strip) {
    if (i >= b.size()) return fail("parse", "Truncated EBML.", 400);   // Python: IndexError
    const std::uint8_t first = b[i];
    std::size_t n = 1;
    while (n <= 8 && (first & (0x80u >> (n - 1))) == 0) ++n;
    if (n > 8 || n > b.size() - i) return fail("parse", "bad EBML", 400);
    std::uint64_t v = strip ? (first & (0xFFu >> n)) : first;
    for (std::size_t k = 1; k < n; ++k) v = (v << 8) | b[i + k];
    const bool unknown = strip && v == (std::uint64_t{1} << (7 * n)) - 1;
    return Vint{v, i + n, unknown};
}

std::uint64_t be_uint(Bytes v) noexcept {   // int.from_bytes(val, "big"), saturating past 64 bits
    std::uint64_t out = 0;
    for (const std::uint8_t c : v) {
        if (out > (UINT64_MAX >> 8)) return UINT64_MAX;
        out = (out << 8) | c;
    }
    return out;
}

std::string ascii_replace(Bytes v) {   // bytes.decode("ascii", "replace")
    std::string s;
    for (const std::uint8_t c : v) {
        if (c < 0x80) s.push_back(static_cast<char>(c));
        else s += "\xEF\xBF\xBD";
    }
    return s;
}

class Walker {
public:
    explicit Walker(Bytes d) : data_(d) {}

    Status walk(std::size_t i, std::size_t end, std::optional<std::size_t> track, std::size_t depth) {
        if (depth > kWebmMaxDepth) return fail("limit", "The WebM file is nested too deeply.", 413);
        while (i + 1 < end) {
            if (++elements_ > kWebmMaxElements) return fail("limit", "The WebM file has too many elements.", 413);
            const auto id = vint(data_, i, false);
            if (!id) return std::unexpected(id.error());
            const auto size = vint(data_, id->next, true);
            if (!size) return std::unexpected(size.error());
            const std::size_t k = size->next;
            const std::size_t stop = size->unknown ? end : static_cast<std::size_t>(std::min<std::uint64_t>(end, astrala::sat::add<std::uint64_t>(k, size->value)));
            const Bytes val = k < stop ? data_.subspan(k, stop - k) : Bytes{};
            const std::uint64_t eid = id->value;
            if (eid == kIdTrackEntry) {
                if (info_.tracks.size() >= kWebmMaxTracks) return fail("limit", "The WebM file has too many tracks.", 413);
                info_.tracks.emplace_back();
                if (auto s = walk(k, stop, info_.tracks.size() - 1, depth + 1); !s) return s;
            } else if (eid == kIdSegment || eid == kIdCluster || eid == kIdTracks || eid == kIdVideo || eid == kIdBlockGroup) {
                if (auto s = walk(k, stop, track, depth + 1); !s) return s;
            } else if (track && (eid == kIdTrackNumber || eid == kIdTrackType || eid == kIdPixelWidth || eid == kIdPixelHeight)) {
                WebmTrack& t = info_.tracks[*track];
                auto& field = eid == kIdTrackNumber ? t.number : eid == kIdTrackType ? t.type : eid == kIdPixelWidth ? t.width : t.height;
                field = be_uint(val);
            } else if (track && eid == kIdCodecId) {
                info_.tracks[*track].codec = ascii_replace(val);
            } else if (eid == kIdTimecodeScale) {
                const std::uint64_t s = be_uint(val);
                scale_ = s != 0 ? s : 1'000'000;
            } else if (eid == kIdDuration) {
                if (val.size() == 8) {
                    duration_ = std::bit_cast<double>(be_uint(val));
                } else if (val.size() == 4) {
                    duration_ = static_cast<double>(std::bit_cast<float>(static_cast<std::uint32_t>(be_uint(val))));
                } else {
                    return fail("parse", "Bad Duration element.", 400);   // Python: struct.error
                }
            } else if (eid == kIdClusterTimecode) {
                // cluster timecode: read by Python but not part of its result
            } else if (eid == kIdSimpleBlock || eid == kIdBlock) {
                const auto num = vint(data_, k, true);   // Python reads this from the whole buffer, not bounded by stop
                if (!num) return std::unexpected(num.error());
                const WebmTrack* video = nullptr;
                for (const auto& t : info_.tracks) {
                    if (t.type == 1u) {
                        video = &t;
                        break;
                    }
                }
                if (video == nullptr || !video->number || *video->number == num->value) {
                    ++info_.frames;
                    if (!info_.first_frame) {
                        const std::size_t p = num->next + 3;
                        info_.first_frame = p < stop ? data_.subspan(p, stop - p) : Bytes{};
                    }
                } else {
                    ++info_.audio_blocks;
                }
            }
            i = stop;
        }
        return {};
    }

    WebmInfo finish() {
        const WebmTrack* video = nullptr;
        for (const auto& t : info_.tracks) {
            if ((!t.type || *t.type == 1) && t.codec && t.codec->starts_with("V_")) {
                video = &t;
                break;
            }
        }
        if (video == nullptr && !info_.tracks.empty()) video = &info_.tracks.front();
        if (video != nullptr) {
            info_.codec = video->codec;
            info_.width = video->width;
            info_.height = video->height;
        }
        for (const auto& t : info_.tracks) {
            if (t.type == 2u || (t.codec && t.codec->starts_with("A_"))) {
                info_.audio = t.codec;
                break;
            }
        }
        if (duration_) info_.seconds = py_round(*duration_ * static_cast<double>(scale_) / 1e9, 3);
        return std::move(info_);
    }

private:
    Bytes data_;
    WebmInfo info_;
    std::size_t elements_ = 0;
    std::uint64_t scale_ = 1'000'000;
    std::optional<double> duration_;
};

}   // namespace

Result<WebmInfo> webm_info(Bytes data) {
    if (!detail::has_at(data, 0, "\x1a\x45\xdf\xa3")) return fail("parse", "not a WebM/Matroska file", 400);
    Walker w(data);
    if (auto s = w.walk(0, data.size(), std::nullopt, 0); !s) return std::unexpected(s.error());
    return w.finish();
}

Result<std::vector<std::uint8_t>> vp8_to_webp(Bytes frame) {
    const std::size_t pad = frame.size() % 2;
    if (frame.size() > 0xFFFF'FFFFu - 12 - pad) return fail("limit", "The frame is too large for WebP.", 413);
    const auto le = [](std::vector<std::uint8_t>& o, std::uint32_t v) {
        for (int s = 0; s < 32; s += 8) o.push_back(static_cast<std::uint8_t>((v >> s) & 0xFF));
    };
    std::vector<std::uint8_t> out;
    out.reserve(20 + frame.size() + pad);
    for (const char c : std::string_view("RIFF")) out.push_back(static_cast<std::uint8_t>(c));
    le(out, static_cast<std::uint32_t>(4 + 8 + frame.size() + pad));
    for (const char c : std::string_view("WEBPVP8 ")) out.push_back(static_cast<std::uint8_t>(c));
    le(out, static_cast<std::uint32_t>(frame.size()));
    out.insert(out.end(), frame.begin(), frame.end());
    if (pad) out.push_back(0);
    return out;
}

std::optional<std::vector<std::uint8_t>> poster_from_webm(Bytes data) {
    const auto info = webm_info(data);
    if (!info) return std::nullopt;
    const auto& f = info->first_frame;
    if (info->codec == "V_VP8" && f && f->size() > 10 && detail::has_at(*f, 3, "\x9d\x01\x2a")) {
        auto w = vp8_to_webp(*f);
        if (w) return std::move(*w);
    }
    return std::nullopt;
}

}   // namespace astrala::media
