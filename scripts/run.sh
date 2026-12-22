#!/usr/bin/env bash
# 启动 pico-agent。必须在项目根目录运行（config/ 与 sql/ 为相对路径）。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="${BIN:-$ROOT/build/pico-agent}"

if [[ -z "${JWT_SECRET:-}" ]]; then
  echo "错误: 必须设置 JWT_SECRET（且不能是默认弱口令）" >&2
  exit 1
fi

mkdir -p "$ROOT/data"

export PORT="${PORT:-8080}"
export PICO_AGENT_DB_DSN="${PICO_AGENT_DB_DSN:-./data/pico-agent.db}"

cd "$ROOT"
exec "$BIN" "$@"
