// multipart/form-data and urlencoded form parsing. Python reference: starlette/formparsers.py (limits: max_fields,
// max_files 1000, max_part_size 1 MiB for fields; files spooled), python-multipart's header parsing
// (Content-Disposition params, quoted strings with backslash escapes), RFC 7578 / RFC 2046 for the framing.
#include "astrala/http/multipart.hpp"

#include "fileio.hpp"

#include <algorithm>
#include <cerrno>
#include <format>
#include <system_error>

namespace astrala::http {

namespace {

constexpr std::size_t kReadChunk = 64 * 1024;
constexpr std::size_t kBodyCopyChunk = 256 * 1024;   // bounded read size for copy_body

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

bool has_ctl(std::string_view s) noexcept {
    return std::ranges::any_of(s, [](char ch) {
        const auto c = static_cast<unsigned char>(ch);
        return c < 0x20 || c == 0x7f;
    });
}

bool is_bchar(char c) noexcept {
    constexpr std::string_view extra = "'()+_,-./:=? ";
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           extra.find(c) != std::string_view::npos;
}

// Parses `type; k=v; k="v"` into the type and lower-cased parameter names. Quoted values: backslash escapes.
struct Parsed {
    std::string type;
    std::vector<std::pair<std::string, std::string>> params;
    [[nodiscard]] std::optional<std::string_view> get(std::string_view k) const noexcept {
        for (const auto& [n, v] : params) {
            if (n == k) return std::string_view(v);
        }
        return std::nullopt;
    }
};

Result<Parsed> parse_params(std::string_view s) {
    Parsed out;
    const auto semi = s.find(';');
    out.type = std::string(trim(s.substr(0, semi)));
    for (auto& c : out.type) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (semi == std::string_view::npos) return out;
    std::string_view rest = s.substr(semi + 1);
    while (!rest.empty()) {
        rest = trim(rest);
        if (rest.empty()) break;
        if (rest.front() == ';') {
            rest.remove_prefix(1);
            continue;
        }
        const auto eq = rest.find('=');
        if (eq == std::string_view::npos) return fail("parse", "Malformed header parameter.", 400);
        std::string name(trim(rest.substr(0, eq)));
        if (!is_token(name)) return fail("parse", "Malformed header parameter.", 400);
        for (auto& c : name) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        rest = trim(rest.substr(eq + 1));
        std::string value;
        if (!rest.empty() && rest.front() == '"') {
            std::size_t i = 1;
            bool closed = false;
            while (i < rest.size()) {
                const char c = rest[i];
                if (c == '\\' && i + 1 < rest.size()) {
                    value.push_back(rest[i + 1]);
                    i += 2;
                    continue;
                }
                if (c == '"') {
                    closed = true;
                    ++i;
                    break;
                }
                value.push_back(c);
                ++i;
            }
            if (!closed) return fail("parse", "Unterminated quoted string.", 400);
            rest.remove_prefix(i);
            rest = trim(rest);
            if (!rest.empty() && rest.front() != ';') return fail("parse", "Malformed header parameter.", 400);
        } else {
            const auto end = rest.find(';');
            value = std::string(trim(rest.substr(0, end)));
            rest = end == std::string_view::npos ? std::string_view() : rest.substr(end);
        }
        if (has_ctl(value)) return fail("parse", "Control character in header parameter.", 400);
        out.params.emplace_back(std::move(name), std::move(value));
    }
    return out;
}

// Paths as UTF-8 bytes and back (the narrow path API means the ANSI code page on Windows; on POSIX these are the
// native bytes unchanged).
std::string utf8_of(const std::filesystem::path& p) {
    const auto u = p.u8string();
    return std::string(u.begin(), u.end());
}
std::filesystem::path path_of(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); }

class TempFileSink final : public FileSink {
public:
    explicit TempFileSink(Fd fd) : fd_(std::move(fd)) {}
    Status write(std::string_view data) override {
        while (!data.empty()) {
            const auto n = fileio::write_some(fd_.get(), data.data(), data.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return fail("io", "Could not store the upload.", 507);
            data.remove_prefix(static_cast<std::size_t>(n));
        }
        return {};
    }
    Status finish() override {
        fd_.reset();
        return {};
    }

private:
    Fd fd_;
};

}   // namespace

Result<std::string> multipart_boundary(std::string_view content_type) {
    auto p = parse_params(content_type);
    if (!p) return std::unexpected(p.error());
    if (p->type != "multipart/form-data") return fail("parse", "Not multipart/form-data.", 400);
    const auto b = p->get("boundary");
    if (!b || b->empty() || b->size() > kMaxBoundaryBytes || b->back() == ' ' ||
        !std::ranges::all_of(*b, is_bchar)) {
        return fail("parse", "Invalid multipart boundary.", 400);
    }
    return std::string(*b);
}

MultipartParser::MultipartParser(std::string boundary, MultipartLimits limits)
    : delimiter_("\r\n--" + boundary), limits_(limits), buf_("\r\n") {}   // a leading CRLF so the first delimiter matches too

Status MultipartParser::parse_headers(std::string_view block, PartInfo& out) const {
    std::size_t count = 0;
    while (!block.empty()) {
        const auto lf = block.find('\n');
        if (lf == std::string_view::npos || lf == 0 || block[lf - 1] != '\r') {
            return fail("parse", "Malformed part header.", 400);
        }
        const auto line = block.substr(0, lf - 1);
        block.remove_prefix(lf + 1);
        if (line.empty()) break;
        if (line.front() == ' ' || line.front() == '\t') return fail("parse", "Folded part header.", 400);
        if (++count > limits_.max_part_headers) return fail("limit", "Too many part headers.", 400);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || !is_token(line.substr(0, colon))) {
            return fail("parse", "Malformed part header.", 400);
        }
        const auto value = trim(line.substr(colon + 1));
        if (has_ctl(value) || line.find('\r') != std::string_view::npos) {
            return fail("parse", "Control character in part header.", 400);
        }
        out.headers.add(std::string(line.substr(0, colon)), std::string(value));
    }
    if (out.headers.count("content-disposition") != 1) return fail("parse", "Part without Content-Disposition.", 400);
    auto cd = parse_params(*out.headers.get("content-disposition"));
    if (!cd) return std::unexpected(cd.error());
    if (cd->type != "form-data") return fail("parse", "Part is not form-data.", 400);
    const auto name = cd->get("name");
    if (!name) return fail("parse", "Part without a name.", 400);
    out.name = std::string(*name);
    if (const auto fn = cd->get("filename")) out.filename = std::string(*fn);
    if (!is_valid_utf8(out.name) || (out.filename && !is_valid_utf8(*out.filename))) {
        return fail("parse", "Invalid UTF-8 in a part name.", 400);
    }
    out.content_type = std::string(out.headers.get_or("content-type", ""));
    return {};
}

