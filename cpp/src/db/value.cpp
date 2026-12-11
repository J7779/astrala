// Values and rows. Matches the types Python's sqlite3 module returns (astrala/db.py: `dict(sqlite3.Row)`).
#include "astrala/db/value.hpp"

#include <format>

namespace astrala::db {

namespace {
const Value& shared_null() noexcept {
    static const Value null;
    return null;
}
}   // namespace

std::optional<std::int64_t> Value::as_int() const noexcept {
    if (const auto* p = std::get_if<std::int64_t>(&v_)) return *p;
    return std::nullopt;
}

std::optional<double> Value::as_double() const noexcept {
    if (const auto* p = std::get_if<std::int64_t>(&v_)) return static_cast<double>(*p);
    if (const auto* p = std::get_if<double>(&v_)) return *p;
    return std::nullopt;
}

bool Value::truthy() const noexcept {
    switch (type()) {
        case Type::null: return false;
        case Type::integer: return std::get<std::int64_t>(v_) != 0;
        case Type::real: return std::get<double>(v_) != 0.0;   // NaN is truthy in Python too
        case Type::text: return !std::get<std::string>(v_).empty();
        case Type::blob: return !std::get<Blob>(v_).bytes.empty();
    }
    return false;
}

std::span<const std::string> Row::names() const noexcept {
    if (!names_) return {};
    return *names_;
}

const Value& Row::at(std::size_t index) const noexcept {
    if (index >= values_.size()) return shared_null();
    return values_[index];
}

const Value* Row::find(std::string_view name) const noexcept {
    if (!names_) return nullptr;
    const auto& names = *names_;
    const std::size_t n = std::min(names.size(), values_.size());
    for (std::size_t i = n; i > 0; --i) {
        if (names[i - 1] == name) return &values_[i - 1];
    }
    return nullptr;
}

const Value& Row::operator[](std::string_view name) const noexcept {
    const Value* v = find(name);
    return v != nullptr ? *v : shared_null();
}

namespace {
Error missing(std::string_view name) {
    return Error{"not_found", std::format("no column named {}", name), 500};
}
Error wrong(std::string_view name, std::string_view want) {
    return Error{"type", std::format("column {} is not {}", name, want), 500};
}
}   // namespace

Result<std::int64_t> Row::get_int(std::string_view name) const {
    const Value* v = find(name);
    if (v == nullptr) return std::unexpected(missing(name));
    if (auto i = v->as_int()) return *i;
    return std::unexpected(wrong(name, "an integer"));
}

Result<double> Row::get_double(std::string_view name) const {
    const Value* v = find(name);
    if (v == nullptr) return std::unexpected(missing(name));
    if (auto d = v->as_double()) return *d;
    return std::unexpected(wrong(name, "a number"));
}

Result<std::string_view> Row::get_text(std::string_view name) const {
    const Value* v = find(name);
    if (v == nullptr) return std::unexpected(missing(name));
    if (const auto* s = v->as_text()) return std::string_view(*s);
    return std::unexpected(wrong(name, "text"));
}

Result<std::span<const std::uint8_t>> Row::get_blob(std::string_view name) const {
    const Value* v = find(name);
    if (v == nullptr) return std::unexpected(missing(name));
    if (const auto* b = v->as_blob()) return std::span<const std::uint8_t>(b->bytes);
    return std::unexpected(wrong(name, "a blob"));
}

std::int64_t Row::int_or(std::string_view name, std::int64_t fallback) const noexcept {
    const Value* v = find(name);
    if (v == nullptr) return fallback;
    return v->as_int().value_or(fallback);
}

double Row::double_or(std::string_view name, double fallback) const noexcept {
    const Value* v = find(name);
    if (v == nullptr) return fallback;
    return v->as_double().value_or(fallback);
}

std::string_view Row::text_or(std::string_view name, std::string_view fallback) const noexcept {
    const Value* v = find(name);
    if (v == nullptr) return fallback;
    if (const auto* s = v->as_text()) return *s;
    return fallback;
}

bool Row::truthy(std::string_view name) const noexcept {
    const Value* v = find(name);
    return v != nullptr && v->truthy();
}

bool Row::is_null(std::string_view name) const noexcept {
    const Value* v = find(name);
    return v == nullptr || v->is_null();
}

void Row::set(std::string_view name, Value value) {
    if (names_) {
        const auto& names = *names_;
        for (std::size_t i = std::min(names.size(), values_.size()); i > 0; --i) {
            if (names[i - 1] == name) {
                values_[i - 1] = std::move(value);
                return;
            }
        }
    }
    auto copy = names_ ? std::vector<std::string>(*names_) : std::vector<std::string>();
    copy.resize(values_.size());
    copy.emplace_back(name);
    values_.push_back(std::move(value));
    names_ = std::make_shared<const std::vector<std::string>>(std::move(copy));
}

bool utf8_valid(std::string_view s) noexcept {
    std::size_t i = 0;
    const std::size_t n = s.size();
    while (i < n) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        std::size_t len = 0;
        std::uint32_t cp = 0;
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2;
            cp = c & 0x1Fu;
        } else if (c >= 0xE0 && c <= 0xEF) {
            len = 3;
            cp = c & 0x0Fu;
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4;
            cp = c & 0x07u;
        } else {
            return false;
        }
        if (n - i < len) return false;
        for (std::size_t k = 1; k < len; ++k) {
            const auto cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0u) != 0x80u) return false;
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if ((len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
        i += len;
    }
    return true;
}

}   // namespace astrala::db
