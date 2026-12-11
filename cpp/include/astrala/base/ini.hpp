// INI documents as astrala/presets.py keeps models.ini: a header (lines before the first section), sections in file
// order with their body lines kept verbatim (comments and unknown keys preserved), and the comment block directly
// above each section header attached to that section. No file I/O here: read with fs::read_file and save with
// fs::write_file_atomic.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace astrala::ini {

using Pairs = std::vector<std::pair<std::string, std::string>>;
using Patch = std::vector<std::pair<std::string, std::optional<std::string>>>;

// presets.encode_value: a value with a newline is written with "\\" and "\n" escaped and '\r' dropped.
[[nodiscard]] std::string encode_value(std::string_view value);
// presets.decode_value: undoes encode_value ("\\n" -> newline, "\\x" -> x) when the value contains "\\n".
[[nodiscard]] std::string decode_value(std::string_view value);

class Document {
public:
    // presets.Presets._parse: never fails; CRLF becomes LF; "[name]" lines (^\s*\[(.+)\]\s*$) start sections, a
    // repeated section continues the first one.
    [[nodiscard]] static Document parse(std::string_view text);

    // presets.Presets.text(): header, then per section a blank line, its lead comments, "[name]", its body; the
    // whole stripped of leading/trailing newlines plus one final "\n".
    [[nodiscard]] std::string text() const;

    [[nodiscard]] bool has(std::string_view section) const noexcept;
    [[nodiscard]] std::vector<std::string> section_names() const;
    [[nodiscard]] const std::vector<std::string>& header() const noexcept { return header_; }
    void set_header(std::vector<std::string> lines) { header_ = std::move(lines); }

    // presets.get: key/value lines (^\s*([A-Za-z0-9_.-]+)\s*=\s*(.*?)\s*$, comments skipped) decoded; a repeated key
    // keeps its first position and its last value (Python dict).
    [[nodiscard]] Pairs get(std::string_view section) const;
    // presets.raw: the body lines joined with "\n" ("" for a missing section).
    [[nodiscard]] std::string raw(std::string_view section) const;
    // presets.set_raw: replaces (or appends) a section's body; "[...]" lines in body are dropped; trimmed.
    void set_raw(std::string_view section, std::string_view body);
    // presets.update: sets keys in place ("key = encoded value"), appends new ones, removes keys whose value is
    // nullopt or ""; every other line (comments, unknown keys) stays. Creates the section if missing.
    void update(std::string_view section, const Patch& patch);
    // presets.remove: drops the section and its lead comments; false if absent.
    bool remove(std::string_view section);
    // presets.ensure: creates the section with values (empty ones skipped) and "; "-prefixed comment lines as its
    // lead; false (and nothing changed) if it exists.
    bool ensure(std::string_view section, const Pairs& values, std::optional<std::string_view> comment = std::nullopt);

private:
    struct Section {
        std::string name;
        std::vector<std::string> lead;
        std::vector<std::string> body;
    };
    Section* find(std::string_view name) noexcept;
    [[nodiscard]] const Section* find(std::string_view name) const noexcept;

    std::vector<std::string> header_;
    std::vector<Section> sections_;
};

}   // namespace astrala::ini
