#!/usr/bin/env bash
# Start pico-agent. Must be run from the project root (config/ and sql/ are relative paths).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="${BIN:-$ROOT/build/pico-agent}"

if [[ -z "${JWT_SECRET:-}" ]]; then
  echo "Error: JWT_SECRET must be set (and must not be the default weak value)" >&2
  exit 1
fi

mkdir -p "$ROOT/data"

export PORT="${PORT:-8080}"
export PICO_AGENT_DB_DSN="${PICO_AGENT_DB_DSN:-./data/pico-agent.db}"

cd "$ROOT"
exec "$BIN" "$@"
