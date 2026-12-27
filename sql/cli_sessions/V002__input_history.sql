-- Persistent CLI/TUI input history (Ctrl+R prompt recall).
-- Replaces the legacy <session_dir>/history.jsonl file as the authoritative
-- store; the JSONL file is imported once and kept as a backup.

CREATE TABLE IF NOT EXISTS cli_input_history (
    seq INTEGER PRIMARY KEY AUTOINCREMENT,
    text TEXT NOT NULL,
    created_at INTEGER NOT NULL DEFAULT 0
);

-- One-time legacy history.jsonl import marker (single row, marker='history.jsonl').
CREATE TABLE IF NOT EXISTS cli_input_history_imports (
    marker TEXT PRIMARY KEY NOT NULL,
    imported_at INTEGER NOT NULL DEFAULT 0
);