Status MultipartParser::feed(std::string_view bytes, const Events& ev) {
    if (state_ == State::done) return {};   // epilogue: ignored
    buf_.append(bytes);
    for (;;) {
        switch (state_) {
            case State::preamble: {
                const auto pos = buf_.find(delimiter_);
                if (pos == std::string::npos) {
                    if (buf_.size() >= delimiter_.size()) buf_.erase(0, buf_.size() - (delimiter_.size() - 1));
                    return {};
                }
                buf_.erase(0, pos + delimiter_.size());
                state_ = State::after_delimiter;
                break;
            }
            case State::after_delimiter: {
                if (buf_.size() < 2) return {};
                if (buf_.starts_with("--")) {
                    state_ = State::done;
                    buf_.clear();
                    return {};
                }
                std::size_t i = 0;
                while (i < buf_.size() && (buf_[i] == ' ' || buf_[i] == '\t')) ++i;
                if (i > kMaxTransportPadding) return fail("parse", "Malformed multipart delimiter.", 400);
                if (buf_.size() - i < 2) return {};
                if (buf_[i] != '\r' || buf_[i + 1] != '\n') return fail("parse", "Malformed multipart delimiter.", 400);
                buf_.erase(0, i + 2);
                state_ = State::headers;
                break;
            }
            case State::headers: {
                std::size_t end = std::string::npos;
                if (buf_.starts_with("\r\n")) {
                    end = 0;
                } else {
                    const auto p = buf_.find("\r\n\r\n");
                    if (p != std::string::npos) end = p + 2;
                }
                if (end == std::string::npos) {
                    if (buf_.size() > limits_.max_part_header_bytes) return fail("limit", "Part headers too large.", 400);
                    return {};
                }
                if (end > limits_.max_part_header_bytes) return fail("limit", "Part headers too large.", 400);
                PartInfo info;
                if (auto st = parse_headers(std::string_view(buf_).substr(0, end), info); !st) return st;
                buf_.erase(0, end + 2);
                part_is_file_ = info.filename.has_value();
                if (part_is_file_ && ++files_ > limits_.max_files) {
                    return fail("limit", std::format("Too many files. Maximum number of files is {}.", limits_.max_files), 400);
                }
                if (!part_is_file_ && ++fields_ > limits_.max_fields) {
                    return fail("limit", std::format("Too many fields. Maximum number of fields is {}.", limits_.max_fields), 400);
                }
                part_bytes_ = 0;
                if (ev.begin) {
                    if (auto st = ev.begin(info); !st) return st;
                }
                state_ = State::body;
                break;
            }
            case State::body: {
                const auto pos = buf_.find(delimiter_);
                const std::size_t emit = pos != std::string::npos
                                             ? pos
                                             : (buf_.size() >= delimiter_.size() ? buf_.size() - (delimiter_.size() - 1) : 0);
                if (emit > 0) {
                    part_bytes_ += emit;
                    if (!part_is_file_ && part_bytes_ > limits_.max_field_bytes) {
                        return fail("limit", std::format("Field exceeded maximum size of {}KB.", limits_.max_field_bytes / 1024), 413);
                    }
                    if (part_is_file_ && part_bytes_ > limits_.max_file_bytes) return fail("limit", "File too large.", 413);
                    if (ev.data) {
                        if (auto st = ev.data(std::string_view(buf_).substr(0, emit)); !st) return st;
                    }
                }
                if (pos == std::string::npos) {
                    buf_.erase(0, emit);
                    return {};
                }
                buf_.erase(0, pos + delimiter_.size());
                if (ev.end) {
                    if (auto st = ev.end(); !st) return st;
                }
                state_ = State::after_delimiter;
                break;
            }
            case State::done:
                return {};
        }
    }
}

