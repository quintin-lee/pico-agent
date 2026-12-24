#!/usr/bin/env bash
# Rebase an existing pico-agent SQLite database onto the consolidated V001 baseline.
#
# The historical chain V001..V020 was consolidated into one idempotent script,
# sql/migrations/sqlite/V001__baseline.sql. A database whose schema_migrations ledger
# still lists V001..V020 fails startup, because the csilk migration engine validates
# every recorded version against a file on disk:
#
#   [migration] Checksum mismatch for V001 (initial_auth): ...
#   [migration] Missing script for applied V002 (ai_core): ...
#   FATAL: Failed to run database migrations
#
# This script converges such a database to exactly the schema a fresh database gets from
# V001__baseline.sql, then rewrites the ledger to the single baseline row.
#
# Pre-flight checks exit early without creating a backup or touching the database when
# it is already cleanly on the V001 baseline (including when V002+ migrations are
# applied). Partially migrated historical databases (V001..V020) are converged via
# guarded ALTER TABLE ADD COLUMN steps and table rebuilds before verification.
#
# Usage:
#   ./scripts/rebase_sqlite_baseline.sh [path/to/pico-agent.db]
#   PICO_AGENT_DB_DSN=./data/pico-agent.db ./scripts/rebase_sqlite_baseline.sh
#
# Path defaults to $1, then $PICO_AGENT_DB_DSN, then ./data/pico-agent.db.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BASELINE="$ROOT/sql/migrations/sqlite/V001__baseline.sql"
DB="${1:-${PICO_AGENT_DB_DSN:-$ROOT/data/pico-agent.db}}"

[[ -f "$BASELINE" ]] || { echo "error: baseline script not found: $BASELINE" >&2; exit 1; }
command -v sqlite3 >/dev/null 2>&1 || { echo "error: sqlite3 CLI is required" >&2; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "error: python3 is required (baseline checksum & probes)" >&2; exit 1; }

# Refuse anything that is not a local SQLite file (never touch :memory: or a remote/other-dialect DSN).
case "$DB" in
  :memory:|postgres*|mysql:*|*://*)
    echo "error: '$DB' is not a local SQLite file path; refusing to touch it." >&2
    exit 1 ;;
esac

if [[ -e "$DB" && ! -f "$DB" ]]; then
  echo "error: '$DB' exists but is not a regular file; refusing to touch it." >&2
  exit 1
fi

if [[ ! -e "$DB" ]]; then
  echo "note: '$DB' does not exist - a fresh database needs no rebase (V001__baseline.sql applies automatically)."
  exit 0
fi

# Checksum exactly as csilk computes it: drop CR, strip trailing whitespace, SHA-256.
CHECKSUM="$(python3 - "$BASELINE" <<'PY'
import hashlib, pathlib, sys
data = pathlib.Path(sys.argv[1]).read_bytes().replace(b"\r", b"")
sys.stdout.write(hashlib.sha256(data.rstrip(b" \t\n\v\f\r")).hexdigest())
PY
)"

ALTERTMP="$(mktemp)"
SQLTMP="$(mktemp)"
trap 'rm -f "$ALTERTMP" "$SQLTMP"' EXIT

# ── pre-flight inspection (read-only) ─────────────────────────────────────────
PREFLIGHT_OUT="$(python3 - "$DB" "$BASELINE" "$CHECKSUM" "$ALTERTMP" <<'PY'
import pathlib, sqlite3, sys

db_path, baseline_path, expected_checksum, alter_out_path = sys.argv[1:5]

def load_baseline_schema(path):
    mem = sqlite3.connect(":memory:")
    try:
        mem.executescript(pathlib.Path(path).read_text(encoding="utf-8"))
        tables = {}
        for (name,) in mem.execute(
            "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%' ORDER BY name"
        ):
            cols = [r[1] for r in mem.execute(f'PRAGMA table_info("{name}")')]
            tables[name] = set(cols)
        indexes = {
            r[0] for r in mem.execute(
                "SELECT name FROM sqlite_master WHERE type='index' AND sql IS NOT NULL ORDER BY name"
            )
        }
        return tables, indexes
    finally:
        mem.close()

