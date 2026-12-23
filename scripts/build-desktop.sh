#!/usr/bin/env bash
# Build the pico-agent Tauri desktop bundle standalone.
# Usage:
#   ./scripts/build-desktop.sh                          # Automatically use Tauri CLI to bundle the current platform
#   ./scripts/build-desktop.sh --bundles deb,appimage   # Specify bundle formats
#   ./scripts/build-desktop.sh --api-base https://...   # Pin the default backend URL
#   ./scripts/build-desktop.sh --binary-only            # Only build a Release single-file binary with embedded frontend
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WEB_DIR="$ROOT/web"
TAURI_DIR="$ROOT/desktop/src-tauri"

BUNDLES=""
BINARY_ONLY=0
API_BASE="${VITE_API_BASE_URL:-}"

usage() {
  cat <<'EOF'
Usage: ./scripts/build-desktop.sh [options]

Options:
  --bundles <list>   Passed to tauri build --bundles (e.g. deb,appimage,rpm,dmg,msi,nsis,all)
  --api-base <url>   Compile-time default backend URL (equivalent to setting VITE_API_BASE_URL)
  --binary-only      Skip bundle creation, only compile the Release executable
  -h, --help         Show help information
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --bundles)
      if [[ $# -lt 2 || -z "$2" ]]; then
        echo "Error: --bundles requires an argument" >&2
        exit 1
      fi
      BUNDLES="$2"
      shift 2
      ;;
    --api-base)
      if [[ $# -lt 2 || -z "$2" ]]; then
        echo "Error: --api-base requires an argument" >&2
        exit 1
      fi
      API_BASE="$2"
      shift 2
      ;;
    --binary-only)
      BINARY_ONLY=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown argument: $1" >&2
      usage >&2
      exit 1
      ;;
  esac
done

if [[ -n "$API_BASE" ]]; then
  export VITE_API_BASE_URL="$API_BASE"
fi

if [[ ! -d "$WEB_DIR/node_modules" ]]; then
  echo "web/node_modules not detected, installing frontend dependencies..."
  if [[ -f "$WEB_DIR/package-lock.json" ]]; then
    npm --prefix "$WEB_DIR" ci
  else
    npm --prefix "$WEB_DIR" install
  fi
fi

if [[ "$BINARY_ONLY" -eq 1 ]]; then
  echo "Building frontend static assets..."
  npm --prefix "$WEB_DIR" run build
  echo "Compiling desktop Release binary..."
  cargo build --release --manifest-path "$TAURI_DIR/Cargo.toml"
  echo "Build complete: $TAURI_DIR/target/release/pico-agent-desktop"
  exit 0
fi

TAURI_CMD=()
if cargo tauri --version >/dev/null 2>&1; then
  TAURI_CMD=(cargo tauri)
elif [[ -x "$WEB_DIR/node_modules/.bin/tauri" ]]; then
  TAURI_CMD=("$WEB_DIR/node_modules/.bin/tauri")
elif command -v tauri >/dev/null 2>&1; then
  TAURI_CMD=(tauri)
else
  cat >&2 <<'EOF'
Error: Tauri v2 CLI not detected.
Please install one of the following first:
  1. cargo install tauri-cli --version "^2"
  2. npm --prefix web install -D @tauri-apps/cli

Or just compile a single-file executable (no installer bundle needed):
  ./scripts/build-desktop.sh --binary-only
EOF
  exit 1
fi

BUILD_ARGS=(build)
if [[ -n "$BUNDLES" ]]; then
  BUILD_ARGS+=(--bundles "$BUNDLES")
fi

echo "Bundling desktop with ${TAURI_CMD[*]} ${BUILD_ARGS[*]}..."
(
  cd "$TAURI_DIR"
  "${TAURI_CMD[@]}" "${BUILD_ARGS[@]}"
)

echo "Bundling complete, output directory: $TAURI_DIR/target/release/bundle/"
