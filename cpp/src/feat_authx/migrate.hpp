// One-time imports (port of astrala/migrate.py and astrala/datamigrate.py).
//
// llama::   the Llama app's models.ini + models.user.ini merged (user wins) into data/models.ini, LoRA files under the
//           old app's folders copied into data/lora. Reads, never writes, the old locations.
// orrery::  an Orrery 2.x data folder upgraded in place (orrery.db -> astrala.db, `orrery-*` keys in models.ini,
//           accent "orbit" -> "aurora" and a "migrations" record in config.json), after a backup archive
//           data/backups/orrery-2-<timestamp>.tgz (ustar + gzip through zlib). Idempotent.
//
// Every path is a parameter (home folder, data folder) so tests run on scratch folders only.
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/ini.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_authx {

inline constexpr std::size_t kMaxIniBytes = 4 * 1024 * 1024;   // models.ini / models.user.ini read cap

namespace llama {

struct Locations {
    std::string home;     // Path.home()
    std::string lora;     // paths.LORA (data/lora)
};
// The three Presets calls migrate.run makes (presets.has / ensure / update). The server wires them to the
// local-models package's Presets, the only writer of models.ini; errors propagate as Python's exceptions do.
struct PresetSink {
    std::function<bool(std::string_view section)> has;
    std::function<Result<bool>(std::string_view section, const ini::Pairs& values, std::string_view comment)> ensure;
    std::function<Status(std::string_view section, const ini::Pairs& values)> update;
};
// APP_INI, USER_INI, OLD_ROOTS of migrate.py under `home`.
[[nodiscard]] std::string app_ini(std::string_view home);
[[nodiscard]] std::string user_ini(std::string_view home);
[[nodiscard]] std::vector<std::string> old_roots(std::string_view home);

using Sections = std::vector<std::pair<std::string, ini::Pairs>>;
// migrate.read_ini: sections and keys in file order, comments skipped; a missing/unreadable file gives nothing.
[[nodiscard]] Sections read_ini_text(std::string_view text);
[[nodiscard]] Sections read_ini(std::string_view path);
// migrate.under_old_root.
[[nodiscard]] bool under_old_root(std::string_view path, std::string_view home);
// migrate.available: either ini file exists.
[[nodiscard]] bool available(std::string_view home);
// migrate.run(presets, dry): {"sections", "copied", "unresolved", "sources", "overridden", "added", "updated"}.
// Writes through `presets` unless dry. Error "invalid" when an ini file is not UTF-8 (Python: UnicodeDecodeError).
[[nodiscard]] Result<Json> run(const Locations& where, const PresetSink& presets, bool dry = false);

}   // namespace llama

namespace orrery {

// datamigrate.needs_migration.
[[nodiscard]] bool needs_migration(std::string_view data);
// datamigrate.backup: the archive's path. `stamp` = time.strftime('%Y%m%d-%H%M%S').
[[nodiscard]] Result<std::string> backup(std::string_view data, std::string_view stamp, std::string_view label = "orrery-2");
// datamigrate.run: {"migrated", "backup", "steps"}. Must run before anything opens the data folder's database.
[[nodiscard]] Result<Json> run(std::string_view data);

}   // namespace orrery

}   // namespace astrala::feat_authx