baseline_tables, baseline_indexes = load_baseline_schema(baseline_path)

uri = pathlib.Path(db_path).resolve().as_uri() + "?mode=ro"
try:
    conn = sqlite3.connect(uri, uri=True, timeout=5.0)
except sqlite3.Error as exc:
    print(f"error: failed to open '{db_path}' for pre-flight check: {exc}", file=sys.stderr)
    sys.exit(1)

try:
    existing_tables = {
        r[0] for r in conn.execute(
            "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'"
        )
    }
    existing_indexes = {
        r[0] for r in conn.execute(
            "SELECT name FROM sqlite_master WHERE type='index' AND sql IS NOT NULL"
        )
    }

    def table_cols(name):
        if name not in existing_tables:
            return set()
        return {r[1] for r in conn.execute(f'PRAGMA table_info("{name}")')}

    mem_cols = table_cols("ai_user_memories")
    task_cols = table_cols("async_tasks")
    users_cols = table_cols("users")
    msg_cols = table_cols("ai_messages")

    mem_ledger = 1 if "ledger_id" in mem_cols else 0
    task_ledger = 1 if "ledger_id" in task_cols else 0

    skill_sql = ""
    if "ai_skills" in existing_tables:
        row = conn.execute(
            "SELECT COALESCE(sql, '') FROM sqlite_master WHERE type='table' AND name='ai_skills'"
        ).fetchone()
        skill_sql = row[0] if row else ""
    skill_fin = 1 if "DEFAULT 'finance'" in skill_sql else 0

    has_legacy = bool(mem_ledger or task_ledger or skill_fin)

    missing_schema = False
    for tname, req_cols in baseline_tables.items():
        if tname not in existing_tables:
            missing_schema = True
            break
        if not req_cols.issubset(table_cols(tname)):
            missing_schema = True
            break
    if not missing_schema and not baseline_indexes.issubset(existing_indexes):
        missing_schema = True

    ledger_rows = []
    if "schema_migrations" in existing_tables:
        ledger_rows = conn.execute(
            "SELECT version, name, checksum FROM schema_migrations ORDER BY version"
        ).fetchall()

    max_ver = max((int(r[0]) for r in ledger_rows), default=-1)
    v1_rows = [r for r in ledger_rows if int(r[0]) == 1 and r[1] == "baseline"]
    v1_is_baseline = bool(v1_rows)
    v1_ck_ok = v1_is_baseline and (v1_rows[0][2] == expected_checksum)

    # Check if already on consolidated baseline (+ optional V002+)
    if v1_is_baseline and max_ver > 1:
        if v1_ck_ok and not has_legacy and not missing_schema:
            print(f"SKIP:note: '{db_path}' is already on the V001 baseline (ledger up to V{max_ver}); nothing to do.")
            sys.exit(0)
        reasons = []
        if not v1_ck_ok:
            reasons.append("mismatched V001 baseline checksum")
        if has_legacy:
            reasons.append("legacy columns/defaults present")
        if missing_schema:
            reasons.append("incomplete baseline schema")
        print(
            f"error: '{db_path}' already has V002+ migrations recorded (max version V{max_ver}) "
            f"alongside {', '.join(reasons)}; refusing to rewrite ledger and drop V002+.",
            file=sys.stderr,
        )
        sys.exit(1)

    if v1_is_baseline and max_ver == 1 and v1_ck_ok and not has_legacy and not missing_schema:
        print(f"SKIP:note: '{db_path}' is already on the V001 baseline; nothing to do.")
        sys.exit(0)

    if not v1_is_baseline and max_ver > 20:
        print(
            f"error: '{db_path}' has an unrecognized migration ledger (max version V{max_ver} > 20 "
            "without V001 baseline); refusing to overwrite it.",
            file=sys.stderr,
        )
        sys.exit(1)

    # Emit guarded ALTER TABLE ADD COLUMN statements for historical incremental columns
    alters = []
    if "users" in existing_tables:
        if "role" not in users_cols:
            alters.append(
                "ALTER TABLE users ADD COLUMN role TEXT NOT NULL DEFAULT 'user' CHECK (role IN ('admin', 'user'));"
            )
            alters.append(
                "UPDATE users SET role = 'admin' WHERE id = (SELECT MIN(id) FROM users) "
                "AND NOT EXISTS (SELECT 1 FROM users WHERE role = 'admin');"
            )
        if "disabled" not in users_cols:
            alters.append("ALTER TABLE users ADD COLUMN disabled INTEGER NOT NULL DEFAULT 0;")

    if "ai_messages" in existing_tables:
        if "thinking_content" not in msg_cols:
            alters.append("ALTER TABLE ai_messages ADD COLUMN thinking_content TEXT DEFAULT '';")
        if "tool_calls" not in msg_cols:
            alters.append("ALTER TABLE ai_messages ADD COLUMN tool_calls TEXT DEFAULT '';")
        if "memory_refs" not in msg_cols:
            alters.append("ALTER TABLE ai_messages ADD COLUMN memory_refs TEXT NOT NULL DEFAULT '';")

    if "ai_user_memories" in existing_tables:
        mem_add_cols = [
            ("status", "TEXT NOT NULL DEFAULT 'active'"),
            ("locked", "INTEGER NOT NULL DEFAULT 0"),
            ("expires_at", "TEXT"),
            ("source_session_id", "INTEGER NOT NULL DEFAULT 0"),
            ("hit_count", "INTEGER NOT NULL DEFAULT 0"),
            ("last_hit_at", "TEXT"),
            ("embedding_model", "TEXT NOT NULL DEFAULT ''"),
            ("embedding_dim", "INTEGER NOT NULL DEFAULT 0"),
            ("linked_entity_type", "TEXT NOT NULL DEFAULT ''"),
            ("linked_entity_id", "INTEGER NOT NULL DEFAULT 0"),
            ("stale_reason", "TEXT NOT NULL DEFAULT ''"),
            ("archive_reason", "TEXT NOT NULL DEFAULT ''"),
            ("merged_into_id", "INTEGER NOT NULL DEFAULT 0"),
        ]
        for col_name, col_def in mem_add_cols:
            if col_name not in mem_cols:
                alters.append(f"ALTER TABLE ai_user_memories ADD COLUMN {col_name} {col_def};")

    pathlib.Path(alter_out_path).write_text("\n".join(alters) + ("\n" if alters else ""), encoding="utf-8")

    mem_rows = conn.execute("SELECT COUNT(*) FROM ai_user_memories").fetchone()[0] if "ai_user_memories" in existing_tables else 0
    task_rows = conn.execute("SELECT COUNT(*) FROM async_tasks").fetchone()[0] if "async_tasks" in existing_tables else 0
    skill_rows = conn.execute("SELECT COUNT(*) FROM ai_skills").fetchone()[0] if "ai_skills" in existing_tables else 0

    print(f"RUN:{mem_ledger}:{task_ledger}:{skill_fin}:{max_ver}:{mem_rows}:{task_rows}:{skill_rows}:{len(alters)}")
