// The issuance ledger (ledger.jsonl): one canonical JSON object per line, append-only, hash-chained.
//
// Every line has "seq" (1, 2, ...), "prev" (lowercase hex SHA-256 of the previous line's bytes without the newline;
// 64 zeros for the first line), "at" (unix seconds), "by" (login name) and "event" ("init", "issue", "revoke",
// "rotate"). Editing, deleting or reordering any line breaks the chain at that point; cutting lines off the END is
// only detectable against a recorded head hash (`ledger verify` prints it: note it down / keep backups).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/license/cjson.hpp"

namespace astrala::licensing {

inline constexpr std::size_t kMaxLedgerBytes = 256 * 1024 * 1024;
inline constexpr std::size_t kMaxLedgerLine = 64 * 1024;
inline constexpr std::string_view kGenesis = "0000000000000000000000000000000000000000000000000000000000000000";

struct Ledger {
    std::vector<license::cjson::Value> entries;
    std::string head{kGenesis};   // SHA-256 of the last line
};

// Reads and verifies the whole chain; a missing file is an empty ledger. Error code "tamper" names the bad line.
[[nodiscard]] Result<Ledger> ledger_read(const std::string& path);
// Verifies the chain under an exclusive lock, then appends one line made of `fields` plus seq/prev/at/by.
// Refuses to append to a broken chain. Returns the new head hash.
[[nodiscard]] Result<std::string> ledger_append(const std::string& path, std::vector<license::cjson::Member> fields,
                                                std::int64_t at, const std::string& by);
// Verifies the chain of the given text (used by both functions above and by tests).
[[nodiscard]] Result<Ledger> ledger_parse(std::string_view text);

}   // namespace astrala::licensing
