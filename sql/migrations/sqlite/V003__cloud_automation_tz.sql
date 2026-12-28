-- V003: Cloud automation timezone support.
--
-- Adds a per-definition IANA timezone so cron expressions evaluate in the
-- user's timezone instead of the server's local clock (RFC open question #1,
-- docs/design/2026-12-28-cloud-automation-scheduler-rfc.md). NULL/"system"
-- keeps the historical behavior (server-local time). Append-only chain:
-- never modify earlier migrations.

ALTER TABLE cloud_automation ADD COLUMN tz TEXT NOT NULL DEFAULT 'system';