finally:
    conn.close()
PY
)"

if [[ "$PREFLIGHT_OUT" == SKIP:* ]]; then
  echo "${PREFLIGHT_OUT#SKIP:}"
  exit 0
fi

if [[ "$PREFLIGHT_OUT" != RUN:* ]]; then
  echo "error: unexpected pre-flight output: $PREFLIGHT_OUT" >&2
  exit 1
fi

IFS=':' read -r _ MEM_LEDGER TASK_LEDGER SKILL_FIN LEDGER_MAX MEM_ROWS TASK_ROWS SKILL_ROWS ALTER_COUNT <<< "$PREFLIGHT_OUT"

# ── WAL-safe backup (only when modifying $DB) ─────────────────────────────────
STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
BACKUP="$DB.pre-baseline-rebase.$STAMP"

python3 - "$DB" "$BACKUP" <<'PY'
import os, sqlite3, sys

src_path, dst_path = sys.argv[1:3]
src = sqlite3.connect(src_path, timeout=5.0)
try:
    dst = sqlite3.connect(dst_path)
    try:
        src.backup(dst)
    finally:
        dst.close()
finally:
    src.close()

try:
    os.chmod(dst_path, os.stat(src_path).st_mode & 0o777)
except OSError:
    pass
PY

echo "database     : $DB"
echo "backup       : $BACKUP"
echo "ledger max   : $LEDGER_MAX"
echo "legacy steps : memories.ledger_id=$MEM_LEDGER tasks.ledger_id=$TASK_LEDGER skills.default_finance=$SKILL_FIN alter_stmts=$ALTER_COUNT"

