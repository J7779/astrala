# insights — analytics additions (round 5)

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## What exists
Analytics page (`#/analytics`) gets tabs: **Overview** (the existing charts, unchanged), **Performance**, **Usage**,
**Energy & cost**, **System** (admin / local), **Admin** (server mode, admin), **Alerts** (+ reports for admins), and a
banner when any of your alerts is firing.

| Item | Where | Notes |
|---|---|---|
| 1 Latency breakdown | `insights.latency`, Performance tab | Stacked bars over time, by model (stacked hbars), last 200 replies. Parts: queue wait, model load, prompt processing, rest of time-to-first-token, generation, tool time. |
| 2 Usage heatmap | `insights.heatmap` | weekday × hour in the viewer's time zone (`tz` = minutes east of UTC), replies or output tokens |
| 2 Memory timeline | `insights.memory_timeline`, System tab | samples every 60 s (own table `insight_memory`) + load/unload markers (own table `insight_model_events`, copied from `ModelManager.events` every 5 s) |
| 2 Context growth | `insights.context_growth` | context used after each reply for the 8 busiest chats |
| 2 Tokens by provider / model / agent / published key / API key | `insights.tokens_by` | sortable tables, CSV export of the current grouping and range |
| 2 Quantization comparison | `insights.quantization`, `parse_quant` | groups model ids by base model (GGUF `Q4_K_M`, MLX `4bit`, Ollama tags, BF16…); tok/s, prompt tok/s, first token, peak memory |
| 2 Rating trends | `insights.ratings` | thumbs up/down from the published-agent `feedback` table over time, by agent, by model (session's model). Local chats have no rating feature, so only published agents appear. |
| 3 Energy and cost | `insights.energy_cost`, `clean_prefs` | Estimate only: generation seconds × watts per size class (≤4B / ≤14B / ≤40B / larger / unknown). "Saved" = API price table cost − estimated electricity. Defaults are flagged `examples: true` and the UI says they are examples, not real prices or measured power. Per-account prefs in `kv` (`insights.prefs.<user>`). No `powermetrics`. |
| 4 Live dashboard | `GET /api/insights/live`, System tab | CPU % (sum of `ps -A -o %cpu` / cores), memory (`sysinfo.system_memory`), swap (`sysctl vm.swapusage`), loaded models, queue, in flight, tokens/s (last-minute average + last reply). Polls every 2 s only while the System tab is open and the document is visible; stops on tab change, page hide and `visibilitychange`. |
| 5 Admin views | `insights.admin_usage`, Admin tab | per account, per personal API key (`api_requests`), per published-agent key (`replies.channel`), top agents, errors by model, reply/tool error rates, quota consumption (tokens in last 24 h vs `quota_tokens_day` / scheduler default — same rule the chat quota uses). CSV per table. |
| 6 Alerts | `insight_alerts`, `insight_alert_state`, `insights.evaluate` | tok/s below X for a model, error rate above Y %, mean queue wait above Z s, free disk below N GB (admin-only kind in server mode). Evaluated every 10 min by the feature's background task, in the daily `maintenance` hook, and on `POST /api/insights/alerts/check`. `GET /api/insights/alerts/active` is the small API other pages can read. User alerts watch the user's own numbers; admin alerts watch the whole instance. |
| 6 Scheduled reports | `insights.write_report` | daily / weekly Markdown, CSV or JSON summary in `<data>/reports/`, keep N (1–365), generate now, list, download, delete (strict name regex, no traversal). Admin only. |
| 7 Performance | `SCHEMA` adds `insight_replies_model_ts (model, ts)`, `insight_tool_events_user_ts`, `insight_tool_events_ts_session` | Every query has a ts range (max 92 days) and hits an index (EXPLAIN checked: `replies_user`, `insight_replies_model_ts`). |

### Measured timings (100 000 synthetic replies over 28 days, 4 users, 25k tool events, 40k memory samples; M-series Mac)
Script: scratch `perf.py` on `.test-data/insights-perf/astrala.db`. Best of 3.

| Query | 28 days, everyone | 7 days |
|---|---:|---:|
| latency (all users / one user) | 397 ms / 89 ms | 94 ms / 22 ms |
| heatmap | 42 ms | 10 ms |
| tokens_by model | 45 ms | 11 ms |
| quantization / energy | 55 / 53 ms | 11 / 11 ms |
| context growth (one user) | 57 ms | 13 ms |
| admin usage | 252 ms | 50 ms |
| report data | 203 ms | 44 ms |
| memory timeline, ratings, alerts | ≤ 11 ms | ≤ 3 ms |
| (existing `analytics.summary`, for comparison) | 1 022 ms | |

The first version of `latency` took 2.5 s at 28 days (quadratic load attribution); fixed with a bisect. Charts receive
bucketed data (≤ 28–48 bars, 168 heatmap cells, ≤ 400 memory points, ≤ 200 recent replies, tables capped at 200 rows).

## How it was tested
- `tests/unit/test_insights.py` — **43 passed**: every aggregation on an empty DB (15), latency components incl. load
  attribution, tool time, error rows left out, queue column present/absent, scope; heatmap at UTC, UTC+1, UTC−5 around
  midnight Sunday/Monday; context growth; tokens by all five dimensions + CSV (formula-injection quoting); quantization
  parsing (7 ids) and grouping; ratings series / ownership; energy & cost maths and prefs validation (6 bad inputs);
  admin usage incl. quotas; alert validation and evaluation (all 4 kinds); report write / list / prune / path guard;
  memory timeline and retention purge.
- `tests/integration/test_insights_server.py` — **13 passed** (server mode, fake models, admin + 2 builders + 2 users):
  users see only their own numbers and `scope=all` is ignored for non-admins; 5 host views refused for user / builder (403)
  and anonymous (401); admin usage + CSV; token CSV is scoped; prefs per account + validation; alerts fire, belong to
  their owner (other user gets 404 on PUT/DELETE, users cannot create disk alerts); reports generate / list / download /
  traversal 404 / user 403 / delete; local mode live dashboard and memory sampling.
- `tests/ui/test_ui_insights.py` — **7 passed** (Chrome): all six tabs with data at 1280/390 px × light/dark (stacked
  latency bars present, heatmap cells filled, token table regrouped by provider, estimate note on the cost tab, 5 live
  tiles), all tabs with no data (1280 dark, 390 light), live polling stops within 4.5 s of leaving the System tab, alert
  banner after "Check now", adding an alert, "Generate now" lists a report. No console errors, except that a 404 for
  `/static/locales/en.json` (another package's i18n, missing during this round) is ignored — only that URL.
- `tests/unit/test_analytics_scope.py` still green (existing analytics untouched apart from the page/chart additions).

## Not done / not verified
- **Queue wait is not recorded anywhere persistent** (`Lease.waited` is only sent to the browser as the `ready` event).
  The latency chart leaves the queue part out and says so; the queue-wait alert reports "no data". It switches on by
  itself once a `replies.queue_wait` column exists (see request 1).
- Model load time is attributed from the persisted load log; loads that happened before the server started this feature
  (or more than 200 events back between two 5-second polls) are not attributed.
- Tool time per reply is the tool events of the same session/subagent between that reply and the next one.
- Ratings: only published-agent feedback exists (no thumbs in the local chat UI; `/api/feedback` has a policy entry
  but no handler).
- The icon font is a subset: only icons that exist in it are used (checked by measuring ligature widths).

## Decisions
- Host-level views (live, memory timeline, admin usage, reports) are admin-only in server mode by POLICY and by a
  handler check. In local mode the owner is admin.
- An admin's own alerts watch the whole instance; everyone else's watch their own account only.
- CSV cells that start with `= + - @` are prefixed with `'`.

## Routes (all with explicit POLICY entries)
| Route | Role |
|---|---|
| `GET /api/insights/latency`, `/heatmap`, `/context`, `/tokens` (`format=csv`), `/quantization`, `/ratings`, `/energy` | user (own numbers; admin `scope=all`) |
| `GET/PUT /api/insights/prefs` | user (own) |
| `GET/POST /api/insights/alerts`, `GET /api/insights/alerts/active`, `POST /api/insights/alerts/check`, `PUT/DELETE /api/insights/alerts/{id}` | user (own; `disk_free_below` admin) |
| `GET /api/insights/live`, `GET /api/insights/memory` | admin |
| `GET /api/insights/admin/usage` (`format=csv&table=`) | admin |
| `GET/PUT /api/insights/reports/schedule`, `GET/POST /api/insights/reports`, `GET/DELETE /api/insights/reports/{name}` | admin |

## New tables / indexes (own SCHEMA)
`insight_model_events`, `insight_memory`, `insight_alerts`, `insight_alert_state`; indexes `insight_replies_model_ts`,
`insight_tool_events_user_ts`, `insight_tool_events_ts_session`. Retention: memory samples and model events follow
`RETENTION_DAYS` in `maintenance`.

## Dependencies
None.
