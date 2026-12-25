# Phase 4 — Automations & Background Work (Task Split)

Implementation plan derived from `docs/design/automations.md` (schemas, RPC
contracts, acceptance criteria) and `docs/architecture/automations.md`
(red lines). Batches are dependency-ordered: a batch may only start after all
previous batches are merged. Within a batch, task file ownership is mutually
exclusive.

---

## Batch 1 — Host scheduler + automation CRUD (C backend foundation)

**Task A (backend): automation core + scheduler + CRUD RPCs**

Owns:
- `src/cli/app_server/host/thread_host_priv.h` *(append only: automation/run/
  review/template structs, scheduler thread fields, new handler declarations;
  without touching existing struct field ordering)*
- `src/cli/app_server/host/thread_host_automations.c` *(new)*
- `src/cli/app_server/host/thread_host_automations_rpc.c` *(new)*
- `src/cli/app_server/host/thread_host_ext.c` *(register new RPC methods only)*
- `src/cli/app_server/host/thread_host_catalog_rpc.c` *(caps `automations` →
  `true` for local host)*
- `src/cli/app_server/host/thread_host.c` *(start/stop scheduler thread next
  to `idle_thread`; shutdown broadcast)*
- `src/cli/app_server/host/thread_host_worker.c` *(run-completion hook:
  detect `turn/done` for automation-started turns)*

Deliverables:
- `thread_host_automations.c`: catalog file load/save (`automations.json`,
  `automation_runs.json`, `review_queue.json`, `thread_templates.json`, version
  2, `th_write_json_atomic`), tick loop (condvar, `min(heartbeatInterval,
  nextDue)` wait, ≤5 s wake), cron 5-field matcher, due computation,
  run state transitions, run-log rotation (≤500), restart recovery
  (`running`→`skipped`, orphan `automation-*` worktree reap), heartbeat
  emission.
- `thread_host_automations_rpc.c`: handlers for
  `workspace/automation/{list,save,remove,runNow,runList}`,
  `workspace/review/{list,resolve}`, `workspace/threadTemplate/{list,save,fork}`
  with `-32602`/`-32003`/`-32004`/`-32000` error semantics exactly as in design.
- `workspace/hostInfo` caps opens with `automations: true`; **remote `serve`
  connection stays false** (verified by unchanged `normalize.ts` remote caps in
  a later batch).
- Skill validation: each `skills[]` name resolved via the existing skills
  discovery (`thread_host_skills.c`); unknown → `-32602`.
- Dedicated worktree runs: call the existing worktree path
  (`coding_worktree_create`/`coding_worktree_remove` via host helpers), respect
  `AI_SANDBOX_READ_ONLY` → `-32003`.

Acceptance hooks: design doc §6 items 1, 2, 3, 4, 5, 6, 7, 8, 9 exercised by
the E2E extension in Batch 3.

---

## Batch 2 — Automations UI (frontend) + frontend capability

**Task B (frontend): Automations view, ext types/source, capability flip**

Owns:
- `web/src/desktop/ext/extTypes.ts` *(append types only)*
- `web/src/desktop/ext/extSource.ts` *(append wrapper methods only)*
- `web/src/desktop/ext/AutomationsView.tsx` *(new, ≤250 lines)*
- `web/src/desktop/ext/__tests__/automations.test.ts` *(new)*
- `web/src/desktop/model/normalize.ts` *(LOCAL_CAPABILITIES.automations:
  true; REMOTE_SERVE_CAPABILITIES.automations stays false)*
- `web/src/desktop/shell/DesktopApp.tsx` *(route `activeView ===
  'automations'` → `<AutomationsView onToast={pushToast} />`)*
- `web/src/desktop/shell/SidebarStubPages.tsx` *(remove automations stub)*

