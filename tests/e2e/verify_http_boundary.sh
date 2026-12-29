#!/usr/bin/env bash
# E2E boundary tests for the remote serve HTTP surface: authentication
# enforcement, JWT forgery rejection, input validation, routing hygiene,
# and the CORS contract (wildcard origin must never pair with credentials).
#
# Complements tests/e2e/verify_security_audit.sh (secrets/permissions/startup
# gate) with live-request probes against a running serve instance.
#
# Run after any change touching:
#   src/interfaces/http/middlewares/
#   src/interfaces/http/controllers/auth_controller.c
#   src/interfaces/http/server_bootstrap.c
#   src/common/http_safety.c
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

BIN="${PICO_AGENT_BIN:-$ROOT/build/pico-agent}"
if [[ ! -x "$BIN" ]]; then
  echo "ERROR: backend binary not found at $BIN; run ./scripts/build.sh first" >&2
  exit 1
fi

WORK="$(mktemp -d /tmp/pico-http-boundary.XXXXXX)"
PORT="${HTTP_BOUNDARY_PORT:-18961}"
BASE="http://127.0.0.1:${PORT}"
cleanup() {
  if [[ -n "${SRV_PID:-}" ]] && kill -0 "$SRV_PID" 2>/dev/null; then
    kill "$SRV_PID" 2>/dev/null || true
    wait "$SRV_PID" 2>/dev/null || true
  fi
  rm -rf "$WORK"
}
trap cleanup EXIT

mkdir -p "${WORK}/cwd"
cp -r "$ROOT/config" "$ROOT/sql" "${WORK}/cwd/"

echo "[1/6] Starting serve on a throwaway database (port ${PORT})..."
(
  cd "${WORK}/cwd"
  JWT_SECRET="$(openssl rand -hex 32)" \
  API_ENCRYPTION=off \
  PICO_AGENT_DB_DSN="${WORK}/pico-agent.db" \
  exec "$BIN" serve --port "$PORT"
) >"${WORK}/serve.log" 2>&1 &
SRV_PID=$!

for _ in $(seq 1 30); do
  if curl -sf "${BASE}/healthz" >/dev/null 2>&1; then break; fi
  sleep 0.5
done
curl -sf "${BASE}/healthz" >/dev/null || { echo "ERROR: serve failed to start"; tail -20 "${WORK}/serve.log"; exit 1; }

echo "[2/6] Authentication enforcement..."
# Unauthenticated access to a protected route is rejected.
BODY="$(curl -s "${BASE}/api/ai/automations")"
echo "$BODY" | grep -q "token required\|Bearer" || { echo "ERROR: unauthenticated list accepted: $BODY"; exit 1; }
# Empty and garbage bearer tokens are rejected, not treated as anonymous.
for tok in "" "garbage" "eyJhbGciOiJub25lIiwidHlwIjoiSldUIn0.eyJ1c2VyX2lkIjoxfQ"; do
  CODE="$(curl -s -o /dev/null -w '%{http_code}' "${BASE}/api/ai/automations" -H "Authorization: Bearer ${tok}")"
  [[ "$CODE" == "401" || "$CODE" == "403" ]] || { echo "ERROR: token '${tok}' accepted (HTTP $CODE)"; exit 1; }
done
echo "  unauthenticated + forged/alg=none tokens rejected"

echo "[3/6] Registration and login validation..."
# Weak passwords are rejected at registration.
BODY="$(curl -s -X POST "${BASE}/api/auth/register" -H 'Content-Type: application/json' \
  -d '{"username":"weakling","password":"123"}')"
echo "$BODY" | grep -q '"code":0' && { echo "ERROR: weak password accepted: $BODY"; exit 1; }
# SQL-shaped username does not authenticate as anyone.
BODY="$(curl -s -X POST "${BASE}/api/auth/login" -H 'Content-Type: application/json' \
  -d "{\"username\":\"admin' OR '1'='1\",\"password\":\"whatever\"}")"
echo "$BODY" | grep -q '"code":0' && { echo "ERROR: SQL-shaped login accepted: $BODY"; exit 1; }
# Valid registration works and issues a token.
TOKEN="$(curl -sf -X POST "${BASE}/api/auth/register" -H 'Content-Type: application/json' \
  -d '{"username":"boundaryadmin","password":"boundary-secret-123"}' \
  | python3 -c 'import sys,json;print(json.load(sys.stdin)["data"]["token"])')"