# -bail is required: without it the sqlite3 CLI keeps going after a statement error and
# can still exit 0, which would report success on a half-migrated database. Everything
# below runs in one transaction, so any failure leaves the database untouched.
{
  echo "PRAGMA busy_timeout=5000;"
  echo "PRAGMA foreign_keys=OFF;"
  echo "BEGIN IMMEDIATE;"
  echo "-- 1) Guarded historical ALTER TABLE ADD COLUMN steps (before baseline indexes)."
  cat "$ALTERTMP"
  echo "-- 2) Idempotent baseline: creates every table/index a partially migrated DB is missing."
  cat "$BASELINE"
} > "$SQLTMP"

if [[ "$MEM_LEDGER" == "1" ]]; then
  cat >> "$SQLTMP" <<'SQL'

-- 3) ai_user_memories: ledger_id is embedded in UNIQUE(user_id, ledger_id, memory_key),
--    so ALTER TABLE DROP COLUMN cannot remove it; rebuild with UNIQUE(user_id, memory_key).
CREATE TABLE ai_user_memories_v21 (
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

-- OR IGNORE with deterministic ORDER BY retains the active/pinned/most-recently-updated row
-- when legacy rows collide after removing ledger_id from the UNIQUE key.
INSERT OR IGNORE INTO ai_user_memories_v21 (
    id, user_id, kind, memory_key, title, content, source, pinned, enabled,
    created_at, updated_at, status, locked, expires_at, source_session_id,
    hit_count, last_hit_at, embedding_model, embedding_dim, linked_entity_type,
    linked_entity_id, stale_reason, archive_reason, merged_into_id)
SELECT
    id, user_id, kind, memory_key, title, content, source, pinned, enabled,
    created_at, updated_at, status, locked, expires_at, source_session_id,
    hit_count, last_hit_at, embedding_model, embedding_dim, linked_entity_type,
    linked_entity_id, stale_reason, archive_reason, merged_into_id
FROM ai_user_memories
ORDER BY enabled DESC, pinned DESC, updated_at DESC, id DESC;

DROP TABLE ai_user_memories;
ALTER TABLE ai_user_memories_v21 RENAME TO ai_user_memories;

CREATE INDEX IF NOT EXISTS idx_ai_user_memories_lookup
    ON ai_user_memories(user_id, enabled, pinned, updated_at);
CREATE INDEX IF NOT EXISTS idx_ai_user_memories_status_exp
    ON ai_user_memories(user_id, status, enabled, pinned, updated_at);
SQL
fi

if [[ "$TASK_LEDGER" == "1" ]]; then
  cat >> "$SQLTMP" <<'SQL'

-- 4) async_tasks: rebuild without ledger_id.
CREATE TABLE async_tasks_v21 (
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

INSERT INTO async_tasks_v21 (
    id, user_id, task_type, status, progress, message, result_json,
    error_message, dedupe_key, created_at, started_at, completed_at, updated_at)
SELECT
    id, user_id, task_type, status, progress, message, result_json,
    error_message, dedupe_key, created_at, started_at, completed_at, updated_at
FROM async_tasks;

DROP TABLE async_tasks;
ALTER TABLE async_tasks_v21 RENAME TO async_tasks;

CREATE INDEX IF NOT EXISTS idx_async_tasks_user_status
    ON async_tasks(user_id, status, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_async_tasks_dedupe
    ON async_tasks(user_id, dedupe_key, status);
SQL
fi

if [[ "$SKILL_FIN" == "1" ]]; then
  cat >> "$SQLTMP" <<'SQL'

-- 5) ai_skills: SQLite cannot ALTER a column default, so rebuild to converge
--    category DEFAULT 'finance' -> 'general' (the pre-consolidation default).
CREATE TABLE ai_skills_v21 (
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

INSERT INTO ai_skills_v21 (
    id, user_id, name, description, license, compatibility, category, tags,
    enabled, instructions_l2, backend, exec_root, exec_path, exec_args, exec_env,
    timeout_ms, max_output_bytes, is_builtin, created_at, updated_at)
SELECT
    id, user_id, name, description, license, compatibility, category, tags,
    enabled, instructions_l2, backend, exec_root, exec_path, exec_args, exec_env,
    timeout_ms, max_output_bytes, is_builtin, created_at, updated_at
FROM ai_skills;

DROP TABLE ai_skills;
ALTER TABLE ai_skills_v21 RENAME TO ai_skills;

CREATE INDEX IF NOT EXISTS idx_ai_skills_user_enabled ON ai_skills(user_id, enabled);
CREATE INDEX IF NOT EXISTS idx_ai_skills_category ON ai_skills(user_id, category);
SQL
fi

# Normalise the leftover financial categories (safe because already-rebased DBs exit early in pre-flight).
cat >> "$SQLTMP" <<'SQL'

UPDATE ai_skills SET category = 'general'
 WHERE category IN ('finance', 'investment', 'expense', 'tax');

-- 6) Ensure schema_migrations exists with csilk's exact schema and rewrite to the baseline row.
CREATE TABLE IF NOT EXISTS schema_migrations (
    version INTEGER PRIMARY KEY,
    name TEXT NOT NULL,
    checksum TEXT NOT NULL,
    applied_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
    execution_time_ms INTEGER NOT NULL DEFAULT 0,
    execution_time INTEGER NOT NULL DEFAULT 0
);
DELETE FROM schema_migrations;
SQL

{
  echo "INSERT INTO schema_migrations (version, name, checksum, applied_at, execution_time_ms, execution_time)"
  echo "VALUES (1, 'baseline', '$CHECKSUM', CURRENT_TIMESTAMP, 0, 0);"
  echo "COMMIT;"
} >> "$SQLTMP"

if ! sqlite3 -bail "$DB" < "$SQLTMP"; then
  echo "error: rebase failed; the transaction was rolled back. Untouched backup: $BACKUP" >&2
  exit 1
fi

# ── strict post-rebase verification ───────────────────────────────────────────
LEFTOVER=$(sqlite3 "$DB" "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name LIKE '%\_v21' ESCAPE '\';")
if [[ "$LEFTOVER" != "0" ]]; then
  echo "error: $LEFTOVER staging table(s) left behind; backup: $BACKUP" >&2
  exit 1
fi

python3 - "$DB" "$BASELINE" "$CHECKSUM" "$BACKUP" <<'PY'
import pathlib, sqlite3, sys

db_path, baseline_path, expected_checksum, backup_path = sys.argv[1:5]

mem = sqlite3.connect(":memory:")
try:
    mem.executescript(pathlib.Path(baseline_path).read_text(encoding="utf-8"))
    base_tables = {
        name: {r[1] for r in mem.execute(f'PRAGMA table_info("{name}")')}
        for (name,) in mem.execute(
            "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%' ORDER BY name"
        )
    }
    base_indexes = {
        r[0] for r in mem.execute(
            "SELECT name FROM sqlite_master WHERE type='index' AND sql IS NOT NULL ORDER BY name"
        )
    }
finally:
    mem.close()

conn = sqlite3.connect(db_path, timeout=5.0)
try:
    errors = []
    db_tables = {
        r[0] for r in conn.execute(
            "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'"
        )
    }
    db_indexes = {
        r[0] for r in conn.execute(
            "SELECT name FROM sqlite_master WHERE type='index' AND sql IS NOT NULL"
        )
    }

    for tname, req_cols in sorted(base_tables.items()):
        if tname not in db_tables:
            errors.append(f"missing table: {tname}")
            continue
        actual_cols = {r[1] for r in conn.execute(f'PRAGMA table_info("{tname}")')}
        missing_cols = sorted(req_cols - actual_cols)
        if missing_cols:
            errors.append(f"table {tname} missing column(s): {', '.join(missing_cols)}")

    for tname in ("ai_user_memories", "async_tasks"):
        actual_cols = {r[1] for r in conn.execute(f'PRAGMA table_info("{tname}")')}
        if "ledger_id" in actual_cols:
            errors.append(f"table {tname} still has legacy column ledger_id")

    skill_sql_row = conn.execute(
        "SELECT COALESCE(sql, '') FROM sqlite_master WHERE type='table' AND name='ai_skills'"
    ).fetchone()
    if skill_sql_row and "DEFAULT 'finance'" in skill_sql_row[0]:
        errors.append("table ai_skills still has DEFAULT 'finance'")

    missing_indexes = sorted(base_indexes - db_indexes)
    if missing_indexes:
        errors.append(f"missing index(es): {', '.join(missing_indexes)}")

    sm_rows = conn.execute(
        "SELECT version, name, checksum FROM schema_migrations ORDER BY version"
    ).fetchall()
    expected_sm = [(1, "baseline", expected_checksum)]
    if sm_rows != expected_sm:
        errors.append(f"schema_migrations mismatch: got {sm_rows!r}, expected {expected_sm!r}")

    if errors:
        print("error: post-rebase schema verification failed:", file=sys.stderr)
        for err in errors:
            print(f"  - {err}", file=sys.stderr)
        print(f"  backup: {backup_path}", file=sys.stderr)
        sys.exit(1)
finally:
    conn.close()
PY

FK_ISSUES="$(sqlite3 "$DB" "PRAGMA foreign_keys=ON; PRAGMA foreign_key_check;")"
if [[ -n "$FK_ISSUES" ]]; then
  echo "warning: PRAGMA foreign_key_check reported:" >&2
  echo "$FK_ISSUES" >&2
fi

NEW_MEM=$(sqlite3 "$DB" "SELECT COUNT(*) FROM ai_user_memories;")
NEW_TASK=$(sqlite3 "$DB" "SELECT COUNT(*) FROM async_tasks;")
NEW_SKILL=$(sqlite3 "$DB" "SELECT COUNT(*) FROM ai_skills;")

echo "ledger now   : $(sqlite3 "$DB" "SELECT version || '|' || name FROM schema_migrations ORDER BY version;")"
echo "tables       : $(sqlite3 "$DB" "SELECT COUNT(*) FROM sqlite_master WHERE type='table';")"
echo "indexes      : $(sqlite3 "$DB" "SELECT COUNT(*) FROM sqlite_master WHERE type='index';")"
echo "row counts   : ai_user_memories $MEM_ROWS->$NEW_MEM async_tasks $TASK_ROWS->$NEW_TASK ai_skills $SKILL_ROWS->$NEW_SKILL"
echo "skill cats   : $(sqlite3 "$DB" "SELECT COALESCE(group_concat(category, ','), '-') FROM (SELECT DISTINCT category FROM ai_skills ORDER BY category);")"

if (( NEW_MEM < MEM_ROWS )); then
  echo "note: $((MEM_ROWS - NEW_MEM)) ai_user_memories row(s) collapsed by the UNIQUE(user_id, memory_key)"
  echo "      narrowing (they could only exist because ledger_id was part of the old key)."
  echo "      Recover them from: $BACKUP"
fi

echo "OK: '$DB' rebased onto the V001 baseline. Backup kept at $BACKUP"
