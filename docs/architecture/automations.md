# Phase 4 — Automations & Background Work (Architecture)

Companion to the desktop thread-host architecture (Phases 1–3 merged to
master; the original design spec was never committed — this doc covers
sub-project 4).

## Goals / Scope Boundaries

Phase 4 adds **local** background work to the desktop thread host:

| In scope | Out of scope (later phases) |
|---|---|
| Scheduler: cron/interval expressions + one-shot, local clock only | Cloud / remote tasks (Phase 7) |
| Scheduled runs: prompt and/or skill, in project workdir or dedicated worktree | SSH / devbox threads (Phase 5/6) |
| Run records (status, result summary, link to thread) | Computer use |
| Review queue: AI-authored proposals for approve/reject/skip | |
| Reusable threads: template threads forked per run | |
| Heartbeat notifications: host tick + run completion, SSE to UI | |

Acceptance: scheduler survives host restart (definitions persisted); runs execute
through the existing worker + ExecPolicy; review queue entries are untrusted AI
output and never auto-executed; no new sandbox/policy weakening; frontend
`automations` view is live (no longer a stub).

## Architecture Overview

- **Scheduler lives in the C thread host** (`src/cli/app_server/host/`), not in
  the Tauri shell. Rationale: runs must spawn workers (`thread/start` +
  `turn/start` + optional skill prompt) through the same per-thread worker
  lifecycle, session dir/flock, and approval channels as interactive threads;
  Tauri stays a thin bridge. A dedicated scheduler tick thread inside the host
  evaluates due definitions and issues the same RPCs the UI would.
- **Host restart**: definitions persist in the host catalog; on startup the
  scheduler recomputes the next-due time for every definition (no in-memory
  state is authoritative).
- **Dedicated worktrees**: runs with `worktree.mode = "dedicated"` create a
  named worktree (`workspace/worktree/create`, error -32003 when the effective
  sandbox is read-only), execute in its path, and on `autoCleanup=true` the
  host removes it (`workspace/worktree/remove`) after a successful run that has
  no pending review entry. Worktree names are deterministic:
  `automation-<defId>-<runId>`.
- **Heartbeats** are host-lifecycle events emitted to the client connection
  (`th_send_notification`), not persisted; run-completion notifications reuse
  the same channel.

## Data Model (catalog files under `$PICO_AGENT_HOME/desktop/`, 0600, v2)

All files keep the `{ "version": 2, ... }` envelope and existing atomic
write + `*.backup` / `.lock` conventions from `thread_host_catalog.c`.

```jsonc
// automations.json — scheduler definitions
{
  "version": 2,
  "automations": [
    {
      "id": "auto_<uuid>",
      "name": "Nightly test triage",
      "projectPath": "/path/to/repo",
      "schedule": { "kind": "cron" | "interval" | "once",
                    "expr": "0 2 * * *",   // cron, interval ms, or ISO time
                    "tz": "system" },
      "prompt": "optional inline prompt",
      "skills": ["optional skill names"],
      "threadTemplateId": "tpl_<uuid>",    // reusable-thread template
      "worktree": { "mode": "project" | "dedicated",
                    "name": "auto-nightly",
                    "autoCleanup": true },
      "model": "optional model override",
      "enabled": true,
      "nextRunMs": 0,
      "lastRunMs": 0,
    }
  ]
}

// automation_runs.json — one entry per run, capped (keep last 500, rotate)
{
  "version": 2,
  "runs": [
    {
      "id": "run_<uuid>",
      "automationId": "auto_...",
      "startedMs": 0, "finishedMs": 0,
      "status": "pending" | "running" | "done" | "failed" | "skipped" | "cancelled",
      "threadId": "sess-..." ,            // session/thread the run executed in
      "worktree": { "name": "...", "removed": false },
      "summary": "short result summary (truncated 500 chars, UTF-8 safe)",
      "error": ""
    }
  ]
}

// review_queue.json
{
  "version": 2,
  "items": [
    {
      "id": "review_<uuid>",
      "automationId": "auto_...",
      "runId": "run_...",
      "threadId": "sess-...",
      "title": "...",
      "content": "AI-authored proposal text (untrusted)",
      "createdMs": 0,
      "status": "pending" | "approved" | "rejected" | "skipped",
      "resolvedMs": 0
    }
  ]
}

// thread_templates.json — reusable threads
{
  "version": 2,
  "templates": [
    {
      "id": "tpl_<uuid>",
      "name": "Test-fix triage",
      "projectPath": "/path/to/repo",
      "systemPrompt": "...",
      "firstPrompt": "...",
      "worktree": { "mode": "project", "name": null },
      "model": null,
      "createdAtMs": 0
    }
  ]
}
```

