-- V001 baseline: complete pico-agent SQLite schema.
--
-- This single script replaces the historical incremental chain V001..V020 and
-- reproduces the exact end state of that chain (column order, defaults, CHECK
-- constraints and index definitions preserved verbatim). It is idempotent:
-- every statement is IF NOT EXISTS, so it is safe on partially created
-- databases.
--
-- Domain layout:
--   1. Identity & authentication      users
--   2. Sessions, messages & traces    ai_sessions / ai_messages /
--                                     ai_session_summaries / ai_traces / ai_settings
--   3. Long-term memory               ai_user_memories / ai_memory_sync_outbox
--   4. Tools: MCP & skills & tasks    mcp_server / mcp_server_tool / ai_skills / async_tasks
--   5. Auth security & runtime        ai_consumed_nonces / user_refresh_tokens /
--                                     oauth_auth_states / totp_used_steps /
--                                     auth_device_tickets / runtime_instances
--
-- Timestamp columns keep the historical representation of each table (INTEGER
-- epoch vs TEXT datetime); repository code converts explicitly, so normalising
-- them here would be a behaviour change rather than a consolidation.

-- ── 1. Identity & authentication ────────────────────────────────────────────

CREATE TABLE IF NOT EXISTS users (
    id                INTEGER PRIMARY KEY AUTOINCREMENT,
    username          TEXT UNIQUE NOT NULL,
    password          TEXT NOT NULL,
    token_version     INTEGER NOT NULL DEFAULT 0,
    totp_secret       TEXT DEFAULT '',
    totp_enabled      BOOLEAN DEFAULT 0,
    totp_backup_codes TEXT DEFAULT '',
    oauth_provider    TEXT DEFAULT '',
    oauth_id          TEXT DEFAULT '',
    created_at        TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
    role              TEXT NOT NULL DEFAULT 'user' CHECK (role IN ('admin', 'user')),
    disabled          INTEGER NOT NULL DEFAULT 0
);

-- ── 2. Sessions, messages, summaries, traces & settings ─────────────────────

CREATE TABLE IF NOT EXISTS ai_sessions (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id INTEGER NOT NULL REFERENCES users(id),
    title TEXT NOT NULL DEFAULT '新对话',
    model TEXT NOT NULL DEFAULT 'deepseek-chat',
    provider TEXT NOT NULL DEFAULT 'deepseek',
    created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
    updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);

CREATE TABLE IF NOT EXISTS ai_messages (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    session_id INTEGER NOT NULL REFERENCES ai_sessions(id) ON DELETE CASCADE,
    role TEXT NOT NULL CHECK(role IN ('user', 'assistant')),
    content TEXT NOT NULL,
    model TEXT,
    created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
    thinking_content TEXT DEFAULT '',
    tool_calls TEXT DEFAULT '',
    memory_refs TEXT NOT NULL DEFAULT ''
);

CREATE INDEX IF NOT EXISTS idx_ai_messages_session ON ai_messages(session_id, created_at);

CREATE TABLE IF NOT EXISTS ai_session_summaries (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    session_id INTEGER NOT NULL UNIQUE REFERENCES ai_sessions(id) ON DELETE CASCADE,
    user_id INTEGER NOT NULL REFERENCES users(id),
    summary_text TEXT NOT NULL DEFAULT '',
    token_count INTEGER NOT NULL DEFAULT 0,
    created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
    updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);

CREATE INDEX IF NOT EXISTS idx_ai_session_summaries_user ON ai_session_summaries(user_id, updated_at);

CREATE TABLE IF NOT EXISTS ai_traces (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id INTEGER NOT NULL REFERENCES users(id),
    session_id INTEGER REFERENCES ai_sessions(id),
    provider TEXT NOT NULL DEFAULT '',
    model TEXT NOT NULL DEFAULT '',
    input_messages TEXT NOT NULL DEFAULT '[]',
    output_content TEXT NOT NULL DEFAULT '',
    system_prompt TEXT NOT NULL DEFAULT '',
    prompt_tokens INTEGER DEFAULT 0,
    completion_tokens INTEGER DEFAULT 0,
    total_tokens INTEGER DEFAULT 0,
    latency_ms INTEGER DEFAULT 0,
    first_token_ms INTEGER DEFAULT 0,
    tokens_per_sec REAL DEFAULT 0,
    cost_usd REAL DEFAULT 0,
    temperature REAL DEFAULT 0,
    max_tokens INTEGER DEFAULT 0,
    top_p REAL DEFAULT 0,
    status TEXT NOT NULL DEFAULT 'ok',
    error_message TEXT NOT NULL DEFAULT '',
    metadata TEXT NOT NULL DEFAULT '{}',
    created_at DATETIME DEFAULT CURRENT_TIMESTAMP
);

CREATE INDEX IF NOT EXISTS idx_ai_traces_user ON ai_traces(user_id, created_at);
CREATE INDEX IF NOT EXISTS idx_ai_traces_provider ON ai_traces(user_id, provider);
CREATE INDEX IF NOT EXISTS idx_ai_traces_model ON ai_traces(user_id, model);
CREATE INDEX IF NOT EXISTS idx_ai_traces_session ON ai_traces(session_id);

