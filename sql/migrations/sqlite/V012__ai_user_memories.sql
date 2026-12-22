-- V012: 长期记忆（从 Minefolio V044 裁剪，移除财务预算表）
CREATE TABLE IF NOT EXISTS ai_user_memories (
    id         INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id    INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    ledger_id  INTEGER NOT NULL DEFAULT 0,
    kind       TEXT NOT NULL CHECK (kind IN ('profile', 'preference', 'rule', 'fact')),
    memory_key TEXT NOT NULL,
    title      TEXT NOT NULL DEFAULT '',
    content    TEXT NOT NULL,
    source     TEXT NOT NULL DEFAULT 'user' CHECK (source IN ('user', 'ai')),
    pinned     INTEGER NOT NULL DEFAULT 0,
    enabled    INTEGER NOT NULL DEFAULT 1,
    created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
    updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
    UNIQUE(user_id, ledger_id, memory_key)
);

CREATE INDEX IF NOT EXISTS idx_ai_user_memories_lookup
    ON ai_user_memories(user_id, ledger_id, enabled, pinned, updated_at);
