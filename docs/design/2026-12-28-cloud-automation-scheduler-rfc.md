# RFC: Server-side Automation Scheduler (Cloud Automations, Phase 2)

Status: **Draft for review** · Author: quintin · Date: 2026-12-28

## 1. Problem

Automations today are owned by the **local thread host**
(`src/cli/app_server/host/thread_host_automation_*.c`): a per-process scheduler
(`th_scheduler_tick` / `th_scheduler_next_wake_ms`) fires interval/cron
definitions inside a desktop session, creating threads and review entries in
the local catalog. The remote `serve` API has no scheduler at all.

The interim fix shipped in v0.1.0 (`web/src/desktop/ext/remoteAutomation.ts` +
`store/remoteAutomationHost.ts`) drives the existing remote chat pipeline from
a browser-side ticker. It works, but has hard limits:

- runs only while a browser tab is open (no catch-up beyond one stale slot);
- no server-side review queue, worktree isolation, or per-project context;
- definitions live in localStorage per origin — not shareable, not backed up.

## 2. Goal

A **persistent, server-resident scheduler** in `serve` so cloud automations
fire on time regardless of client uptime, with results landing in ordinary
remote sessions (already synced to every client) and an optional review queue.

Non-goals (phase 2): desktop-local automations staying on the thread host;
multi-tenant scheduling fairness; distributed cron across serve replicas
(single-writer assumption per instance, see §5.4).

## 3. Design

### 3.1 Storage — SQLite migration `V002__cloud_automations.sql`

Append-only per AGENTS.md (never touch `V001__baseline.sql`):

```sql
CREATE TABLE cloud_automation (
  id          TEXT PRIMARY KEY,
  user_id     INTEGER NOT NULL,
  name        TEXT NOT NULL,
  prompt      TEXT NOT NULL,
  schedule_kind TEXT NOT NULL CHECK (schedule_kind IN ('interval','cron')),
  schedule_expr TEXT NOT NULL,          -- ms interval or 5-field cron (server tz)
  model       TEXT,
  provider    TEXT,
  enabled     INTEGER NOT NULL DEFAULT 1,
  last_run_at INTEGER NOT NULL DEFAULT 0,
  next_run_at INTEGER NOT NULL,          -- denormalized wake hint
  created_at  INTEGER NOT NULL,
  updated_at  INTEGER NOT NULL
);
CREATE INDEX idx_cloud_automation_due ON cloud_automation (enabled, next_run_at);

CREATE TABLE cloud_automation_run (
  id              INTEGER PRIMARY KEY AUTOINCREMENT,
  automation_id   TEXT NOT NULL,
  user_id         INTEGER NOT NULL,
  session_id      INTEGER,               -- filled when the run creates a session
  status          TEXT NOT NULL,         -- pending|running|done|failed|skipped
  error           TEXT,
  started_at      INTEGER NOT NULL,
  finished_at     INTEGER
);
```

Repository in `src/infrastructure/` following the existing SQLite repo
conventions (`db_config`/guards), exposed via a new
`src/application/automation/` use-case module (mirrors `src/application/task`
layout: manager + repo split, files < 500 lines).

### 3.2 Scheduler — reuse `src/application/task` worker pool

- A dedicated **ticker thread** (or csilk timer) wakes every 30s:
  `SELECT ... WHERE enabled=1 AND next_run_at <= now` → submit one async task
  per due definition via `mf_async_task_submit` (dedupe key
  `cloud-automation:<id>:<slot>` prevents double-firing across restarts).
- Interval: `next_run_at = last_run_at + expr_ms`.
  Cron: reuse the **existing** 5-field parser from the thread host
  (`th_cron_next_after` in `thread_host_automation_cron.c`) — extract it into
  `src/common/` (or `src/application/automation/`) so both hosts share one
  implementation; do not fork cron semantics.
- Run body: create a session titled `Automation: <name>`, stream the prompt
  through the same path as `ai_chat_handler` (server-internal call, not HTTP),
  record start/finish in `cloud_automation_run`.

### 3.3 API surface (new routes, JWT-protected like existing `/api/ai/*`)

| Method | Path | Notes |
|---|---|---|
| GET | `/api/ai/automations` | list for current user |
| POST | `/api/ai/automations` | create (validate expr with shared cron parser) |
| PUT | `/api/ai/automations/:id` | update / enable / disable |
| DELETE | `/api/ai/automations/:id` | remove + cancel pending runs |
| POST | `/api/ai/automations/:id/run` | manual trigger (async task submit) |
| GET | `/api/ai/automations/:id/runs` | run history (paged) |

Notifications: reuse the existing SSE channel — emit `automation/run/started`
and `automation/run/finished` frames on the user's session event stream so
open clients update live (same pattern as chat deltas).

### 3.4 Frontend migration

- `web/src/api/types.ts` + new `web/src/api/automations.ts` client.
- `RemoteAutomationsView` switches from localStorage to the API; the
  browser ticker (`RemoteAutomationHost`) becomes a **fallback**: it only
  fires definitions the server reports as `clientOnly` (future flag) or when
  the API is unreachable AND the user opted into offline mode. Default:
  server-owned, ticker idle.
- Desktop `hostBridge`/`localAgent.ts`: no protocol changes needed (cloud
  automations never touch the thread host).

### 3.5 Security boundary (AGENTS.md §2)

- Cloud automations run through `ai_chat_handler`'s existing sandbox/ExecPolicy
  path — **no new tool exposure**; remote mode must not gain host coding
  tools. Runs are user-scoped (`user_id` from JWT), never cross-user.
- Prompt content is treated as untrusted input to the model, same as chat.
- Rate limit: max N concurrent runs per user (default 1, matching the current
  browser behavior) enforced in the ticker.

## 4. Rollout

1. Migration + repo + ticker behind a config flag
   `automation.cloud.enabled` (default off).
2. API routes + SSE events; frontend dual-read (API first, localStorage
   fallback) for one release.
3. Flip default on; remove localStorage write path after one release.
4. `verify_cloud_automations.sh` E2E: create def → wait tick → assert run row
   + session created; kill serve mid-run → assert `fail_stale` recovery on
   restart (mirror `mf_async_task_repo_fail_stale`).

## 5. Open questions

1. **Timezone**: cron evaluated in server-local time or a per-definition tz
   field? Thread host stores `tz`; recommend carrying it from day one.
2. **Review queue parity**: should cloud runs enqueue review entries like the
   local host (`th_auto_enqueue_review`)? Phase 2 says no (runs are plain
   chats); revisit if users expect proposal/approve flows server-side.
3. **Multi-replica serve**: `next_run_at` claim must be atomic
   (`UPDATE ... WHERE next_run_at <= now` returning affected rows) or a
   leader-election; single-writer is acceptable for the current deployment.
4. **Catch-up policy**: after downtime, fire one missed slot per definition
   (current browser behavior) or skip entirely? Recommend: fire at most one,
   mark others `skipped` with reason `missed`.

## 6. Effort estimate

| Piece | LOC (est.) | Risk |
|---|---|---|
| Migration + repo | ~250 | low |
| Ticker + run body | ~300 | medium (stale-run recovery) |
| Cron extraction to shared module | ~150 (moved) | low |
| API routes + SSE | ~350 | medium |
| Frontend migration | ~300 | low |
| E2E suite | ~200 | low |

Total ≈ 1.5k LOC across 6 commits; fits the file-size conventions if each
piece stays under its module budget.