CREATE TABLE IF NOT EXISTS ai_settings (
    id INTEGER PRIMARY KEY CHECK(id = 1),
    config_json TEXT NOT NULL DEFAULT '{}',
    updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);

-- ── 3. Long-term user memory & vector sync outbox ───────────────────────────

CREATE TABLE IF NOT EXISTS ai_user_memories (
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

CREATE INDEX IF NOT EXISTS idx_ai_user_memories_lookup
    ON ai_user_memories(user_id, enabled, pinned, updated_at);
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

-- ── 4. MCP servers, agent skills & asynchronous tasks ───────────────────────

CREATE TABLE IF NOT EXISTS mcp_server (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    name TEXT NOT NULL,
    transport TEXT NOT NULL CHECK (transport IN ('http','stdio')),
    url TEXT,
    command TEXT,
    args TEXT,
    env TEXT,
    headers TEXT,
    secret_ref TEXT,
    enabled INTEGER NOT NULL DEFAULT 1,
    timeout_ms INTEGER NOT NULL DEFAULT 30000,
    discovered_at TEXT,
    created_at TEXT NOT NULL DEFAULT (datetime('now')),
    updated_at TEXT NOT NULL DEFAULT (datetime('now')),
    UNIQUE (user_id, name)
);

CREATE INDEX IF NOT EXISTS idx_mcp_server_user ON mcp_server(user_id, enabled);

CREATE TABLE IF NOT EXISTS mcp_server_tool (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    server_id INTEGER NOT NULL REFERENCES mcp_server(id) ON DELETE CASCADE,
    user_id INTEGER NOT NULL,
    tool_name TEXT NOT NULL,
    qualified_name TEXT NOT NULL,
    description TEXT,
    input_schema TEXT NOT NULL,
    is_mutation INTEGER NOT NULL DEFAULT 0,
    risk_level TEXT NOT NULL DEFAULT 'medium' CHECK (risk_level IN ('low','medium','high')),
    fetched_at TEXT NOT NULL,
    UNIQUE (user_id, qualified_name)
);

CREATE INDEX IF NOT EXISTS idx_mcp_server_tool_user ON mcp_server_tool(user_id);

CREATE TABLE IF NOT EXISTS ai_skills (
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

CREATE INDEX IF NOT EXISTS idx_ai_skills_user_enabled ON ai_skills(user_id, enabled);
CREATE INDEX IF NOT EXISTS idx_ai_skills_category ON ai_skills(user_id, category);

CREATE TABLE IF NOT EXISTS async_tasks (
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

CREATE INDEX IF NOT EXISTS idx_async_tasks_user_status
    ON async_tasks(user_id, status, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_async_tasks_dedupe
    ON async_tasks(user_id, dedupe_key, status);

-- ── 5. Auth security tables & runtime lease registry ────────────────────────

CREATE TABLE IF NOT EXISTS ai_consumed_nonces (
    nonce       VARCHAR(64) PRIMARY KEY,
    expiration  BIGINT NOT NULL,
    user_id     BIGINT NOT NULL,
    consumed_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP
);

CREATE INDEX IF NOT EXISTS idx_ai_consumed_nonces_exp ON ai_consumed_nonces(expiration);

CREATE TABLE IF NOT EXISTS user_refresh_tokens (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id         INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    device_id       TEXT NOT NULL,
    device_name     TEXT NOT NULL DEFAULT '',
    token_hash      TEXT NOT NULL UNIQUE,
    token_version   INTEGER NOT NULL DEFAULT 0,
    expires_at      INTEGER NOT NULL,
    last_used_at    INTEGER,
    revoked_at      INTEGER,
    created_at      INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_user_refresh_tokens_user_device
    ON user_refresh_tokens(user_id, device_id);
CREATE INDEX IF NOT EXISTS idx_user_refresh_tokens_expires
    ON user_refresh_tokens(expires_at);

CREATE TABLE IF NOT EXISTS oauth_auth_states (
    state         TEXT PRIMARY KEY,
    provider      TEXT NOT NULL,
    code_verifier TEXT NOT NULL,
    nonce         TEXT NOT NULL DEFAULT '',
    expires_at    INTEGER NOT NULL,
    created_at    INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_oauth_auth_states_expires
    ON oauth_auth_states(expires_at);

CREATE TABLE IF NOT EXISTS totp_used_steps (
    user_id    INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    time_step  INTEGER NOT NULL,
    expires_at INTEGER NOT NULL,
    used_at    INTEGER NOT NULL,
    PRIMARY KEY (user_id, time_step)
);

CREATE INDEX IF NOT EXISTS idx_totp_used_steps_expires
    ON totp_used_steps(expires_at);

CREATE TABLE IF NOT EXISTS auth_device_tickets (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id       INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    token_hash    TEXT NOT NULL UNIQUE,
    token_version INTEGER NOT NULL DEFAULT 0,
    expires_at    INTEGER NOT NULL,
    used_at       INTEGER,
    created_at    INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_auth_device_tickets_expires
    ON auth_device_tickets(expires_at);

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