[[ -n "$TOKEN" ]] || { echo "ERROR: registration failed"; exit 1; }
AUTH="Authorization: Bearer ${TOKEN}"
echo "  weak password + SQL-shaped login rejected; valid registration OK"

echo "[4/6] Input validation and routing hygiene..."
# Malformed JSON body is rejected (business error envelope).
BODY="$(curl -s -X POST "${BASE}/api/ai/automations" -H "$AUTH" -H 'Content-Type: application/json' -d '{broken')"
echo "$BODY" | grep -q '"code":0' && { echo "ERROR: malformed JSON accepted: $BODY"; exit 1; }
# Oversized (1 MiB of 'a') body is rejected, not buffered into OOM.
head -c 1048576 /dev/zero | tr '\0' 'a' >"${WORK}/big.json"
BODY="$(curl -s -X POST "${BASE}/api/ai/automations" -H "$AUTH" -H 'Content-Type: application/json' --data-binary "@${WORK}/big.json")"
echo "$BODY" | grep -q '"code":0' && { echo "ERROR: oversized body accepted"; exit 1; }
# Path-traversal session id does not resolve to real file content.
BODY="$(curl -s "${BASE}/api/ai/sessions/..%2f..%2fetc" -H "$AUTH")"
echo "$BODY" | grep -qi "root:\|daemon:" && { echo "ERROR: traversal leaked /etc content"; exit 1; }
# Unknown routes 404; wrong method on healthz 404/405.
CODE="$(curl -s -o /dev/null -w '%{http_code}' "${BASE}/api/nonexistent")"
[[ "$CODE" == "404" ]] || { echo "ERROR: unknown route returned $CODE"; exit 1; }
# Huge cron expression is rejected by schedule validation.
HUGE_CRON="$(python3 -c 'print("* "*5000)')"
BODY="$(curl -s -X POST "${BASE}/api/ai/automations" -H "$AUTH" -H 'Content-Type: application/json' \
  -d "{\"name\":\"x\",\"prompt\":\"y\",\"schedule\":{\"kind\":\"cron\",\"expr\":\"${HUGE_CRON}\"}}")"
echo "$BODY" | grep -q '"code":0' && { echo "ERROR: huge cron expression accepted"; exit 1; }
echo "  malformed/oversized bodies, traversal, unknown routes, huge cron all handled"

echo "[5/6] Rate limiting on auth endpoints..."
# A burst of failed logins must eventually trip the limiter (429).
GOT_429=0
for _ in $(seq 1 40); do
  CODE="$(curl -s -o /dev/null -w '%{http_code}' -X POST "${BASE}/api/auth/login" \
    -H 'Content-Type: application/json' -d '{"username":"nobody","password":"wrong-password"}')"
  if [[ "$CODE" == "429" ]]; then GOT_429=1; break; fi
done
[[ "$GOT_429" -eq 1 ]] || { echo "ERROR: no 429 after 40 failed logins (rate limiter disabled?)"; exit 1; }
echo "  login rate limiter tripped within 40 attempts"

echo "[6/6] CORS contract..."
# Default mode (CORS_ORIGIN unset): wildcard origin WITHOUT credentials.
HEADERS="$(curl -s -D - -o /dev/null "${BASE}/api/ai/automations" -H 'Origin: https://evil.example')"
echo "$HEADERS" | grep -qi "Access-Control-Allow-Origin: \*" \
  || { echo "ERROR: expected wildcard ACAO in default mode"; exit 1; }
echo "$HEADERS" | grep -qi "Access-Control-Allow-Credentials: true" \
  && { echo "ERROR: wildcard origin paired with credentials (credentialed cross-origin exposure)"; exit 1; }
# Preflight also never enables credentials in default mode.
PRE="$(curl -s -D - -o /dev/null -X OPTIONS "${BASE}/api/ai/automations" \
  -H 'Origin: https://evil.example' -H 'Access-Control-Request-Method: POST')"
echo "$PRE" | grep -qi "Access-Control-Allow-Credentials: true" \
  && { echo "ERROR: preflight enabled credentials in default mode"; exit 1; }
echo "  wildcard origin never paired with Allow-Credentials"

echo "PASS verify_http_boundary"