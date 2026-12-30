#!/usr/bin/env bash
# Security audit for the AGENTS.md §2 hard constraints that can be checked
# without a full penetration test:
#
#   1. Tracked files never contain real secrets (.env, *.db, auth.json,
#      plaintext api_key in config/ai.json).
#   2. `serve` refuses to start with an empty, short, or forbidden-default
#      JWT_SECRET — and creates no database in that case.
#   3. Local credential stores honor their permission contract:
#      auth.json at mode 0600 (AGENTS.md §2, written by `login --with-api-key`)
#      and thread-host catalog files created by the host at 0600/0700.
#   4. New TUI streaming-callback consumers hold app->state_lock for their
#      whole critical section (delegated to verify_callback_thread_safety.sh;
#      a new callback without the lock audit fails here).
#
# Run after any change touching:
#   src/infrastructure/config/secret.c
#   src/interfaces/http/server_bootstrap.c
#   src/cli/config/coding_config_auth.c
#   src/cli/app_server/host/thread_host_catalog*.c
#   src/cli/tui/coding_tui_callbacks*.c
#   .gitignore
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

BIN="${PICO_AGENT_BIN:-$ROOT/build/pico-agent}"
if [[ ! -x "$BIN" ]]; then
  echo "ERROR: backend binary not found at $BIN; run ./scripts/build.sh first" >&2
  exit 1
fi

WORK="$(mktemp -d /tmp/pico-security-audit.XXXXXX)"
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT

# serve resolves config/ and sql/ relative to the working directory, so run
# probes from a scratch dir seeded with the repo copies.
mkdir -p "${WORK}/cwd"
cp -r "$ROOT/config" "$ROOT/sql" "${WORK}/cwd/"

echo "[1/4] Scanning tracked files for committed secrets..."
TRACKED="$(git ls-files)"
leaks=0
while IFS= read -r f; do
  [[ -z "$f" ]] && continue
  case "$f" in
    .env|*.db|*.sqlite|*auth.json)
      echo "ERROR: sensitive file tracked in git: $f"; leaks=$((leaks + 1)) ;;
  esac
done <<<"$TRACKED"
# Plaintext (non-placeholder, non-env-reference) api_key values in tracked
# JSON config must never be committed. Empty strings, ${ENV_VAR} references,
# and the shipped sample placeholder are allowed; anything else fails.
if printf '%s\n' "$TRACKED" | grep -qE '(^|/)ai(_tool_routing(\.sample)?)?\.json$'; then
  while IFS= read -r f; do
    [[ -z "$f" || ! -f "$f" ]] && continue
    if grep -E '"api_key"[[:space:]]*:[[:space:]]*"[^"]+"' "$f" \
      | grep -qvE 'REPLACE_WITH_YOUR_API_KEY|\$\{'; then
      echo "ERROR: plaintext api_key in working tree $f (use \${ENV_VAR} or AI_API_KEY)"
      leaks=$((leaks + 1))
    fi
  done < <(printf '%s\n' "$TRACKED" | grep -E '(^|/)ai(_tool_routing(\.sample)?)?\.json$' || true)
fi
[[ "$leaks" -eq 0 ]] || { echo "FAIL: $leaks secret-leak finding(s)"; exit 1; }
echo "  no committed secrets found"

echo "[2/4] Verifying serve JWT_SECRET startup gate..."
PORT="${SECURITY_AUDIT_PORT:-18947}"
probe_serve() {
  # $1 = JWT_SECRET value ("" = unset), $2 = probe name. serve exit code on stdout.
  local secret="$1" name="$2" log="${WORK}/serve-${name}.log" rc=0
  (
    cd "${WORK}/cwd"
    if [[ -n "$secret" ]]; then
      JWT_SECRET="$secret" CI= PICO_AGENT_DB_DSN="${WORK}/probe-${name}.db" \
        timeout 10 "$BIN" serve --port "$PORT"
    else
      env -u JWT_SECRET CI= PICO_AGENT_DB_DSN="${WORK}/probe-${name}.db" \
        timeout 10 "$BIN" serve --port "$PORT"
    fi
  ) >"$log" 2>&1 || rc=$?
  printf '%s' "$rc"
}

