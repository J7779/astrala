// WP-14: the SQL schemas of this library, verbatim from astrala/rules.py SCHEMA and astrala/features/studiotest.py
// SCHEMA (the Python app and this one share the tables in both directions).
#pragma once

#include <string_view>

namespace astrala::feat_studiotest {

inline constexpr std::string_view kRulesSchema = R"SQL(
CREATE TABLE IF NOT EXISTS permission_rules (
    id INTEGER PRIMARY KEY AUTOINCREMENT, user_id TEXT NOT NULL, effect TEXT NOT NULL, tool TEXT NOT NULL,
    pattern TEXT NOT NULL, created REAL NOT NULL);
CREATE INDEX IF NOT EXISTS permission_rules_user ON permission_rules(user_id);
CREATE TABLE IF NOT EXISTS audit_log (
    id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, user_id TEXT, session_id TEXT, agent_id TEXT, tool TEXT,
    source TEXT, arguments TEXT, decision TEXT, how TEXT, ok INTEGER, duration REAL, result_size INTEGER, cwd TEXT);
CREATE INDEX IF NOT EXISTS audit_log_user_ts ON audit_log(user_id, ts);
)SQL";

inline constexpr std::string_view kStudioTestSchema = R"SQL(
CREATE TABLE IF NOT EXISTS st_guardrails (agent_id TEXT PRIMARY KEY, config TEXT NOT NULL, updated REAL, updated_by TEXT);
CREATE TABLE IF NOT EXISTS st_guardrail_events (
  id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, agent_id TEXT NOT NULL, user_id TEXT, session_id TEXT,
  channel TEXT, test INTEGER NOT NULL DEFAULT 0, stage TEXT, kind TEXT, rule TEXT, action TEXT, detail TEXT, question TEXT);
CREATE INDEX IF NOT EXISTS st_guardrail_events_agent ON st_guardrail_events(agent_id, ts);
CREATE TABLE IF NOT EXISTS st_suites (
  id TEXT PRIMARY KEY, agent_id TEXT NOT NULL, user_id TEXT NOT NULL, name TEXT, data TEXT NOT NULL, created REAL, updated REAL);
CREATE INDEX IF NOT EXISTS st_suites_agent ON st_suites(agent_id);
CREATE TABLE IF NOT EXISTS st_runs (
  id TEXT PRIMARY KEY, suite_id TEXT NOT NULL, agent_id TEXT NOT NULL, user_id TEXT NOT NULL, target TEXT, model TEXT,
  status TEXT, started REAL, finished REAL, passed INTEGER DEFAULT 0, failed INTEGER DEFAULT 0, total INTEGER DEFAULT 0,
  results TEXT, diff TEXT, error TEXT);
CREATE INDEX IF NOT EXISTS st_runs_suite ON st_runs(suite_id, started);
CREATE TABLE IF NOT EXISTS st_env (
  agent_id TEXT NOT NULL, env TEXT NOT NULL, version INTEGER, updated REAL, updated_by TEXT, PRIMARY KEY (agent_id, env));
CREATE TABLE IF NOT EXISTS st_env_history (
  id INTEGER PRIMARY KEY AUTOINCREMENT, agent_id TEXT NOT NULL, env TEXT NOT NULL, version INTEGER, previous INTEGER,
  action TEXT, ts REAL, by TEXT);
CREATE TABLE IF NOT EXISTS st_env_vars (agent_id TEXT NOT NULL, env TEXT NOT NULL, data TEXT NOT NULL, updated REAL,
  PRIMARY KEY (agent_id, env));
)SQL";

}   // namespace astrala::feat_studiotest
