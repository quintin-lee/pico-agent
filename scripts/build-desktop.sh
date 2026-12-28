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

# Stage the backend binary as a Tauri sidecar so bundled apps can spawn
# `pico-agent app-server` without requiring an external installation.
# The sidecar is only bundled when --config sidecar-bundle.conf.json is passed,
# keeping plain `cargo tauri build` (and platforms without a backend build) working.
SIDE_CAR_CONF_ARGS=()
HOST_TRIPLE="$(rustc -Vv | sed -n 's/^host: //p')"
EXE_EXT=""
if [[ "$HOST_TRIPLE" == *windows* ]]; then
  EXE_EXT=".exe"
fi
BACKEND_BIN="$ROOT/build/pico-agent${EXE_EXT}"
if [[ -f "$BACKEND_BIN" ]]; then
  if [[ -z "$HOST_TRIPLE" ]]; then
    echo "Error: could not determine the Rust host target triple." >&2
    exit 1
  fi
  mkdir -p "$TAURI_DIR/binaries"
  install -m 0755 "$BACKEND_BIN" "$TAURI_DIR/binaries/pico-agent-sidecar-${HOST_TRIPLE}${EXE_EXT}"
  SIDE_CAR_CONF_ARGS=(--config "$TAURI_DIR/sidecar-bundle.conf.json")
  echo "Staged backend sidecar for bundling: pico-agent-sidecar-${HOST_TRIPLE}${EXE_EXT}"
else
  echo "Warning: build/pico-agent not found; the bundle will NOT include the backend sidecar." >&2
  echo "         Run ./scripts/build.sh first for a fully self-contained desktop app." >&2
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

# Updater artifacts are signed with a minisign keypair. The public key is
# embedded in tauri.conf.json (plugins.updater.pubkey); bundling requires the
# private key via TAURI_SIGNING_PRIVATE_KEY (and optionally
# TAURI_SIGNING_PRIVATE_KEY_PASSWORD). Generate a keypair once with:
#   cargo tauri signer generate -w ~/.tauri/pico-agent.key
# then copy the printed pubkey into tauri.conf.json and export the key path
# here. Without the key, `tauri build` hard-fails AFTER all bundles are
# produced ("A public key has been found, but no private key"), so fall back
# to TAURI_PRIVATE_KEY_FILE or the default key location automatically.
# NOTE: the key file may be minisign-ENCRYPTED (header line contains
# "rsign encrypted secret key"); in that case TAURI_SIGNING_PRIVATE_KEY_PASSWORD
# is required and we must NOT auto-discover the file (Tauri would otherwise
# prompt interactively and fail with "Wrong password for that key").
key_is_encrypted() { head -n1 "$1" 2>/dev/null | grep -q 'rsign encrypted secret key'; }
if [[ -z "${TAURI_SIGNING_PRIVATE_KEY:-}" && -n "${TAURI_PRIVATE_KEY_FILE:-}" && -f "${TAURI_PRIVATE_KEY_FILE}" ]]; then
  if key_is_encrypted "$TAURI_PRIVATE_KEY_FILE" && [[ -z "${TAURI_SIGNING_PRIVATE_KEY_PASSWORD:-}" ]]; then
    echo "Error: $TAURI_PRIVATE_KEY_FILE is encrypted but TAURI_SIGNING_PRIVATE_KEY_PASSWORD is not set." >&2
    exit 1
  fi
  export TAURI_SIGNING_PRIVATE_KEY="$(cat "$TAURI_PRIVATE_KEY_FILE")"
fi
if [[ -z "${TAURI_SIGNING_PRIVATE_KEY:-}" ]]; then
  for default_key in "$HOME/.tauri/pico-agent.key" "$HOME/.tauri/pico-agent.key.pem"; do
    if [[ -f "$default_key" ]]; then
      if key_is_encrypted "$default_key" && [[ -z "${TAURI_SIGNING_PRIVATE_KEY_PASSWORD:-}" ]]; then
        echo "Warning: $default_key is encrypted; skipping auto-discovery (set TAURI_SIGNING_PRIVATE_KEY_PASSWORD)." >&2
        continue
      fi
      export TAURI_SIGNING_PRIVATE_KEY="$(cat "$default_key")"
      echo "Info: using updater signing key from $default_key" >&2
      break
    fi
  done
fi
if [[ -z "${TAURI_SIGNING_PRIVATE_KEY:-}" ]]; then
  echo "Warning: TAURI_SIGNING_PRIVATE_KEY is not set; updater artifacts will NOT be signed." >&2
  echo "         Releases built without a signature cannot be installed via the auto-update channel." >&2
fi

# linuxdeploy (used for AppImage bundling) loads its appimage plugin from PATH
# as `linuxdeploy-plugin-appimage`. Tauri caches the plugin AppImage under
# ~/.cache/tauri but does not put it on PATH; expose it when the distro's
# linuxdeploy is present but the plugin is missing.
if command -v linuxdeploy >/dev/null 2>&1 && ! command -v linuxdeploy-plugin-appimage >/dev/null 2>&1; then
  cached_plugin="$(find "$HOME/.cache/tauri" -name 'linuxdeploy-plugin-appimage*.AppImage' -type f 2>/dev/null | head -n1)"
  if [[ -n "$cached_plugin" ]]; then
    shim_dir="$(mktemp -d)"
    cp "$cached_plugin" "$shim_dir/linuxdeploy-plugin-appimage"
    chmod +x "$shim_dir/linuxdeploy-plugin-appimage"
    export PATH="$shim_dir:$PATH"
    echo "Info: exposed cached linuxdeploy-plugin-appimage to PATH ($cached_plugin)" >&2
  fi
fi

BUILD_ARGS=(build)
if [[ -n "$BUNDLES" ]]; then
  BUILD_ARGS+=(--bundles "$BUNDLES")
fi
if [[ ${#SIDE_CAR_CONF_ARGS[@]} -gt 0 ]]; then
  BUILD_ARGS+=("${SIDE_CAR_CONF_ARGS[@]}")
fi

echo "Bundling desktop with ${TAURI_CMD[*]} ${BUILD_ARGS[*]}..."
(
  cd "$TAURI_DIR"
  "${TAURI_CMD[@]}" "${BUILD_ARGS[@]}"
)

echo "Bundling complete, output directory: $TAURI_DIR/target/release/bundle/"
