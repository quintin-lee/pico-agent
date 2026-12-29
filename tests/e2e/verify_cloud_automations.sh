#!/usr/bin/env bash
# E2E verification for the server-side cloud automation scheduler (V002):
# registers a first admin on a throwaway database, exercises the full HTTP
# surface (/api/ai/automations CRUD + manual run + run history), and asserts
# the scheduler ticker fires an interval definition without any client.
#
# Run after any change touching:
#   sql/migrations/sqlite/V002__cloud_automations.sql
#   src/application/automation/cloud_automation_scheduler.c
#   src/common/schedule_cron.c
#   src/common/worker_pool.c
#   src/infrastructure/repositories/cloud_automation_repo_impl.c
#   src/interfaces/http/controllers/cloud_automation_controller.c
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# shellcheck source=tests/common/unit_test_helper.sh
source "$ROOT/tests/common/unit_test_helper.sh"

BIN="${PICO_AGENT_BIN:-$ROOT/build/pico-agent}"
if [[ ! -x "$BIN" ]]; then
  echo "ERROR: backend binary not found at $BIN; run ./scripts/build.sh first" >&2
  exit 1
fi

WORK="$(mktemp -d /tmp/pico-cloud-auto-e2e.XXXXXX)"
PORT="${CLOUD_AUTO_E2E_PORT:-18931}"
BASE="http://127.0.0.1:${PORT}"
cleanup() {
  if [[ -n "${SRV_PID:-}" ]] && kill -0 "$SRV_PID" 2>/dev/null; then
    kill "$SRV_PID" 2>/dev/null || true
    wait "$SRV_PID" 2>/dev/null || true
  fi
  rm -rf "$WORK"
}
trap cleanup EXIT

echo "[1/6] Starting serve on a throwaway database (port ${PORT})..."
JWT_SECRET="cloud-auto-e2e-zebra-42-quantum-umbrella-9" \
API_ENCRYPTION=off \
PICO_AGENT_DB_DSN="${WORK}/pico-agent.db" \
  "$BIN" serve --port "$PORT" >"${WORK}/serve.log" 2>&1 &
SRV_PID=$!

for _ in $(seq 1 30); do
  if curl -sf "${BASE}/healthz" >/dev/null 2>&1; then break; fi
  sleep 0.5
done
curl -sf "${BASE}/healthz" >/dev/null || { echo "ERROR: serve failed to start"; tail -20 "${WORK}/serve.log"; exit 1; }

echo "[2/6] Registering first admin and obtaining a JWT..."
TOKEN="$(curl -sf -X POST "${BASE}/api/auth/register" \
  -H 'Content-Type: application/json' \
  -d '{"username":"e2eadmin","password":"e2e-secret-123"}' \
  | python3 -c 'import sys,json;print(json.load(sys.stdin)["data"]["token"])')"
[[ -n "$TOKEN" ]] || { echo "ERROR: registration failed"; exit 1; }
AUTH="Authorization: Bearer ${TOKEN}"

echo "[3/6] Validating input rules..."
# Business errors return HTTP 200 with a non-zero envelope code; assert the
# envelope, not the HTTP status.
BODY="$(curl -sf -X POST "${BASE}/api/ai/automations" \
  -H "$AUTH" -H 'Content-Type: application/json' -d '{"name":"x","prompt":"y"}')"
echo "$BODY" | grep -q '"code":0' && { echo "ERROR: create without schedule accepted: $BODY"; exit 1; }
# Invalid cron -> rejected.
BODY="$(curl -sf -X POST "${BASE}/api/ai/automations" -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"name":"x","prompt":"y","schedule":{"kind":"cron","expr":"not a cron"}}')"
echo "$BODY" | grep -q '"code":0' && { echo "ERROR: invalid cron accepted: $BODY"; exit 1; }
# Unauthenticated access -> rejected.
curl -s "${BASE}/api/ai/automations" | grep -q '"code":1001\|Bearer token required' \
  || { echo "ERROR: unauthenticated list accepted"; exit 1; }

echo "[4/6] Creating an interval automation and verifying persistence..."
CREATE_RES="$(curl -sf -X POST "${BASE}/api/ai/automations" \
  -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"name":"E2E ticker","prompt":"say hello from the server","schedule":{"kind":"interval","expr":"60000"}}')"
