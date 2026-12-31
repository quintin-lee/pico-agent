#!/usr/bin/env bash
# Verify that every manifest advertising the pico-agent product version agrees
# with the single source of truth (the VERSION file). Run after any version
# bump; release.sh calls it automatically before tagging.
#
# Usage: scripts/check_version.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

if [[ ! -f VERSION ]]; then
  echo "check_version: VERSION file not found." >&2
  exit 1
fi
WANT="$(tr -d '[:space:]' <VERSION)"
if [[ ! "$WANT" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "check_version: VERSION is not semver X.Y.Z: '$WANT'" >&2
  exit 1
fi

fail=0
check() {
  local label="$1" got="$2"
  if [[ "$got" != "$WANT" ]]; then
    echo "::error::version mismatch: $label is '$got', VERSION says '$WANT'" >&2
    fail=1
  fi
}

check "CMakeLists.txt" "$(sed -n 's/^project(pico-agent VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt | head -1)"
check "src/main.c (--version)" "$(sed -n 's/.*printf("pico-agent \([0-9.]*\)\\n");.*/\1/p' src/main.c | head -1)"
check "web/package.json" "$(sed -n 's/^  "version": "\([0-9.]*\)",$/\1/p' web/package.json | head -1)"
check "desktop Cargo.toml" "$(sed -n 's/^version = "\([0-9.]*\)"/\1/p' desktop/src-tauri/Cargo.toml | head -1)"
check "desktop tauri.conf.json" "$(sed -n 's/^  "version": "\([0-9.]*\)",$/\1/p' desktop/src-tauri/tauri.conf.json | head -1)"

# Cargo.lock: the pico-agent-desktop package block's version line.
LOCK_VER="$(awk '/^name = "pico-agent-desktop"$/{found=1; next} found && /^version = /{gsub(/version = "|"/,""); print; exit}' desktop/src-tauri/Cargo.lock)"
check "desktop Cargo.lock" "$LOCK_VER"

# C-side product-version broadcasts (serverInfo / initialize / doctor / host
# info). These are string literals, so grep for any that are NOT the wanted
# version among the known broadcast call sites.
for f in \
  src/cli/app_server/host/thread_host.c \
  src/cli/app_server/host/thread_host_catalog_rpc.c \
  src/cli/app_server/app_server_config_read.c \
  src/cli/exec/coding_cli_doctor_cmd.c \
  src/cli/mcp/mcp_server_main.c \
  src/services/ai/tools/mcp/mcp_client.c \
  src/interfaces/http/controllers/mcp_server_controller.c
do
  # Any "version", "<semver>" literal in these files that is not $WANT is a
  # stale broadcast (protocolVersion dates and "v2" config markers are not
  # semver, so they are naturally excluded by the regex).
  stale="$(grep -oE '"version", "[0-9]+\.[0-9]+\.[0-9]+"' "$f" | grep -v "\"$WANT\"" || true)"
  if [[ -n "$stale" ]]; then
    echo "::error::stale product-version broadcast in $f: $stale" >&2
    fail=1
  fi
done

if [[ "$fail" -eq 1 ]]; then
  echo "check_version: FAILED — unify the versions listed above (VERSION is the source of truth)." >&2
  exit 1
fi
echo "check_version: OK — all manifests agree on $WANT"