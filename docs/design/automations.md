# Phase 4 — Automations & Background Work (Feature Design)

Companion to `docs/architecture/automations.md` (architecture red lines, data
model, security boundaries) and the desktop thread-host architecture design
(the original spec was never committed).
This document is the implementation contract: exact RPC schemas, state
machines, scheduler algorithm, file-level change map and testable acceptance
criteria.

## 1. Interface Definitions

All methods are thread-host JSON-RPC methods dispatched from
`th_dispatch_ext_request` (`src/cli/app_server/host/thread_host_ext.c`), prefix
`workspace/`. Common error codes follow existing host convention:

| Code | Meaning |
|---|---|
| `-32602` | Invalid params (malformed JSON, missing required field, bad schedule expr, unknown skill, unsupported tz) |
| `-32003` | Disallowed by read-only sandbox (dedicated worktree create / review approve in read-only sandbox) |
| `-32004` | Not found (automation / run / review / template id unknown) |
| `-32000` | Internal failure (worktree create failed, thread start failed, catalog write failed) |

### 1.1 Automations

`workspace/automation/list`
- params: `{}` (no required fields; optional `projectPath` filter accepted)
- result: `{ "automations": AutomationDef[] }` — sorted by `name`, then `id`.

`workspace/automation/save`
- params: `{ id?: string, name: string, projectPath: string, schedule: Schedule,
  prompt?: string, skills?: string[], threadTemplateId?: string,
  worktree?: WorktreeSpec, model?: string, enabled?: boolean }`
- `id` absent → create (host assigns `auto_<uuid>`), present → update.
- validation: `name` non-empty ≤ 120 chars; `projectPath` must resolve to an
  existing directory (`realpath` + `stat`); `schedule` valid (§3.1);
  `skills[]` each must appear in `workspace/skills/list` result for the project
  (else `-32602` with the offending skill name); at most one of `prompt`,
  `skills`, `threadTemplateId` must be non-empty (a run must have a source of
  instructions).
- `enabled` defaults `true`; `worktree` defaults `{ mode: "project" }`.
- host recomputes `nextRunMs` on save.
- result: `{ "automation": AutomationDef }`.

`workspace/automation/remove`
- params: `{ id: string }` → `{ "ok": true }`; drops the definition and any
  pending schedule entry; run history entries stay (status unchanged).

`workspace/automation/runNow`
- params: `{ id: string }` → `{ "runId": string, "status": "pending" }`.
- creates a run record immediately and enqueues execution regardless of
  `enabled` / `nextRunMs`; returns as soon as the run is recorded (execution is
  asynchronous, §3.2).

`workspace/automation/runList`
- params: `{ automationId?: string, limit?: number }`
  (`limit` default 100, max 500) → `{ "runs": RunRecord[] }` newest first.

### 1.2 Review queue

`workspace/review/list`
- params: `{ status?: "pending" | "approved" | "rejected" | "skipped" }`
- result: `{ "items": ReviewItem[] }` newest first, filtered by status if given.

`workspace/review/resolve`
- params: `{ id: string, action: "approve" | "reject" | "skip" }`
- validation: unknown id → `-32004`; already resolved → `-32602`
  (`"review item already resolved"`).
- `approve`: marks `approved`, then executes the proposal as a **normal turn**
  in its `threadId` (`turn/start` path, hence approval policy + ExecPolicy
  apply — red line 3). Read-only sandbox: allowed, because the turn path gates
  tools itself (no extra gate needed at resolve time).
- `reject` / `skip`: status recorded, nothing executed.
- result: `{ "item": ReviewItem }`.

### 1.3 Reusable threads

`workspace/threadTemplate/list` → `{ "templates": ThreadTemplate[] }`.

`workspace/threadTemplate/save`
- params: `{ id?: string, name: string, projectPath: string,
  systemPrompt?: string, firstPrompt?: string, worktree?: WorktreeSpec,
  model?: string }` → `{ "template": ThreadTemplate }`.
- validation mirrors automation: project must exist, `name` non-empty.

