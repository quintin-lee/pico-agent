-- V020: remove legacy finance ledger_id scope and default finance category

-- Rebuild ai_user_memories: drop ledger_id and its dependent UNIQUE/indexes
CREATE TABLE ai_user_memories_v20 (
    id                 INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id            INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    kind               TEXT NOT NULL CHECK (kind IN ('profile', 'preference', 'rule', 'fact')),
    memory_key         TEXT NOT NULL,
    title              TEXT NOT NULL DEFAULT '',
    content            TEXT NOT NULL,
    source             TEXT NOT NULL DEFAULT 'user' CHECK (source IN ('user', 'ai')),
    pinned             INTEGER NOT NULL DEFAULT 0,
    enabled            INTEGER NOT NULL DEFAULT 1,
    created_at         TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
    updated_at         TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
    status             TEXT NOT NULL DEFAULT 'active',
    locked             INTEGER NOT NULL DEFAULT 0,
    expires_at         TEXT,
    source_session_id  INTEGER NOT NULL DEFAULT 0,
    hit_count          INTEGER NOT NULL DEFAULT 0,
    last_hit_at        TEXT,
    embedding_model    TEXT NOT NULL DEFAULT '',
    embedding_dim      INTEGER NOT NULL DEFAULT 0,
    linked_entity_type TEXT NOT NULL DEFAULT '',
    linked_entity_id   INTEGER NOT NULL DEFAULT 0,
    stale_reason       TEXT NOT NULL DEFAULT '',
    archive_reason     TEXT NOT NULL DEFAULT '',
    merged_into_id     INTEGER NOT NULL DEFAULT 0,
    UNIQUE(user_id, memory_key)
);

INSERT OR IGNORE INTO ai_user_memories_v20 (
    id, user_id, kind, memory_key, title, content, source, pinned, enabled,
    created_at, updated_at, status, locked, expires_at, source_session_id,
    hit_count, last_hit_at, embedding_model, embedding_dim, linked_entity_type,
    linked_entity_id, stale_reason, archive_reason, merged_into_id)
SELECT
    id, user_id, kind, memory_key, title, content, source, pinned, enabled,
    created_at, updated_at, status, locked, expires_at, source_session_id,
    hit_count, last_hit_at, embedding_model, embedding_dim, linked_entity_type,
    linked_entity_id, stale_reason, archive_reason, merged_into_id
FROM ai_user_memories;

DROP TABLE ai_user_memories;
ALTER TABLE ai_user_memories_v20 RENAME TO ai_user_memories;

CREATE INDEX IF NOT EXISTS idx_ai_user_memories_lookup
    ON ai_user_memories(user_id, enabled, pinned, updated_at);
CREATE INDEX IF NOT EXISTS idx_ai_user_memories_status_exp
    ON ai_user_memories(user_id, status, enabled, pinned, updated_at);

-- Rebuild async_tasks: drop ledger_id
CREATE TABLE async_tasks_v20 (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id       INTEGER NOT NULL,
    task_type     TEXT NOT NULL,
    status        TEXT NOT NULL CHECK(status IN ('pending', 'running', 'completed', 'failed')),
    progress      INTEGER NOT NULL DEFAULT 0,
    message       TEXT NOT NULL DEFAULT '',
    result_json   TEXT NOT NULL DEFAULT '',
    error_message TEXT NOT NULL DEFAULT '',
    dedupe_key    TEXT NOT NULL DEFAULT '',
    created_at    TEXT DEFAULT CURRENT_TIMESTAMP,
    started_at    TEXT DEFAULT '',
    completed_at  TEXT DEFAULT '',
    updated_at    TEXT DEFAULT CURRENT_TIMESTAMP
);

INSERT INTO async_tasks_v20 (
    id, user_id, task_type, status, progress, message, result_json,
    error_message, dedupe_key, created_at, started_at, completed_at, updated_at)
SELECT
    id, user_id, task_type, status, progress, message, result_json,
    error_message, dedupe_key, created_at, started_at, completed_at, updated_at
FROM async_tasks;

DROP TABLE async_tasks;
ALTER TABLE async_tasks_v20 RENAME TO async_tasks;

CREATE INDEX IF NOT EXISTS idx_async_tasks_user_status
    ON async_tasks(user_id, status, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_async_tasks_dedupe
    ON async_tasks(user_id, dedupe_key, status);

-- Rebuild ai_skills: change default category from finance to general
CREATE TABLE ai_skills_v20 (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    name TEXT NOT NULL,
    description TEXT NOT NULL,
    license TEXT,
    compatibility TEXT,
    category TEXT NOT NULL DEFAULT 'general',
    tags TEXT,
    enabled INTEGER NOT NULL DEFAULT 1,
    instructions_l2 TEXT NOT NULL,
    backend TEXT NOT NULL DEFAULT 'local' CHECK (backend IN ('local', 'remote')),
    exec_root TEXT,
    exec_path TEXT,
    exec_args TEXT,
    exec_env TEXT,
    timeout_ms INTEGER NOT NULL DEFAULT 30000,
    max_output_bytes INTEGER NOT NULL DEFAULT 65536,
    is_builtin INTEGER NOT NULL DEFAULT 0,
    created_at TEXT NOT NULL DEFAULT (datetime('now')),
    updated_at TEXT NOT NULL DEFAULT (datetime('now')),
    UNIQUE (user_id, name)
);

INSERT INTO ai_skills_v20 (
    id, user_id, name, description, license, compatibility, category, tags,
    enabled, instructions_l2, backend, exec_root, exec_path, exec_args, exec_env,
    timeout_ms, max_output_bytes, is_builtin, created_at, updated_at)
SELECT
    id, user_id, name, description, license, compatibility, category, tags,
    enabled, instructions_l2, backend, exec_root, exec_path, exec_args, exec_env,
    timeout_ms, max_output_bytes, is_builtin, created_at, updated_at
FROM ai_skills;

DROP TABLE ai_skills;
ALTER TABLE ai_skills_v20 RENAME TO ai_skills;

CREATE INDEX IF NOT EXISTS idx_ai_skills_user_enabled ON ai_skills(user_id, enabled);
CREATE INDEX IF NOT EXISTS idx_ai_skills_category ON ai_skills(user_id, category);
