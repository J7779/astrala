// Port of astrala/modelinfo.py read_gguf_metadata (_Buf, _parse_gguf, _gguf_value) with explicit limits.
#include "astrala/feat_localmodels/gguf.hpp"

#include <bit>
#include <cstring>
#include <format>

#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "astrala/base/text.hpp"

namespace astrala::feat_localmodels {
namespace {

constexpr std::uint32_t kTString = 8, kTArray = 9;
constexpr std::string_view kDimSuffixes[] = {".context_length", ".block_count", ".embedding_length",
                                             ".attention.head_count", ".attention.head_count_kv", ".vocab_size",
                                             ".attention.key_length", ".attention.value_length"};

// Size of a scalar type, 0 if not a scalar.
constexpr std::size_t scalar_size(std::uint32_t t) noexcept {
    switch (t) {
        case 0: case 1: case 7: return 1;
        case 2: case 3: return 2;
        case 4: case 5: case 6: return 4;
        case 10: case 11: case 12: return 8;
        default: return 0;
    }
}

Error invalid(std::string m) { return Error{"invalid", std::move(m), 422}; }

class Buf {
public:
    explicit Buf(std::string_view d) noexcept : d_(d) {}
    std::size_t pos = 0;

    [[nodiscard]] Status need(std::uint64_t n) const {
        if (n > d_.size() || pos > d_.size() - n) return std::unexpected(invalid("truncated GGUF header"));
        return {};
    }
    template <class T>
    [[nodiscard]] Result<T> le() {
        if (auto ok = need(sizeof(T)); !ok) return std::unexpected(ok.error());
        T v{};
        std::memcpy(&v, d_.data() + pos, sizeof(T));
        if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
        pos += sizeof(T);
        return v;
    }
    [[nodiscard]] Result<std::uint64_t> string_len() {
        auto n = le<std::uint64_t>();
        if (!n) return n;
        if (*n > kGgufMaxString) return std::unexpected(invalid(std::format("absurd GGUF string length {}", *n)));
        if (auto ok = need(*n); !ok) return std::unexpected(ok.error());
        return n;
    }
    [[nodiscard]] Result<std::string> string() {
        auto n = string_len();
        if (!n) return std::unexpected(n.error());
        std::string s = text::repair_utf8(d_.substr(pos, static_cast<std::size_t>(*n)));
        pos += static_cast<std::size_t>(*n);
        return s;
    }
    void skip(std::uint64_t n) noexcept { pos += static_cast<std::size_t>(n); }   // after need(n)

private:
    std::string_view d_;
};

Result<Json> scalar(Buf& b, std::uint32_t t) {
    switch (t) {
        case 0: { auto v = b.le<std::uint8_t>(); if (!v) return std::unexpected(v.error()); return Json(unsigned{*v}); }
        case 1: { auto v = b.le<std::int8_t>(); if (!v) return std::unexpected(v.error()); return Json(int{*v}); }
        case 2: { auto v = b.le<std::uint16_t>(); if (!v) return std::unexpected(v.error()); return Json(unsigned{*v}); }
        case 3: { auto v = b.le<std::int16_t>(); if (!v) return std::unexpected(v.error()); return Json(int{*v}); }
        case 4: { auto v = b.le<std::uint32_t>(); if (!v) return std::unexpected(v.error()); return Json(unsigned{*v}); }
        case 5: { auto v = b.le<std::int32_t>(); if (!v) return std::unexpected(v.error()); return Json(int{*v}); }
        case 6: { auto v = b.le<std::uint32_t>(); if (!v) return std::unexpected(v.error());
                  return Json(static_cast<double>(std::bit_cast<float>(*v))); }
        case 7: { auto v = b.le<std::uint8_t>(); if (!v) return std::unexpected(v.error()); return Json(*v != 0); }
        case 10: { auto v = b.le<std::uint64_t>(); if (!v) return std::unexpected(v.error());
                   return Json(static_cast<unsigned long long>(*v)); }
        case 11: { auto v = b.le<std::int64_t>(); if (!v) return std::unexpected(v.error()); return Json(static_cast<long long>(*v)); }
        case 12: { auto v = b.le<std::uint64_t>(); if (!v) return std::unexpected(v.error()); return Json(std::bit_cast<double>(*v)); }
        default: break;
    }
    return std::unexpected(invalid(std::format("unknown GGUF value type {}", t)));
}

struct Budget {
    std::size_t loaded = 0;
    [[nodiscard]] Status take(std::uint64_t n) {
        if (n > kGgufMaxLoadedBytes || loaded > kGgufMaxLoadedBytes - n)
            return std::unexpected(invalid("GGUF header values are too large"));
        loaded += static_cast<std::size_t>(n);
        return {};
    }
};

Result<Json> value(Buf& b, std::uint32_t vtype, bool keep, std::uint64_t array_limit, int depth, Budget& budget) {
    if (scalar_size(vtype) != 0) return scalar(b, vtype);
    if (vtype == kTString) {
        if (keep) {
            auto n = b.string_len();
            if (!n) return std::unexpected(n.error());
            if (auto ok = budget.take(*n); !ok) return std::unexpected(ok.error());
            b.pos -= 8;
            auto s = b.string();
            if (!s) return std::unexpected(s.error());
            return Json(std::move(*s));
        }
        auto n = b.string_len();
        if (!n) return std::unexpected(n.error());
        b.skip(*n);
        return Json();
    }
    if (vtype != kTArray) return std::unexpected(invalid(std::format("unknown GGUF value type {}", vtype)));
    if (depth >= kGgufMaxNesting) return std::unexpected(invalid("GGUF arrays are nested too deeply"));
    auto etype = b.le<std::uint32_t>();
    if (!etype) return std::unexpected(etype.error());
    auto count = b.le<std::uint64_t>();
    if (!count) return std::unexpected(count.error());
    if (*count > kGgufMaxArray) return std::unexpected(invalid(std::format("absurd GGUF array length {}", *count)));
    const bool load = keep && *count <= array_limit;
    Json out = Json::array();
    if (const std::size_t n = scalar_size(*etype); n != 0) {
        const std::uint64_t bytes = n * *count;   // <= 8 * 2^28: no overflow
        if (auto ok = b.need(bytes); !ok) return std::unexpected(ok.error());
        if (load) {
            if (auto ok = budget.take(*count * 16); !ok) return std::unexpected(ok.error());
            for (std::uint64_t i = 0; i < *count; ++i) {
                auto v = scalar(b, *etype);
                if (!v) return std::unexpected(v.error());
                out.push_back(std::move(*v));
            }
            return out;
        }
        b.skip(bytes);
    } else if (*etype == kTString) {
        for (std::uint64_t i = 0; i < *count; ++i) {
            if (load) {
                auto len = b.string_len();
                if (!len) return std::unexpected(len.error());
                if (auto ok = budget.take(*len + 16); !ok) return std::unexpected(ok.error());
                b.pos -= 8;
                auto s = b.string();
                if (!s) return std::unexpected(s.error());
                out.push_back(Json(std::move(*s)));
            } else {
                auto len = b.string_len();
                if (!len) return std::unexpected(len.error());
                b.skip(*len);
            }
        }
        if (load) return out;
    } else if (*etype == kTArray) {
        for (std::uint64_t i = 0; i < *count; ++i) {
            auto v = value(b, kTArray, load, array_limit, depth + 1, budget);
            if (!v) return std::unexpected(v.error());
            if (load) out.push_back(std::move(*v));
        }
        if (load) return out;
    } else {
        return std::unexpected(invalid(std::format("unknown GGUF array element type {}", *etype)));
    }
    if (!keep) return Json();
    return Json::object({{"__array__", Json(unsigned{*etype})}, {"count", Json(static_cast<unsigned long long>(*count))}});
}

class Mapping {
public:
    Mapping() = default;
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
#if ASTRALA_WINDOWS
    // A read-only view of the whole file (CreateFileMapping + MapViewOfFile), shared like MAP_SHARED.
    ~Mapping() {
        if (addr_ != nullptr) ::UnmapViewOfFile(addr_);
    }
    [[nodiscard]] Status open(const std::filesystem::path& path) {
        HANDLE f = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return fail("io", std::format("{} cannot be read.", path.filename().string()));
        BY_HANDLE_FILE_INFORMATION info{};
        if (::GetFileInformationByHandle(f, &info) == FALSE || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
            ::GetFileType(f) != FILE_TYPE_DISK) {
            ::CloseHandle(f);
            return fail("io", std::format("{} cannot be read.", path.filename().string()));
        }
        size_ = static_cast<std::size_t>((static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow);
        if (size_ > 0) {
            HANDLE m = ::CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
            void* a = m != nullptr ? ::MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : nullptr;
            if (m != nullptr) ::CloseHandle(m);   // the view keeps the mapping alive
            if (a == nullptr) {
                ::CloseHandle(f);
                size_ = 0;
                return fail("io", std::format("{} cannot be read.", path.filename().string()));
            }
            addr_ = a;
        }
        ::CloseHandle(f);
        return {};
    }
#else
    ~Mapping() {
        if (addr_ != nullptr) ::munmap(addr_, size_);
    }
    [[nodiscard]] Status open(const std::filesystem::path& path) {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return fail("io", std::format("{} cannot be read.", path.filename().string()));
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            return fail("io", std::format("{} cannot be read.", path.filename().string()));
        }
        size_ = static_cast<std::size_t>(st.st_size);
        if (size_ > 0) {
            // MAP_SHARED, never MAP_PRIVATE (see MappedFile::open in feat_providers/modelinfo.cpp): a private mapping of a model whose
            // pages a running llama-server has wired for Metal makes macOS copy the whole file into anonymous memory.
            void* a = ::mmap(nullptr, size_, PROT_READ, MAP_SHARED, fd, 0);
            if (a == MAP_FAILED) {
                ::close(fd);
                size_ = 0;
                return fail("io", std::format("{} cannot be read.", path.filename().string()));
            }
            addr_ = a;
        }
        ::close(fd);
        return {};
    }
#endif
    // C API boundary: mmap returns void*; the bytes are viewed as chars.
    [[nodiscard]] std::string_view view() const noexcept {
        return addr_ == nullptr ? std::string_view{} : std::string_view(static_cast<const char*>(addr_), size_);
    }

private:
    void* addr_ = nullptr;
    std::size_t size_ = 0;
};

}   // namespace

Result<Json> parse_gguf_metadata(std::string_view data, const GgufOptions& options) {
    if (data.size() < 24) return std::unexpected(invalid("not a GGUF file (too small)"));
    if (data.substr(0, 4) != "GGUF") return std::unexpected(invalid("not a GGUF file (bad magic)"));
    Buf b(data);
    b.pos = 4;
    auto version = b.le<std::uint32_t>();
    if (!version) return std::unexpected(version.error());
    if (*version != 2 && *version != 3) return std::unexpected(invalid(std::format("unsupported GGUF version {}", *version)));
    auto tensors = b.le<std::uint64_t>();
    auto kvs = b.le<std::uint64_t>();
    if (!tensors || !kvs) return std::unexpected(invalid("truncated GGUF header"));
    if (*kvs > kGgufMaxKv) return std::unexpected(invalid(std::format("absurd GGUF kv count {}", *kvs)));
    Json out = Json::object();
    out.set("__gguf__", Json::object({{"version", Json(unsigned{*version})},
                                      {"tensor_count", Json(static_cast<unsigned long long>(*tensors))},
                                      {"kv_count", Json(static_cast<unsigned long long>(*kvs))}}));
    Budget budget;
    std::size_t kept = 0;
    for (std::uint64_t i = 0; i < *kvs; ++i) {
        auto key = b.string();
        if (!key) return std::unexpected(key.error());
        auto vtype = b.le<std::uint32_t>();
        if (!vtype) return std::unexpected(vtype.error());
        bool is_dim = false;
        for (auto s : kDimSuffixes) is_dim = is_dim || key->ends_with(s);
        bool keep = is_dim || *key == "general.architecture";
        for (const auto& p : options.want_prefixes) keep = keep || key->starts_with(p);
        const std::uint64_t limit = is_dim ? std::max(options.max_array, kGgufDimArrayLimit) : options.max_array;
        auto v = value(b, *vtype, keep, limit, 0, budget);
        if (!v) return std::unexpected(v.error());
        if (keep) {
            if (auto ok = budget.take(key->size() + 16); !ok) return std::unexpected(ok.error());
            if (++kept > kGgufMaxKeptKeys) return std::unexpected(invalid("GGUF header has too many keys"));
            out.set(*key, std::move(*v));
        }
    }
    return out;
}

Result<Json> read_gguf_metadata(const std::filesystem::path& path, const GgufOptions& options) {
    Mapping m;
    if (auto ok = m.open(path); !ok) return std::unexpected(ok.error());
    return parse_gguf_metadata(m.view(), options);
}

std::optional<std::string> gguf_chat_template(const Json& metadata) {
    const Json* t = metadata.find("tokenizer.chat_template");
    if (t == nullptr || !t->is_string()) return std::nullopt;
    return t->str();
}

}   // namespace astrala::feat_localmodels