Status MultipartParser::finish() const {
    if (state_ != State::done) return fail("parse", "Multipart body ended before the close delimiter.", 400);
    return {};
}

TempFile& TempFile::operator=(TempFile&& o) noexcept {
    if (this != &o) {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
        path_ = std::exchange(o.path_, {});
    }
    return *this;
}

TempFile::~TempFile() {
    if (!path_.empty()) {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }
}

std::optional<std::string_view> Form::field(std::string_view name) const noexcept {
    std::optional<std::string_view> out;
    for (const auto& [k, v] : fields) {
        if (k == name) out = v;
    }
    return out;
}

const UploadedFile* Form::file(std::string_view name) const noexcept {
    for (const auto& f : files) {
        if (f.field == name) return &f;
    }
    return nullptr;
}

Result<std::uint64_t> copy_body(Request& request, FileSink& sink) {
    std::string chunk(kBodyCopyChunk, '\0');
    std::uint64_t total = 0;
    for (;;) {
        auto n = request.read_body(std::span<char>(chunk));
        if (!n) return std::unexpected(n.error());
        if (*n == 0) break;
        if (auto st = sink.write(std::string_view(chunk).substr(0, *n)); !st) return std::unexpected(st.error());
        total += *n;
    }
    if (auto st = sink.finish(); !st) return std::unexpected(st.error());
    return total;
}

