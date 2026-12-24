#pragma once

static const char k_legacy_rebuild_memories_sql[] =
    "CREATE TABLE ai_user_memories_v21 ("
    "    id                 INTEGER PRIMARY KEY AUTOINCREMENT,"
    "    user_id            INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,"
    "    kind               TEXT NOT NULL CHECK (kind IN ('profile', 'preference', 'rule', 'fact')),"
    "    memory_key         TEXT NOT NULL,"
    "    title              TEXT NOT NULL DEFAULT '',"
    "    content            TEXT NOT NULL,"
    "    source             TEXT NOT NULL DEFAULT 'user' CHECK (source IN ('user', 'ai')),"
    "    pinned             INTEGER NOT NULL DEFAULT 0,"
    "    enabled            INTEGER NOT NULL DEFAULT 1,"
    "    created_at         TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
    "    updated_at         TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,"
    "    status             TEXT NOT NULL DEFAULT 'active',"
    "    locked             INTEGER NOT NULL DEFAULT 0,"
    "    expires_at         TEXT,"
    "    source_session_id  INTEGER NOT NULL DEFAULT 0,"
    "    hit_count          INTEGER NOT NULL DEFAULT 0,"
    "    last_hit_at        TEXT,"
    "    embedding_model    TEXT NOT NULL DEFAULT '',"
    "    embedding_dim      INTEGER NOT NULL DEFAULT 0,"
    "    linked_entity_type TEXT NOT NULL DEFAULT '',"
    "    linked_entity_id   INTEGER NOT NULL DEFAULT 0,"
    "    stale_reason       TEXT NOT NULL DEFAULT '',"
    "    archive_reason     TEXT NOT NULL DEFAULT '',"
    "    merged_into_id     INTEGER NOT NULL DEFAULT 0,"
    "    UNIQUE(user_id, memory_key)"
    ");"
    "INSERT OR IGNORE INTO ai_user_memories_v21 ("
    "    id, user_id, kind, memory_key, title, content, source, pinned, enabled,"
    "    created_at, updated_at, status, locked, expires_at, source_session_id,"
    "    hit_count, last_hit_at, embedding_model, embedding_dim, linked_entity_type,"
    "    linked_entity_id, stale_reason, archive_reason, merged_into_id)"
    "SELECT"
    "    id, user_id, kind, memory_key, title, content, source, pinned, enabled,"
    "    created_at, updated_at, status, locked, expires_at, source_session_id,"
    "    hit_count, last_hit_at, embedding_model, embedding_dim, linked_entity_type,"
    "    linked_entity_id, stale_reason, archive_reason, merged_into_id"
    " FROM ai_user_memories"
    " ORDER BY enabled DESC, pinned DESC, updated_at DESC, id DESC;"
    "DROP TABLE ai_user_memories;"
    "ALTER TABLE ai_user_memories_v21 RENAME TO ai_user_memories;"
    "CREATE INDEX IF NOT EXISTS idx_ai_user_memories_lookup"
    "    ON ai_user_memories(user_id, enabled, pinned, updated_at);"
    "CREATE INDEX IF NOT EXISTS idx_ai_user_memories_status_exp"
    "    ON ai_user_memories(user_id, status, enabled, pinned, updated_at);";

static const char k_legacy_rebuild_tasks_sql[] =
    "CREATE TABLE async_tasks_v21 ("
    "    id            INTEGER PRIMARY KEY AUTOINCREMENT,"
    "    user_id       INTEGER NOT NULL,"
    "    task_type     TEXT NOT NULL,"
    "    status        TEXT NOT NULL CHECK(status IN ('pending', 'running', 'completed', 'failed')),"
    "    progress      INTEGER NOT NULL DEFAULT 0,"
    "    message       TEXT NOT NULL DEFAULT '',"
    "    result_json   TEXT NOT NULL DEFAULT '',"
    "    error_message TEXT NOT NULL DEFAULT '',"
    "    dedupe_key    TEXT NOT NULL DEFAULT '',"
    "    created_at    TEXT DEFAULT CURRENT_TIMESTAMP,"
    "    started_at    TEXT DEFAULT '',"
    "    completed_at  TEXT DEFAULT '',"
    "    updated_at    TEXT DEFAULT CURRENT_TIMESTAMP"
    ");"
    "INSERT INTO async_tasks_v21 ("
    "    id, user_id, task_type, status, progress, message, result_json,"
    "    error_message, dedupe_key, created_at, started_at, completed_at, updated_at)"
    "SELECT"
    "    id, user_id, task_type, status, progress, message, result_json,"
    "    error_message, dedupe_key, created_at, started_at, completed_at, updated_at"
    " FROM async_tasks;"
    "DROP TABLE async_tasks;"
    "ALTER TABLE async_tasks_v21 RENAME TO async_tasks;"
    "CREATE INDEX IF NOT EXISTS idx_async_tasks_user_status"
    "    ON async_tasks(user_id, status, created_at DESC);"
    "CREATE INDEX IF NOT EXISTS idx_async_tasks_dedupe"
    "    ON async_tasks(user_id, dedupe_key, status);";

