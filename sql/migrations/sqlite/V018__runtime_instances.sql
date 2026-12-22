-- V069: Runtime backend instance lease registry for single-instance multi-replica detection

CREATE TABLE IF NOT EXISTS runtime_instances (
    instance_id   TEXT PRIMARY KEY,
    hostname      TEXT NOT NULL DEFAULT '',
    pid           INTEGER NOT NULL DEFAULT 0,
    started_at    INTEGER NOT NULL,
    heartbeat_at  INTEGER NOT NULL,
    expires_at    INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_runtime_instances_expires
    ON runtime_instances(expires_at);