Result<SavedBody> save_body_to_temp(Request& request, const std::filesystem::path& dir) {
    std::string tmpl = utf8_of(dir / "body-XXXXXXXXXX");
    const int fd = fileio::create_temp(tmpl);
    if (fd < 0) return fail("io", "Could not store the upload.", 507);
    SavedBody out;
    out.file = TempFile(path_of(tmpl));
    TempFileSink sink{Fd(fd)};
    auto n = copy_body(request, sink);
    if (!n) return std::unexpected(n.error());   // out.file removes the partial file
    out.size = *n;
    return out;
}

Result<Form> read_form(Request& request, const FormOptions& options) {
    Form form;
    const auto ct = request.header("content-type").value_or("");
    auto parsed = parse_params(ct);
    if (!parsed) return std::unexpected(parsed.error());
    if (parsed->type == "application/x-www-form-urlencoded") {
        auto body = request.body();
        if (!body) return std::unexpected(body.error());
        auto q = parse_query(*body, options.limits.max_fields);
        if (!q) return std::unexpected(q.error());
        form.fields = std::move(*q);
        return form;
    }
    if (parsed->type != "multipart/form-data") return form;
    auto boundary = multipart_boundary(ct);
    if (!boundary) return std::unexpected(boundary.error());

    MultipartParser parser(std::move(*boundary), options.limits);
    std::string field_value;
    UploadedFile* current = nullptr;
    std::shared_ptr<FileSink> sink;
    bool is_file = false;
    std::string current_name;

    MultipartParser::Events ev;
    ev.begin = [&](const PartInfo& info) -> Status {
        is_file = info.filename.has_value();
        current_name = info.name;
        field_value.clear();
        sink.reset();
        current = nullptr;
        if (!is_file) return {};
        if (has_ctl(*info.filename)) return fail("parse", "Control character in a file name.", 400);
        UploadedFile f;
        f.field = info.name;
        f.filename = *info.filename;
        f.content_type = info.content_type;
        if (options.sink_factory) {
            auto s = options.sink_factory(info);
            if (!s) return std::unexpected(s.error());
            sink = *s;
            f.sink = sink;
        } else if (!options.temp_dir.empty()) {
            std::string tmpl = utf8_of(options.temp_dir / "upload-XXXXXXXXXX");
            const int fd = fileio::create_temp(tmpl);
            if (fd < 0) return fail("io", "Could not store the upload.", 507);
            f.file = TempFile(path_of(tmpl));
            sink = std::make_shared<TempFileSink>(Fd(fd));
        }
        form.files.push_back(std::move(f));
        current = &form.files.back();
        return {};
    };
    ev.data = [&](std::string_view d) -> Status {
        if (!is_file) {
            field_value.append(d);
            return {};
        }
        current->size += d.size();
        if (sink) return sink->write(d);
        if (current->data.size() + d.size() > options.max_memory_file_bytes) return fail("limit", "File too large.", 413);
        current->data.append(d);
        return {};
    };
    ev.end = [&]() -> Status {
        if (!is_file) {
            if (!is_valid_utf8(field_value)) field_value = utf8_replace_invalid(field_value);
            form.fields.emplace_back(current_name, std::move(field_value));
            field_value.clear();
            return {};
        }
        if (sink) {
            auto st = sink->finish();
            if (!options.sink_factory) sink.reset();
            return st;
        }
        return {};
    };

    std::string chunk(kReadChunk, '\0');
    for (;;) {
        auto n = request.read_body(std::span<char>(chunk));
        if (!n) return std::unexpected(n.error());
        if (*n == 0) break;
        if (auto st = parser.feed(std::string_view(chunk).substr(0, *n), ev); !st) return std::unexpected(st.error());
    }
    if (auto st = parser.finish(); !st) return std::unexpected(st.error());
    return form;
}

}   // namespace astrala::http
