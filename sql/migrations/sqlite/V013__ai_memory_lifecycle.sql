-- V053: AI 长期记忆生命周期扩展与向量同步 Outbox 队列 (SQLite)

ALTER TABLE ai_user_memories ADD COLUMN status TEXT NOT NULL DEFAULT 'active';
ALTER TABLE ai_user_memories ADD COLUMN locked INTEGER NOT NULL DEFAULT 0;
ALTER TABLE ai_user_memories ADD COLUMN expires_at TEXT;
ALTER TABLE ai_user_memories ADD COLUMN source_session_id INTEGER NOT NULL DEFAULT 0;
ALTER TABLE ai_user_memories ADD COLUMN hit_count INTEGER NOT NULL DEFAULT 0;
ALTER TABLE ai_user_memories ADD COLUMN last_hit_at TEXT;
ALTER TABLE ai_user_memories ADD COLUMN embedding_model TEXT NOT NULL DEFAULT '';
ALTER TABLE ai_user_memories ADD COLUMN embedding_dim INTEGER NOT NULL DEFAULT 0;

CREATE INDEX IF NOT EXISTS idx_ai_user_memories_status_exp
    ON ai_user_memories(user_id, status, enabled, pinned, updated_at);

CREATE TABLE IF NOT EXISTS ai_memory_sync_outbox (
    id           INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id      INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    memory_id    INTEGER NOT NULL DEFAULT 0,
    op           TEXT NOT NULL CHECK (op IN ('upsert', 'delete', 'purge_user')),
    payload_json TEXT NOT NULL DEFAULT '',
    attempts     INTEGER NOT NULL DEFAULT 0,
    last_error   TEXT NOT NULL DEFAULT '',
    created_at   TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
    updated_at   TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP
);

CREATE INDEX IF NOT EXISTS idx_ai_memory_outbox_pending
    ON ai_memory_sync_outbox(attempts, id);

CREATE INDEX IF NOT EXISTS idx_ai_memory_outbox_user
    ON ai_memory_sync_outbox(user_id);