Migration: `th_catalog_load` already rejects unsupported versions; the loader
bumps accepted major version 1 → 2 for the new files, and old files that lack
the new keys load with empty arrays (additive, no rewrite of existing data).

## RPC & Event Surface

New host methods (dispatched in `thread_host_ext.c`, prefix `workspace/`):

| Method | Params | Result / notes |
|---|---|---|
| `workspace/automation/list` | `{}` | `{ items: AutomationDef[] }` |
| `workspace/automation/save` | def | `{ id }`; validates schedule expr, skills existence, project path |
| `workspace/automation/remove` | `{ id }` | cancels pending scheduler entry |
| `workspace/automation/runNow` | `{ id }` | triggers a run outside schedule |
| `workspace/automation/runList` | `{ automationId? }` | `{ items: RunRecord[] }` |
| `workspace/review/list` | `{ status? }` | queue entries |
| `workspace/review/resolve` | `{ id, action }` | approve/reject/skip; approve runs the proposal via a normal turn in its thread (ExecPolicy applies) |
| `workspace/threadTemplate/save` / `list` / `fork` | — | `fork` creates a new session from the template (same path as `thread/fork`) |

Notifications (host → client, same `th_send_notification` channel):

- `workspace/automation/heartbeat` `{ nowMs, dueCount, runningCount }` (host
  tick, default 30 s, configurable via settings).
- `workspace/automation/runUpdated` `{ run }` on every status transition.
- `workspace/review/updated` `{ item }` on enqueue/resolve.

Capabilities: `workspace/hostInfo` caps flip `automations: true` (only in the
local thread-host connection; remote `serve` connections keep `false` —
scheduler is host-local by design).

Frontend sync points: `web/src/api/types.ts` (capability + new result types),
`web/src/desktop/model/normalize.ts` (drop the hard-coded `automations: false`
fallback for the local source), `web/src/desktop/shell/SidebarStubPages.tsx`
(automations view → real list/runs/review/heartbeat panels).

## Security Red Lines

1. Runs execute **only** through the existing worker pipeline: same sandbox /
   approval / ExecPolicy resolution as `turn/start`; the scheduler adds no new
   execution path and never clamps policy looser (catalog clamp rules apply).
2. `automations.json` may not carry secrets; prompts/skills are validated the
   same way as interactive turns (skill names must exist in
   `workspace/skills/list`).
3. Review-queue content is untrusted AI output: `review/resolve` approve
   re-enters as a normal turn (tool calls gated by approval + ExecPolicy); the
   UI renders it as data (no auto-apply, no HTML injection — Markdown escape
   in the UI layer).
4. Dedicated worktrees respect the read-only sandbox gate (existing -32003
   behavior); auto-cleanup only on `done` runs; orphaned worktrees from host
   crash are reaped at next scheduler tick (name match `automation-*`).
5. Heartbeat/run notifications carry no secrets or full tool output; summaries
   are truncated, UTF-8-safe, and written under the catalog's 0600 permissions.

## Risks

- **Host tick vs worker load**: scheduler tick must be cheap (due-list scan
  only); run spawn reuses worker start with the existing 5 s stop-timeout and
  idle-eviction (300 s) rules.
- **Catalog contention**: all four new files share the catalog lock;
  save/load paths stay single-writer per process; rotation of
  `automation_runs.json` happens on save, not per-run append.
- **Time source**: `th_now_ms` is the only clock; cron evaluation uses host
  local TZ unless `schedule.tz` names an IANA zone (libcsilk has no zone
  tables → `tz` defaults to `system`, explicit zones validated and rejected
  with -32602 if unsupported).
- **Restart mid-run**: runs are marked `skipped` (crash) if found `running`
  with a dead thread id at load; dedicated worktrees left behind are reaped.

## Verification

- Unit: cron/interval/once due-date math; catalog v2 load/migrate/rotate.
- E2E (`tests/e2e/verify_app_server.sh` extension): save def → `runNow` →
  run transitions pending→running→done in `automation_runs.json`; review item
  approve executes a turn under approval; restart host → due schedule
  recomputed; read-only sandbox blocks dedicated worktree create with -32003.
- Frontend: `npm run build` (incl. tsc) — automations view renders list/runs/
  review/heartbeat; capability gating hides it on remote-only connections.
- `./scripts/vibe.sh web` + `./tests/e2e/verify_app_server.sh` both green.