static const char k_legacy_rebuild_skills_sql[] =
    "CREATE TABLE ai_skills_v21 ("
    "    id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "    user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,"
    "    name TEXT NOT NULL,"
    "    description TEXT NOT NULL,"
    "    license TEXT,"
    "    compatibility TEXT,"
    "    category TEXT NOT NULL DEFAULT 'general',"
    "    tags TEXT,"
    "    enabled INTEGER NOT NULL DEFAULT 1,"
    "    instructions_l2 TEXT NOT NULL,"
    "    backend TEXT NOT NULL DEFAULT 'local' CHECK (backend IN ('local', 'remote')),"
    "    exec_root TEXT,"
    "    exec_path TEXT,"
    "    exec_args TEXT,"
    "    exec_env TEXT,"
    "    timeout_ms INTEGER NOT NULL DEFAULT 30000,"
    "    max_output_bytes INTEGER NOT NULL DEFAULT 65536,"
    "    is_builtin INTEGER NOT NULL DEFAULT 0,"
    "    created_at TEXT NOT NULL DEFAULT (datetime('now')),"
    "    updated_at TEXT NOT NULL DEFAULT (datetime('now')),"
    "    UNIQUE (user_id, name)"
    ");"
    "INSERT INTO ai_skills_v21 ("
    "    id, user_id, name, description, license, compatibility, category, tags,"
    "    enabled, instructions_l2, backend, exec_root, exec_path, exec_args, exec_env,"
    "    timeout_ms, max_output_bytes, is_builtin, created_at, updated_at)"
    "SELECT"
    "    id, user_id, name, description, license, compatibility, category, tags,"
    "    enabled, instructions_l2, backend, exec_root, exec_path, exec_args, exec_env,"
    "    timeout_ms, max_output_bytes, is_builtin, created_at, updated_at"
    " FROM ai_skills;"
    "DROP TABLE ai_skills;"
    "ALTER TABLE ai_skills_v21 RENAME TO ai_skills;"
    "CREATE INDEX IF NOT EXISTS idx_ai_skills_user_enabled ON ai_skills(user_id, enabled);"
    "CREATE INDEX IF NOT EXISTS idx_ai_skills_category ON ai_skills(user_id, category);";

static const char* const k_legacy_migration_names[20] = {
    "initial_auth",
    "ai_core",
    "ai_session_summaries",
    "ai_messages_thinking",
    "ai_messages_tool_calls",
    "ai_traces_cascade",
    "ai_consumed_nonces",
    "mcp_servers",
    "ai_skills",
    "async_tasks",
    "user_management",
    "ai_user_memories",
    "ai_memory_lifecycle",
    "ai_memory_refs",
    "ai_memory_decay_merge",
    "user_refresh_tokens",
    "oauth_state_totp",
    "runtime_instances",
    "auth_device_tickets",
    "remove_financial_legacy",
};

typedef struct {
    const char* table;
    const char* column;
    const char* sql;
} legacy_alter_col_t;

static const legacy_alter_col_t k_legacy_alter_cols[] = {
    {"users",
     "role",
     "ALTER TABLE users ADD COLUMN role TEXT NOT NULL DEFAULT 'user' CHECK (role IN ('admin', "
     "'user'));"},
    {"users", "disabled", "ALTER TABLE users ADD COLUMN disabled INTEGER NOT NULL DEFAULT 0;"},
    {"ai_messages",
     "thinking_content",
     "ALTER TABLE ai_messages ADD COLUMN thinking_content TEXT DEFAULT '';"},
    {"ai_messages", "tool_calls", "ALTER TABLE ai_messages ADD COLUMN tool_calls TEXT DEFAULT '';"},
    {"ai_messages",
     "memory_refs",
     "ALTER TABLE ai_messages ADD COLUMN memory_refs TEXT NOT NULL DEFAULT '';"},
    {"ai_user_memories",
     "status",
     "ALTER TABLE ai_user_memories ADD COLUMN status TEXT NOT NULL DEFAULT 'active';"},
    {"ai_user_memories",
     "locked",
     "ALTER TABLE ai_user_memories ADD COLUMN locked INTEGER NOT NULL DEFAULT 0;"},
    {"ai_user_memories", "expires_at", "ALTER TABLE ai_user_memories ADD COLUMN expires_at TEXT;"},
    {"ai_user_memories",
     "source_session_id",
     "ALTER TABLE ai_user_memories ADD COLUMN source_session_id INTEGER NOT NULL DEFAULT 0;"},
    {"ai_user_memories",
     "hit_count",
     "ALTER TABLE ai_user_memories ADD COLUMN hit_count INTEGER NOT NULL DEFAULT 0;"},
    {"ai_user_memories",
     "last_hit_at",
     "ALTER TABLE ai_user_memories ADD COLUMN last_hit_at TEXT;"},
    {"ai_user_memories",
     "embedding_model",
     "ALTER TABLE ai_user_memories ADD COLUMN embedding_model TEXT NOT NULL DEFAULT '';"},
    {"ai_user_memories",
     "embedding_dim",
     "ALTER TABLE ai_user_memories ADD COLUMN embedding_dim INTEGER NOT NULL DEFAULT 0;"},
    {"ai_user_memories",
     "linked_entity_type",
     "ALTER TABLE ai_user_memories ADD COLUMN linked_entity_type TEXT NOT NULL DEFAULT '';"},
    {"ai_user_memories",
     "linked_entity_id",
     "ALTER TABLE ai_user_memories ADD COLUMN linked_entity_id INTEGER NOT NULL DEFAULT 0;"},
    {"ai_user_memories",
     "stale_reason",
     "ALTER TABLE ai_user_memories ADD COLUMN stale_reason TEXT NOT NULL DEFAULT '';"},
    {"ai_user_memories",
     "archive_reason",
     "ALTER TABLE ai_user_memories ADD COLUMN archive_reason TEXT NOT NULL DEFAULT '';"},
    {"ai_user_memories",
     "merged_into_id",
     "ALTER TABLE ai_user_memories ADD COLUMN merged_into_id INTEGER NOT NULL DEFAULT 0;"},
};
