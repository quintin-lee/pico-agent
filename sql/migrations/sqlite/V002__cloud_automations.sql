-- V002: Cloud (server-side) automations.
--
-- Persistent scheduler state for automations that run on `serve` itself
-- instead of the desktop thread host (see
-- docs/design/2026-12-28-cloud-automation-scheduler-rfc.md). Append-only
-- chain: never modify this file once merged.

CREATE TABLE IF NOT EXISTS cloud_automation (
    id            TEXT PRIMARY KEY,
    user_id       INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    name          TEXT NOT NULL,
    prompt        TEXT NOT NULL,
    schedule_kind TEXT NOT NULL CHECK (schedule_kind IN ('interval', 'cron')),
    schedule_expr TEXT NOT NULL,
    model         TEXT,
    provider      TEXT,
    enabled       INTEGER NOT NULL DEFAULT 1,
    last_run_at   INTEGER NOT NULL DEFAULT 0,
    next_run_at   INTEGER NOT NULL DEFAULT 0,
    created_at    INTEGER NOT NULL,
    updated_at    INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_cloud_automation_due
    ON cloud_automation (enabled, next_run_at);

CREATE INDEX IF NOT EXISTS idx_cloud_automation_user
    ON cloud_automation (user_id);

CREATE TABLE IF NOT EXISTS cloud_automation_run (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    automation_id TEXT NOT NULL,
    user_id       INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    session_id    INTEGER,
    status        TEXT NOT NULL CHECK (status IN ('pending', 'running', 'done', 'failed', 'skipped')),
    error         TEXT,
    started_at    INTEGER NOT NULL,
    finished_at   INTEGER
);

CREATE INDEX IF NOT EXISTS idx_cloud_automation_run_automation
    ON cloud_automation_run (automation_id, started_at DESC);

CREATE INDEX IF NOT EXISTS idx_cloud_automation_run_user
    ON cloud_automation_run (user_id, started_at DESC);