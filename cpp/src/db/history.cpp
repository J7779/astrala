// Retention (DB.purge) and clearing (DB.clear). Python reference: astrala/db.py; tests/unit/test_retention.py.
// Table names in the SQL below come from the constant HISTORY_TABLES list, never from input; values are bound.
#include "astrala/db/history.hpp"

#include <format>

#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"

namespace astrala::db {

namespace {

constexpr std::size_t kMaxAgentOverrides = 10000;

std::string marks(std::size_t n) {
    std::string out;
    for (std::size_t i = 0; i < n; ++i) out += i == 0 ? "?" : ",?";
    return out;
}

void add(Counts& counts, std::string_view table, std::int64_t n) {
    for (auto& [name, value] : counts) {
        if (name == table) {
            value += n > 0 ? n : 0;
            return;
        }
    }
    counts.emplace_back(std::string(table), n > 0 ? n : 0);
}

Result<std::int64_t> changed(Database& db, std::string_view sql, std::span<const Value> args) {
    auto r = db.execute(sql, args);
    if (!r) return std::unexpected(r.error());
    return r->rowcount;
}

}   // namespace

Result<PurgeResult> purge(Database& db, const PurgeOptions& options) {
    const double now = (options.now && *options.now != 0.0) ? *options.now : unix_now();
    const double days = options.days.value_or(kRetentionDays);
    // Python: {str(k): float(v)} — later duplicates replace the value, the first position is kept.
    std::vector<std::pair<std::string, double>> overrides;
    for (const auto& [aid, d] : options.agent_days) {
        bool found = false;
        for (auto& o : overrides) {
            if (o.first == aid) {
                o.second = d;
                found = true;
            }
        }
        if (!found) overrides.emplace_back(aid, d);
    }
    if (overrides.size() > kMaxAgentOverrides) return fail("limit", "too many per-agent retention overrides", 400);
    auto cut = [now](double d) -> std::optional<double> {
        if (!(d > 0)) return std::nullopt;   // <= 0 (and NaN) = keep forever
        return now - d * 86400;
    };
    const auto gcut = cut(days);

    PurgeResult result;
    for (auto t : {"sessions", "replies", "tool_events", "approvals", "downloads", "checkpoints"}) result.counts.emplace_back(t, 0);

    struct Plan {
        std::optional<double> cutoff;
        std::string s_where;
        std::string h_where;
        Params args;
    };
    std::vector<Plan> plans;
    for (const auto& [aid, d] : overrides) plans.push_back(Plan{cut(d), "s.agent_id=?", "agent_id=?", Params{Value(aid)}});
    if (!overrides.empty()) {
        Params ids;
        for (const auto& o : overrides) ids.emplace_back(o.first);
        const auto m = marks(overrides.size());
        plans.push_back(Plan{gcut, std::format("s.agent_id NOT IN ({})", m), std::format("(agent_id IS NULL OR agent_id NOT IN ({}))", m),
                             std::move(ids)});
    } else {
        plans.push_back(Plan{gcut, "1", "1", {}});
    }

    auto tx = db.transaction(Transaction::Kind::immediate);
    if (!tx) return std::unexpected(tx.error());
    std::vector<std::string> gone;
    for (const auto& p : plans) {
        if (!p.cutoff) continue;
        const std::string sel = std::format("FROM sessions s WHERE {} AND s.updated < ? AND s.keep=0", p.s_where);
        Params args = p.args;
        args.emplace_back(*p.cutoff);
        auto ids = db.query(std::format("SELECT s.id {}", sel), args);
        if (!ids) return std::unexpected(ids.error());
        if (!ids->empty()) {
            auto n = changed(db, std::format("DELETE FROM sessions WHERE id IN (SELECT s.id {})", sel), args);
            if (!n) return std::unexpected(n.error());
            add(result.counts, "sessions", *n);
            for (const auto& r : *ids) gone.emplace_back(r.text_or("id", ""));
        }
        for (auto t : history_tables()) {
            auto n = changed(db, std::format("DELETE FROM {} WHERE {} AND ts < ?", t, p.h_where), args);
            if (!n) return std::unexpected(n.error());
            add(result.counts, t, *n);
        }
    }
    for (std::size_t i = 0; i < gone.size(); i += kPurgeIdChunk) {
        const std::size_t n = std::min(kPurgeIdChunk, gone.size() - i);
        Params part;
        for (std::size_t k = 0; k < n; ++k) part.emplace_back(gone[i + k]);
        auto c = changed(db, std::format("DELETE FROM checkpoints WHERE session_id IN ({})", marks(n)), part);
        if (!c) return std::unexpected(c.error());
        add(result.counts, "checkpoints", *c);
    }
    if (gcut) {
        auto d = changed(db, "DELETE FROM downloads WHERE ts < ?", Params{Value(*gcut)});
        if (!d) return std::unexpected(d.error());
        add(result.counts, "downloads", *d);
        // Python: agent_id IN (SELECT key FROM json_each(<overrides as JSON>)) — the same set, as bound parameters.
        Params args{Value(*gcut)};
        for (const auto& o : overrides) args.emplace_back(o.first);
        auto c = changed(db, std::format("DELETE FROM checkpoints WHERE ts < ? AND (session_id IS NULL OR session_id NOT IN "
                                         "(SELECT id FROM sessions WHERE keep=1 OR agent_id IN ({})))",
                                         marks(overrides.size())),
                         args);
        if (!c) return std::unexpected(c.error());
        add(result.counts, "checkpoints", *c);
    }
    if (auto st = tx->commit(); !st) return std::unexpected(st.error());
    result.cutoff = gcut;
    return result;
}

Result<Counts> clear(Database& db, const std::optional<std::string>& agent, const std::optional<std::string>& user) {
    Counts counts;
    const bool by_agent = agent && !agent->empty();   // Python: `if agent:`
    {
        auto tx = db.transaction(Transaction::Kind::immediate);
        if (!tx) return std::unexpected(tx.error());
        std::vector<std::string> ids;
        if (user) {
            const std::string extra = by_agent ? " AND agent_id=?" : "";
            Params args{Value(*user)};
            if (by_agent) args.emplace_back(*agent);
            auto rows = db.query(std::format("SELECT id FROM sessions WHERE user_id=?{}", extra), args);
            if (!rows) return std::unexpected(rows.error());
            for (const auto& r : *rows) ids.emplace_back(r.text_or("id", ""));
            auto n = changed(db, std::format("DELETE FROM sessions WHERE user_id=?{}", extra), args);
            if (!n) return std::unexpected(n.error());
            counts.emplace_back("sessions", *n);
            for (auto t : history_tables()) {
                auto m = changed(db, std::format("DELETE FROM {} WHERE user_id=?{}", t, extra), args);
                if (!m) return std::unexpected(m.error());
                counts.emplace_back(std::string(t), *m);
            }
        } else if (by_agent) {
            Params args{Value(*agent)};
            auto rows = db.query("SELECT id FROM sessions WHERE agent_id=?", args);
            if (!rows) return std::unexpected(rows.error());
            for (const auto& r : *rows) ids.emplace_back(r.text_or("id", ""));
            auto n = changed(db, "DELETE FROM sessions WHERE agent_id=?", args);
            if (!n) return std::unexpected(n.error());
            counts.emplace_back("sessions", *n);
            for (auto t : history_tables()) {
                auto m = changed(db, std::format("DELETE FROM {} WHERE agent_id=?", t), args);
                if (!m) return std::unexpected(m.error());
                counts.emplace_back(std::string(t), *m);
            }
        } else {
            for (auto t : {"sessions", "replies", "tool_events", "approvals", "downloads", "checkpoints"}) {
                auto m = changed(db, std::format("DELETE FROM {}", t), {});
                if (!m) return std::unexpected(m.error());
                counts.emplace_back(t, *m);
            }
        }
        for (const auto& sid : ids) {
            auto m = changed(db, "DELETE FROM checkpoints WHERE session_id=?", Params{Value(sid)});
            if (!m) return std::unexpected(m.error());
        }
        if (auto st = tx->commit(); !st) return std::unexpected(st.error());
    }
    if (!user) {
        if (auto st = db.checkpoint(); !st) return std::unexpected(st.error());
    }
    return counts;
}

}   // namespace astrala::db
