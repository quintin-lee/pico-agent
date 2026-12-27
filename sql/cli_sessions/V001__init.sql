-- Independent CLI/TUI session store schema.
-- This database is private to CLI/TUI session persistence and must never contain
-- web/serve tables (users, ai_sessions, ai_messages, ...).

CREATE TABLE IF NOT EXISTS cli_sessions (
    id TEXT PRIMARY KEY NOT NULL,
    workspace_root TEXT NOT NULL DEFAULT '',
    title TEXT NOT NULL DEFAULT '',
    provider TEXT NOT NULL DEFAULT '',
    model TEXT NOT NULL DEFAULT '',
    reasoning_effort TEXT NOT NULL DEFAULT '',
    git_branch TEXT NOT NULL DEFAULT '',
    git_commit TEXT NOT NULL DEFAULT '',
    forked_from TEXT NOT NULL DEFAULT '',
    worktree_base_repo TEXT NOT NULL DEFAULT '',
    worktree_name TEXT NOT NULL DEFAULT '',
    sandbox TEXT NOT NULL DEFAULT '',
    approval TEXT NOT NULL DEFAULT '',
    created_at INTEGER NOT NULL DEFAULT 0,
    updated_at INTEGER NOT NULL DEFAULT 0,
    updated_at_ms INTEGER NOT NULL DEFAULT 0,
    saved_seq INTEGER NOT NULL DEFAULT 0,
    message_count INTEGER NOT NULL DEFAULT 0,
    total_tokens INTEGER NOT NULL DEFAULT 0,
    prompt_tokens INTEGER NOT NULL DEFAULT 0,
    completion_tokens INTEGER NOT NULL DEFAULT 0,
    cached_tokens INTEGER NOT NULL DEFAULT 0,
    reasoning_tokens INTEGER NOT NULL DEFAULT 0,
    compact_count INTEGER NOT NULL DEFAULT 0,
    last_prompt_tokens INTEGER NOT NULL DEFAULT 0,
    total_cost REAL NOT NULL DEFAULT 0.0,
    last_response_id TEXT NOT NULL DEFAULT ''
);

CREATE INDEX IF NOT EXISTS idx_cli_sessions_ws
    ON cli_sessions (workspace_root, updated_at DESC, updated_at_ms DESC);

CREATE TABLE IF NOT EXISTS cli_session_messages (
    session_id TEXT NOT NULL REFERENCES cli_sessions(id) ON DELETE CASCADE,
    seq INTEGER NOT NULL,
    payload_json TEXT NOT NULL,
    PRIMARY KEY (session_id, seq)
);

-- One-time legacy JSON import / deletion tombstone ledger. Once an id is present
-- here, legacy <id>.json files are never imported again (including after delete).
CREATE TABLE IF NOT EXISTS cli_session_imports (
    session_id TEXT PRIMARY KEY NOT NULL,
    imported_at INTEGER NOT NULL DEFAULT 0
);