for probe in "empty:" "short:tooshort" "placeholder:change-me-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"; do
  name="${probe%%:*}"; secret="${probe#*:}"
  rc="$(probe_serve "$secret" "$name")"
  [[ "$rc" -ne 0 ]] || { echo "ERROR: serve started with ${name} JWT_SECRET"; tail -5 "${WORK}/serve-${name}.log"; exit 1; }
  grep -qi "JWT_SECRET" "${WORK}/serve-${name}.log" \
    || { echo "ERROR: ${name} JWT_SECRET rejection had no diagnostic"; tail -5 "${WORK}/serve-${name}.log"; exit 1; }
  [[ ! -e "${WORK}/probe-${name}.db" ]] \
    || { echo "ERROR: weak ${name} JWT_SECRET still created a database"; exit 1; }
  echo "  rejected: ${name}"
done

echo "[3/4] Auditing local credential file permissions..."
perm_fail=0
check_mode() {
  # $1 = path, $2 = expected octal mode
  local path="$1" want="$2" got
  [[ -e "$path" ]] || return 0
  got="$(stat -c '%a' "$path" 2>/dev/null || echo unknown)"
  if [[ "$got" != "$want" ]]; then
    echo "ERROR: $path has mode $got, expected $want"; perm_fail=$((perm_fail + 1))
  fi
}

# auth.json written by the CLI credential store (`login --with-api-key` reads
# the key from stdin; coding_config_auth.c must save it at mode 0600).
AUDIT_HOME="${WORK}/home"
mkdir -p "${AUDIT_HOME}"
(
  cd "${WORK}/cwd"
  printf 'sk-audit-probe-not-real\n' | \
    PICO_AGENT_HOME="$AUDIT_HOME" HOME="$AUDIT_HOME" \
    timeout 10 "$BIN" login --with-api-key --provider openai >/dev/null 2>&1
) || true
AUTH_JSON="${AUDIT_HOME}/auth.json"
if [[ -f "$AUTH_JSON" ]]; then
  check_mode "$AUTH_JSON" 600
  echo "  auth.json mode: $(stat -c '%a' "$AUTH_JSON")"
else
  echo "  WARN: login produced no auth.json (skipped permission check)"
fi

# Thread-host catalog: only assert on files the host creates itself. A
# pre-existing world-writable directory is out of scope here (the host cannot
# safely chmod foreign directories); the host must at least create its own
# catalog dir at 0700 and its JSON files at 0600.
CATALOG_ROOT="${WORK}/catalog-home"
(
  cd "${WORK}/cwd"
  PICO_AGENT_HOME="$CATALOG_ROOT" HOME="$CATALOG_ROOT" \
    PICO_AGENT_DB_DSN="${WORK}/perm.db" JWT_SECRET="$(openssl rand -hex 32)" CI= \
    timeout 8 "$BIN" app-server --thread-host >/dev/null 2>&1
) || true
CATALOG_DIR="${CATALOG_ROOT}/desktop"
if [[ -d "$CATALOG_DIR" ]]; then
  check_mode "$CATALOG_DIR" 700
  for j in "$CATALOG_DIR"/*.json; do
    [[ -e "$j" ]] && check_mode "$j" 600
  done
  echo "  host catalog dir mode: $(stat -c '%a' "$CATALOG_DIR")"
else
  echo "  WARN: thread host produced no catalog dir (skipped permission check)"
fi
[[ "$perm_fail" -eq 0 ]] || { echo "FAIL: $perm_fail permission finding(s)"; exit 1; }

echo "[4/4] Auditing TUI streaming callbacks for thread-safety discipline..."
"$ROOT/tests/e2e/verify_callback_thread_safety.sh"

echo "PASS verify_security_audit"