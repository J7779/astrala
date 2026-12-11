// Per-model startup settings in data/models.ini (port of astrala/presets.py). One section per model; keys are
// `llama serve` options without the dashes; [*] holds defaults for every llama.cpp model; `astrala-` keys are
// Astrala's own; sections `mlx:<repo>`, `ollama:<name>`, ... belong to other providers. Comments, unknown keys and
// section order are preserved; a file the Python app wrote is reproduced byte for byte when nothing changed.
// Thread-safe (one recursive mutex per instance, as Python's RLock).
#pragma once

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_localmodels {

// One option of the llama.cpp build: takes a value, or is a flag with an optional negative form (no-<name>).
struct LlamaOption {
    bool value = false;
    std::optional<std::string> negative;
    friend bool operator==(const LlamaOption&, const LlamaOption&) = default;
};
// Long option name -> option, in first-seen order of names (Python dict order; a later line overwrites).
using LlamaOptions = std::vector<std::pair<std::string, LlamaOption>>;
[[nodiscard]] const LlamaOption* find_option(const LlamaOptions& options, std::string_view name) noexcept;

// parse_llama_help: the option table from `llama serve --help` text.
[[nodiscard]] LlamaOptions parse_llama_help(std::string_view help_text);
[[nodiscard]] Json llama_options_to_json(const LlamaOptions& options);         // {"name": {"value":…, "negative":…}}
[[nodiscard]] std::optional<LlamaOptions> llama_options_from_json(const Json& json);

// Ordered key/value pairs of a section (later keys win when merged, positions as Python dict merging).
using KeyValues = std::vector<std::pair<std::string, std::string>>;
[[nodiscard]] const std::string* kv_find(const KeyValues& kv, std::string_view key) noexcept;
// A pointer into a temporary would dangle.
const std::string* kv_find(KeyValues&& kv, std::string_view key) = delete;
[[nodiscard]] KeyValues kv_merge(KeyValues base, const KeyValues& over);    // {**base, **over}
[[nodiscard]] Json kv_to_json(const KeyValues& kv);

inline constexpr std::size_t kMaxPresetsBytes = 16u << 20;   // models.ini read cap

inline constexpr std::string_view kPresetsHeader =
    "; Astrala model presets.\n"
    "; One section per model. For llama.cpp models the keys are `llama serve` options without\n"
    "; the leading dashes; [*] applies to every llama.cpp model. Keys starting with `astrala-`\n"
    "; are Astrala's own (sampling defaults, system prompt, MLX options) and are never passed on.\n"
    "; Edit here or in Models -> a model -> Startup settings.\n";

// Options Astrala owns or refuses to pass through (BLOCKED_LLAMA_KEYS).
[[nodiscard]] bool is_blocked_llama_key(std::string_view key) noexcept;

// encode_value / decode_value for a JSON value (bool -> 1/0; strings with a newline are escaped).
[[nodiscard]] std::string encode_value(const Json& value);
[[nodiscard]] std::string decode_value(std::string_view value);
// section_for("llamacpp::org/m:Q4") == "org/m:Q4"; section_for("mlx::org/m") == "mlx:org/m".
[[nodiscard]] std::string section_for(std::string_view model_id);
// The model id of a section; nullopt for "*".
[[nodiscard]] std::optional<std::string> model_id_for(std::string_view section);
// True for `mlx:`, `ollama:`, `lmstudio:`, `custom-<x>:` sections (PROVIDER_PREFIX).
[[nodiscard]] bool has_provider_prefix(std::string_view section) noexcept;
// The editor form for a model id (nullopt = the [*] section), exactly presets.form_for.
[[nodiscard]] Json form_for(std::optional<std::string_view> model_id);

class Presets {
public:
    // Loads `path` (a missing file gives the default header and no sections).
    explicit Presets(std::filesystem::path path);
    Presets(const Presets&) = delete;
    Presets& operator=(const Presets&) = delete;

    void load();
    // Re-reads the file after a data restore (Python: svc.presets.load()). Unlike load(), a file that cannot be used
    // (unreadable, larger than kMaxPresetsBytes, invalid UTF-8 or NUL bytes) leaves the current presets in place and
    // returns the error ("invalid" / "too_large" / "io"). A missing file resets to the default header, as load().
    [[nodiscard]] Status reload();
    [[nodiscard]] std::string text() const;
    [[nodiscard]] Status save() const;
    // Replace the whole file (raw editor) and save.
    [[nodiscard]] Status set_text(std::string_view text);

    [[nodiscard]] bool has(std::string_view section) const;
    [[nodiscard]] KeyValues get(std::string_view section) const;
    [[nodiscard]] std::string raw(std::string_view section) const;
    [[nodiscard]] Status set_raw(std::string_view section, std::string_view body);
    // Sets keys of an object patch (null or "" removes the key); other lines, comments included, stay.
    [[nodiscard]] Status update(std::string_view section, const Json& patch);
    [[nodiscard]] Result<bool> remove(std::string_view section);
    // Creates a section if missing (values in order, empty ones skipped) with an optional comment above it.
    [[nodiscard]] Result<bool> ensure(std::string_view section, const KeyValues& values, std::string_view comment = {});

    [[nodiscard]] std::vector<std::string> sections() const;          // in file order
    [[nodiscard]] std::vector<std::string> llama_sections() const;
    [[nodiscard]] KeyValues effective(std::string_view model_id) const;
    [[nodiscard]] Json sampling(std::string_view model_id) const;
    // Command-line arguments for one llama.cpp section plus warnings for skipped keys (options empty = unknown
    // build: every key is passed as `--key value`).
    [[nodiscard]] std::pair<std::vector<std::string>, std::vector<std::string>> llama_args(std::string_view section,
                                                                                         const LlamaOptions& options) const;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    void parse(std::string_view text);
    [[nodiscard]] Status save_locked() const;
    std::vector<std::string>* body(std::string_view section);
    [[nodiscard]] const std::vector<std::string>* body(std::string_view section) const;

    std::filesystem::path path_;
    mutable std::recursive_mutex mu_;   // guards header_, sections_, lead_
    std::vector<std::string> header_;
    std::vector<std::pair<std::string, std::vector<std::string>>> sections_;
    std::map<std::string, std::vector<std::string>, std::less<>> lead_;
};

}   // namespace astrala::feat_localmodels