`workspace/threadTemplate/fork`
- params: `{ id: string, projectPath?: string }` → `{ "threadId": string }`.
- starts a new thread through the existing `thread/start` path with:
  `projectId` resolved from `projectPath` (or the template's `projectPath`),
  `cwd` = dedicated worktree path if `worktree.mode == "dedicated"` (created
  via `workspace/worktree/create`, `-32003` in read-only sandbox), and the
  template's `systemPrompt` / `firstPrompt` injected as the initial turn
  context; `model` passed through the same field `turn/start` accepts (when
  present).

### 1.4 Notifications

Emitted via `th_send_notification` (same channel as `thread/updated`,
consumed by `web/src/desktop/sources/hostBridge.ts` `listenHostEvents`, which
delivers `{ method, params }` into the Tauri `workspace-host-event` listener).

| Method | Params |
|---|---|
| `workspace/automation/heartbeat` | `{ nowMs: number, dueCount: number, runningCount: number }` |
| `workspace/automation/runUpdated` | `{ run: RunRecord }` |
| `workspace/review/updated` | `{ item: ReviewItem }` |

Heartbeat is emitted once per tick even when nothing is due (period
`automation.heartbeatIntervalMs`, default 30000 ms, clamp 5000…300000).

## 2. Data Schemas (exact)

Catalog files live in `$PICO_AGENT_HOME/desktop/` at mode 0600 (dir 0700),
written through `th_write_json_atomic` (tmp + rename), version `2`.

```jsonc
// automations.json
{ "version": 2, "automations": [{
  "id": "auto_…", "name": "…", "projectPath": "/abs/path",
  "schedule": { "kind": "cron"|"interval"|"once", "expr": "0 2 * * *", "tz": "system" },
  "prompt": "", "skills": [], "threadTemplateId": "",
  "worktree": { "mode": "project"|"dedicated", "name": "", "autoCleanup": true },
  "model": "", "enabled": true, "nextRunMs": 0, "lastRunMs": 0
}]}

// automation_runs.json
{ "version": 2, "runs": [{
  "id": "run_…", "automationId": "auto_…", "startedMs": 0, "finishedMs": 0,
  "status": "pending", "threadId": "", 
  "worktree": { "name": "", "removed": false },
  "summary": "", "error": ""
}]}

// review_queue.json
{ "version": 2, "items": [{
  "id": "review_…", "automationId": "auto_…", "runId": "run_…", "threadId": "",
  "title": "", "content": "", "createdMs": 0, "status": "pending", "resolvedMs": 0
}]}

// thread_templates.json
{ "version": 2, "templates": [{
  "id": "tpl_…", "name": "", "projectPath": "/abs/path",
  "systemPrompt": "", "firstPrompt": "",
  "worktree": { "mode": "project", "name": "" }, "model": "",
  "createdAtMs": 0
}]}
```

Version handling: new loaders accept `version == 2` (and treat `version == 1`
as legacy-empty, rewriting to 2 on next save); an unknown version logs a
catalog warning and backs the file up (`backup_corrupt_file`), leaving an
empty list. `APP_HOST_CATALOG_VERSION` stays `1` for the existing
projects/entries files; the new files use `AUTOMATION_CATALOG_VERSION 2` so
existing v1 loaders are untouched.

## 3. Scheduler Design

### 3.1 Schedule evaluation

- `kind: "interval"` — `expr` is a positive integer string of milliseconds,
  minimum 60000 (1 min), max 30 days. `nextRunMs = now + intervalMs`.
- `kind: "once"` — `expr` is an ISO-8601 UTC timestamp or epoch milliseconds.
  Due when `nowMs >= at && nextRunMs != 0`; after firing, `enabled` is set
  `false` and `nextRunMs = 0`.
- `kind: "cron"` — 5-field subset `minute hour dom month dow`:
  - supported field syntax: `*`, single integer, comma list (`1,3`), range
    (`1-5`), step (`*/5`, `1-10/2`).
  - names for month/dow (`JAN`…, `MON`…) **not** supported → `-32602`.
  - `tz` defaults `"system"`; any other value is rejected `-32602`
    (`"unsupported timezone"`) — no zone tables in c deps (see risk list).
  - due computation: from `nowMs` in local time, find the next timestamp whose
    `localtime_r` fields match all five fields; bounded search 366 days; if no
    match → `-32602` at save time (`"cron expression matches no time"`).

### 3.2 Tick loop and execution

- One scheduler thread inside the host, started in
  `pico_app_server_run_thread_host` after the idle-eviction thread, stopped on
  shutdown. Loop: `poll` on a condition variable with
  `min(heartbeatIntervalMs, nextDueInMs)` timeout (max sleep 5 s so shutdown
  is prompt).
- Each tick: lock `h->lock`, snapshot definitions whose `enabled &&
  nextRunMs && nowMs >= nextRunMs` (cap 16 per tick; the rest wait next tick,
  guaranteeing `dueCount` reflects reality), advance `nextRunMs` immediately
  (so a slow run cannot double-fire), unlock.
- Heartbeat emitted every `heartbeatIntervalMs` even with 0 due.
- Run execution (per started run): create the run record
  (`status: "pending"`) → spawn/start thread through the existing
  `thread/start` handler path or a small internal helper that reuses the same
  project/worktree/cwd validation → set `running` + `threadId` → submit prompt
  / skill instructions via the same machinery `turn/start` uses (a first turn
  with the automation's `prompt`, or `skills[]` as the turn's skill
  instructions) → when the turn completes (worker event hook), set
  `done`/`failed` + `summary` (truncated 500 chars, UTF-8-safe) + `finishedMs`,
  emit `runUpdated`.
- Review enqueue: if a run's final assistant output is non-empty and the
  automation's `worktree.autoCleanup` is `false`, or the output contains a
  review marker (`[review]` prefix), a `review_queue.json` item is created and
  `review/updated` emitted. Runs never auto-execute review content.
- On success with `autoCleanup == true` and no pending review item:
  remove the dedicated worktree (`workspace/worktree/remove` internal helper).
- Host restart: loaders mark any `running`/`pending` run found on disk as
  `skipped` with `error: "host restarted"` (except `pending` younger than 5 s);
  next-due is recomputed for every enabled definition; orphaned worktrees
  named `automation-*` with no live run are reaped on first tick.
- Run log rotation: `automation_runs.json` keeps the newest 500 entries;
  rotation happens on save (single-writer lock held).

## 4. State Machines

```
automation run:
  pending ──► running ──► done
                    │───► failed
  pending ──► cancelled   (automation removed while pending)
  running ──► cancelled   (host shutdown / explicit cancel)
  any ──► skipped         (host restart recovery)

review item:
  pending ──► approved (approve + turn start)
  pending ──► rejected
  pending ──► skipped
  (terminal states are immutable; re-resolve → -32602)

worktree:
  created ──► in-use ──► removed      (autoCleanup && done && no review)
                    └──► kept         (review pending / autoCleanup false)
  orphan (crash) ──► removed          (reaper on first tick)
```

## 5. File-Level Change Map

### C backend (`src/cli/app_server/host/`)

| File | Change |
|---|---|
| `thread_host_priv.h` | add `th_automation_t`, `th_run_t`, `th_review_t`, `th_template_t` structs + scheduler thread fields; declare new handlers |
| `thread_host_automations.c` *(new, ≤300 lines)* | scheduler tick thread, cron matcher, due computation, run state transitions, catalog save/load/rotate |
| `thread_host_automations_rpc.c` *(new, ≤300 lines)* | `workspace/automation/*`, `workspace/review/*`, `workspace/threadTemplate/*` handlers, validation, error codes |
| `thread_host_ext.c` | register the new methods in `th_dispatch_ext_request` |
| `thread_host_catalog_rpc.c` | `caps` `automations` → `true` (local host only) |
| `thread_host.c` | start/stop scheduler thread in `pico_app_server_run_thread_host`; hook worker turn-completion event → run outcome |
| `thread_host_worker.c` / `thread_host_turns.c` | expose a small internal completion callback for automation-initiated turns (no new execution path) |
| `thread_host_catalog.c` | helpers for new catalog files reuse `th_write_json_atomic` + `backup_corrupt_file` |
| `CMakeLists.txt` | picked up via existing `GLOB_RECURSE CONFIGURE_DEPENDS` (no edit needed) |

### Frontend (`web/src/desktop/`)

| File | Change |
|---|---|
| `ext/extTypes.ts` | add `AutomationDef`, `RunRecord`, `ReviewItem`, `ThreadTemplate`, `Schedule`, `WorktreeSpec` types + result wrappers |
| `ext/extSource.ts` | add `listAutomations`, `saveAutomation`, `removeAutomation`, `runAutomationNow`, `listAutomationRuns`, `listReviews`, `resolveReview`, `listThreadTemplates`, `saveThreadTemplate`, `forkThreadTemplate` wrappers over `hostRpc` |
| `ext/AutomationsView.tsx` *(new, ≤250 lines)* | automations view: definition list, create/edit form, run history, review queue panel, heartbeat status indicator/toggle |
| `ext/__tests__/automations.test.ts` *(new)* | vitest for extSource wrappers and review resolve flows |
| `model/normalize.ts` | `LOCAL_CAPABILITIES.automations` → `true`; `REMOTE_SERVE_CAPABILITIES` stays `false` |
| `shell/DesktopApp.tsx` | route `activeView === 'automations'` → `<AutomationsView onToast=… />` |
| `shell/SidebarStubPages.tsx` | remove the automations stub branch |
| `shell/DesktopSidebar.tsx` | the automations nav button already exists; enable/disable from `capabilities.automations` if not already |
| `sources/localHostSource.ts` | consume `workspace/automation/*` and `workspace/review/*` events in `onEvent` / reducer if needed for live updates |
| `store/desktopReducer.ts` | optional event-driven invalidation for automation/review lists |

### Tauri (`desktop/src-tauri/`)

No change required: `workspace-host-rpc` and `workspace-host-event` bridge
commands already forward arbitrary methods/params, and the host emits
notifications through `th_send_notification` (`hostBridge.ts` exposes them as
`HostEventPayload`).

## 6. Acceptance Criteria

1. **Persistence & caps**: `workspace/hostInfo` reports
   `capabilities.automations === true` for the local host; remote `serve`
   connection reports `false`.
2. **Automation CRUD**: `automation/save` creates, rejects malformed
   schedule/skills/project with `-32602`, updates by id, and survives host
   restart (re-read from `automations.json` mode 0600).
3. **Run lifecycle**: `automation/runNow` returns a `runId` and transitions
   `pending → running → done` in `automation_runs.json`; a failing run ends
   `failed` with `error` set.
4. **Scheduler**: a definition with `schedule.kind = "interval"` (e.g. 60 s)
   fires without `runNow`; `nextRunMs` advances and does not double-fire.
5. **Dedicated worktree gate**: in read-only sandbox, a run with
   `worktree.mode = "dedicated"` fails with `-32003`; after `done` with
   `autoCleanup = true` the worktree is removed and `worktree.removed = true`.
6. **Review queue**: a review item can be listed by status; `resolve approve`
   executes a turn through the approval/ExecPolicy-gated path; `reject`/`skip`
   do not execute; re-resolve returns `-32602`.
7. **Reusable threads**: `threadTemplate/fork` starts a thread and returns its
   `threadId`; template fields are applied.
8. **Heartbeat**: `workspace/automation/heartbeat` notifications are emitted on
   each tick with `nowMs`, `dueCount`, `runningCount`; frontend receives them
   via `listenHostEvents`.
9. **Crash recovery**: after killing and restarting the host, a run recorded
   `running` becomes `skipped`; orphan `automation-*` worktrees are reaped.
10. **Frontend**: `AutomationsView` renders the list, runs, review queue, and
    heartbeat indicator; `cd web && npm run build` passes (tsc clean).
11. **Regression**: `./scripts/vibe.sh web`, `./tests/e2e/verify_app_server.sh`
    pass; existing host RPC behavior and catalog v1 files are untouched.

## 7. Security Red-Line Conformance

| Architecture red line | Design mechanism |
|---|---|
| Runs execute only via existing worker pipeline | Run submission reuses `turn/start` internals; scheduler adds only due-time evaluation and state bookkeeping |
| No policy loosening | Automation save validates/enumerates skills but never modifies sandbox/approval/policy; effective policy resolution happens per-thread as today |
| Catalog carries no secrets | Schemas have no credential fields; prompts/skill names validated; summaries truncated and UTF-8-safe |
| Review content untrusted | `resolve approve` re-enters as a normal gated turn; UI renders text as data (Markdown-escaped); no auto-apply path |
| Dedicated worktrees respect sandbox | `-32003` gate on create when read-only; auto-cleanup only on `done`; orphan reaper name-matched |
| Notifications leak nothing | Heartbeat carries counters only; `runUpdated` carries the truncated public run record |

## 8. Open Questions (for user decision)

1. **Skill-selection precedence**: when multiple sources are present, the design
   allows exactly one of `prompt` / `skills` / `threadTemplateId`; should
   combined prompt+skill runs be supported in a follow-up phase instead?
2. **Review queue trigger**: the design enqueues review items when
   `autoCleanup == false` or the output starts with `[review]`. Is this marker
   convention acceptable, or should a dedicated `reviewOn.auto` boolean be on
   `AutomationDef`?