Deliverables:
- `AutomationsView`: list of definitions (name, schedule summary, enabled
  toggle), create/edit panel (name, project select, schedule kind+expr, prompt
  or skills or thread template, worktree mode + autoCleanup), run history per
  automation (`runList`), review queue panel (pending items with approve /
  reject / skip buttons calling `review/resolve`), heartbeat status indicator
  driven by `workspace/automation/heartbeat` events.
- `extSource.ts`: `listAutomations`, `saveAutomation`, `removeAutomation`,
  `runAutomationNow`, `listAutomationRuns`, `listReviews`, `resolveReview`,
  `listThreadTemplates`, `saveThreadTemplate`, `forkThreadTemplate` — each one
  thin `hostRpc` call, mirrored return-shape checks.
- Live updates: subscribe `workspace/automation/runUpdated` and
  `workspace/review/updated` via existing `subscribeHostEvents` → refresh
  lists (no global reducer churn required; component local state is fine).
- Remote-capability guard: Automations nav/view hidden or disabled when
  `capabilities.automations` is false.

Acceptance hooks: design doc §6 item 10, plus regressions in §6 item 11.

---

## Batch 3 — Verification coverage (E2E + unit)

**Task C (tests): app-server E2E extension + unit tests**

Owns:
- `tests/e2e/verify_app_server.sh` *(append Phase 4 section; keep existing
  assertions intact)*
- `tests/unit/` new unit test file(s) for cron/due math if a testable seam
  exists in `thread_host_automations.c` (e.g. `tests/unit/test_automation_cron.c`
  if the build pattern allows direct linking; otherwise cover cron via E2E
  cases in `verify_app_server.sh`)

Deliverables:
- E2E: save automation → `runNow` → run in `automation_runs.json` reaches
  `done`; interval schedule auto-fires; read-only sandbox dedicated worktree
  fails `-32003`; review list + resolve approve/reject + re-resolve `-32602`;
  threadTemplate fork returns threadId; heartbeat notification observed;
  restart host → `running` run becomes `skipped`; catalog files mode `0600`.
- Unit: cron matcher cases (`*/5`, ranges, lists, invalid expr `-32602`),
  interval/once due computation, restart recovery transition.

Acceptance hooks: design doc §6 items 1–9, 11.

---

## Batch 4 — Review fixes (contingent)

**Task D (contingent): fix blocking findings**

Owns: whatever files the code-review stage identifies; no overlap with
in-flight batches.

---

## Dependency / ownership matrix

| Batch | Depends on | Files (mutually exclusive within batch) |
|---|---|---|
| 1 | design merged | `thread_host_priv.h`, `thread_host_automations*.c`, `thread_host_ext.c`, `thread_host_catalog_rpc.c`, `thread_host.c`, `thread_host_worker.c` |
| 2 | Batch 1 merged (RPC names frozen) | `ext/extTypes.ts`, `ext/extSource.ts`, `ext/AutomationsView.tsx`, `ext/__tests__/automations.test.ts`, `model/normalize.ts`, `shell/DesktopApp.tsx`, `shell/SidebarStubPages.tsx` |
| 3 | Batches 1 & 2 merged | `tests/e2e/verify_app_server.sh`, new unit test files |
| 4 | code-review | per findings |

Notes for the implementer:
- `CMakeLists.txt` uses `GLOB_RECURSE CONFIGURE_DEPENDS`, so new `.c` files
  are picked up without CMake edits.
- All catalog writes go through `th_write_json_atomic`; permissions: dir
  `0700`, files `0600` (reuse the existing catalog helpers, do not duplicate).
- No new execution path: automation turns must go through the existing
  `turn/start` semantics (approval + ExecPolicy). The scheduler only computes
  due times and records state.
- Batch 1 keeps `thread_host_automations.c` and
  `thread_host_automations_rpc.c` each ≤ 300 lines (soft warning); split
  further only if a file would exceed 500 lines (mandatory).
- Do not touch `sql/migrations/sqlite/V001__baseline.sql`, `web/dist/`, or
  `desktop/src-tauri/` (no change needed there; the bridge already forwards
  arbitrary host RPC methods and events).