AID="$(echo "$CREATE_RES" | python3 -c 'import sys,json;print(json.load(sys.stdin)["data"]["id"])')"
[[ -n "$AID" ]] || { echo "ERROR: create returned no id: $CREATE_RES"; exit 1; }
LIST_RES="$(curl -sf "${BASE}/api/ai/automations" -H "$AUTH")"
echo "$LIST_RES" | grep -q '"name":"E2E ticker"' \
  || { echo "ERROR: created automation not listed (name corrupted?): $LIST_RES"; exit 1; }
echo "$LIST_RES" | grep -q '"prompt":"say hello from the server"' \
  || { echo "ERROR: prompt corrupted in storage: $LIST_RES"; exit 1; }

echo "[5/6] Manual run records a run row..."
curl -sf -X POST "${BASE}/api/ai/automations/${AID}/run" -H "$AUTH" >/dev/null
sleep 2
RUNS="$(curl -sf "${BASE}/api/ai/automations/${AID}/runs" -H "$AUTH")"
echo "$RUNS" | grep -q '"status"' \
  || { echo "ERROR: no run recorded after manual trigger: $RUNS"; exit 1; }
# No AI provider is configured in this sandbox, so the run legitimately ends
# failed (runtime error); the contract under test is that a run row exists.
echo "  run recorded: $(echo "$RUNS" | python3 -c 'import sys,json;r=json.load(sys.stdin)["data"]["items"][0];print(r["status"], r.get("error") or "")')"

echo "[6/6] Ticker fires the interval definition without a client..."
# Wait past the 60s interval (plus ticker jitter); the server must fire on its
# own and advance last_run_at / next_run_at. Poll via the authenticated API
# (the script has no sqlite3 dependency) instead of reading the DB file.
DEADLINE=$((SECONDS + 90))
LAST="0"
TOKEN2="$(curl -sf -X POST "${BASE}/api/auth/login" -H 'Content-Type: application/json' -d '{"username":"e2eadmin","password":"e2e-secret-123"}' | python3 -c 'import sys,json;print(json.load(sys.stdin)["data"]["token"])')"
AUTH2="Authorization: Bearer ${TOKEN2}"
while (( SECONDS < DEADLINE )); do
  LAST="$(curl -sf "${BASE}/api/ai/automations" -H "$AUTH2" | AID="$AID" python3 -c 'import sys,json,os
items=json.load(sys.stdin)["data"]["items"]
print(next((str(i["last_run_at"]) for i in items if i["id"]==os.environ["AID"]), "0"))' 2>/dev/null || echo 0)"
  if [[ "$LAST" != "0" && -n "$LAST" ]]; then
    echo "  ticker fired: last_run_at=${LAST}"
    break
  fi
  sleep 3
done
[[ "$LAST" != "0" && -n "$LAST" ]] || { echo "ERROR: ticker never fired within 90s"; tail -20 "${WORK}/serve.log"; exit 1; }
# After firing, next_run_at must advance past now (interval rescheduled).
NEXT="$(curl -sf "${BASE}/api/ai/automations" -H "$AUTH2" | AID="$AID" python3 -c 'import sys,json,os
items=json.load(sys.stdin)["data"]["items"]
print(next((str(i["next_run_at"]) for i in items if i["id"]==os.environ["AID"]), "0"))')"
NOW_MS="$(date +%s%3N)"
(( NEXT > NOW_MS )) || { echo "ERROR: next_run_at not advanced (${NEXT} <= ${NOW_MS})"; exit 1; }
echo "  rescheduled: next_run_at=${NEXT}"

# Update + delete round-trip.
curl -sf -X PUT "${BASE}/api/ai/automations/${AID}" -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"enabled":false}' >/dev/null
curl -sf -X DELETE "${BASE}/api/ai/automations/${AID}" -H "$AUTH" >/dev/null
curl -sf "${BASE}/api/ai/automations" -H "$AUTH" | grep -q '"items":\[\]' \
  || { echo "ERROR: delete did not remove the automation"; exit 1; }

echo "[7/7] Unit tests for the shared schedule math and worker pool..."
for unit in schedule_cron_units worker_pool_units; do
  bin="${WORK}/test_${unit}"
  pico_build_unit_test "$ROOT/tests/unit/test_${unit}.c" "$bin"
  "$bin"
done

echo "PASS verify_cloud_automations"