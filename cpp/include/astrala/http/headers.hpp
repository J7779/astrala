// Header fields: ordered, case-insensitive names, several values per name kept apart.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace astrala::http {

// ASCII case-insensitive equality (header names, tokens).
[[nodiscard]] bool iequals(std::string_view a, std::string_view b) noexcept;

// True if `s` is a non-empty RFC 9110 token (tchar only).
[[nodiscard]] bool is_token(std::string_view s) noexcept;

// True if `s` may be sent as a field value: VCHAR, obs-text, SP and HTAB only (no CR, LF, NUL or other controls).
[[nodiscard]] bool is_field_value(std::string_view s) noexcept;

class Headers {
public:
    using Field = std::pair<std::string, std::string>;

    // First value of `name`, if present.
    [[nodiscard]] std::optional<std::string_view> get(std::string_view name) const noexcept;
    // First value of `name` or `fallback`.
    [[nodiscard]] std::string_view get_or(std::string_view name, std::string_view fallback) const noexcept;
    // Every value of `name` in arrival order.
    [[nodiscard]] std::vector<std::string_view> get_all(std::string_view name) const;
    // Number of fields called `name`.
    [[nodiscard]] std::size_t count(std::string_view name) const noexcept;
    [[nodiscard]] bool contains(std::string_view name) const noexcept { return count(name) != 0; }
    // Appends a field (no validation: callers validate; Response validates before sending).
    void add(std::string name, std::string value);
    // Replaces every field called `name` by one field.
    void set(std::string name, std::string value);
    // Removes every field called `name`; returns how many were removed.
    std::size_t remove(std::string_view name) noexcept;
    // True if the comma-separated list value of `name` contains `token` (case-insensitive).
    [[nodiscard]] bool has_token(std::string_view name, std::string_view token) const noexcept;

    [[nodiscard]] const std::vector<Field>& fields() const noexcept { return fields_; }
    [[nodiscard]] std::size_t size() const noexcept { return fields_.size(); }
    [[nodiscard]] bool empty() const noexcept { return fields_.empty(); }

private:
    std::vector<Field> fields_;
};

}   // namespace astrala::http
