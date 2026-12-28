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

Updater signing environment (used by tauri build):
  TAURI_SIGNING_PRIVATE_KEY_PASSWORD   minisign password for an encrypted private key
  TAURI_SIGNING_PRIVATE_KEY_PASSWORD_ENV   name of an env var holding the password
  TAURI_SIGNING_PRIVATE_KEY_PASSWORD_FILE  path to a file holding the password (first line)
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

# ── Updater signing ─────────────────────────────────────────────────────────────
# Updater artifacts are signed with a minisign keypair. The public key is
# embedded in tauri.conf.json (plugins.updater.pubkey); bundling requires the
# private key via TAURI_SIGNING_PRIVATE_KEY (and optionally
# TAURI_SIGNING_PRIVATE_KEY_PASSWORD).
#
# Password resolution (highest priority first):
#   1. TAURI_SIGNING_PRIVATE_KEY_PASSWORD              set directly
#   2. TAURI_SIGNING_PRIVATE_KEY_PASSWORD_FILE         file whose first line is the password
#   3. TAURI_SIGNING_PRIVATE_KEY_PASSWORD_ENV          name of an env var holding the password
#
# When no password is available AND the discovered key is encrypted, the script
# generates a temporary config override that strips the updater pubkey and
# disables createUpdaterArtifacts so Tauri never prompts for a password.
# (Tauri auto-discovers ~/.tauri/pico-agent.key*.pem regardless of what the
# script exports; the override prevents the prompt at the Tauri level.)

key_is_encrypted() {
  local head_line
  head_line="$(head -n1 "$1" 2>/dev/null || true)"
  # Modern tauri-cli writes the key as a single base64 line whose decoded
  # content is `untrusted comment: rsign encrypted secret key\n<key>`.
  # Older formats keep the comment on the first line in plaintext.
  if printf '%s' "$head_line" | grep -q 'rsign encrypted secret key'; then
    return 0
  fi
  if printf '%s' "$head_line" | base64 -d 2>/dev/null | grep -q 'rsign encrypted secret key'; then
    return 0
  fi
  return 1
}

# Return 0 if $1 is a minisign key we can use without a password prompt.
key_is_usable() {
  local key_file="$1"
  if ! key_is_encrypted "$key_file"; then
    return 0
  fi
  # Encrypted key: need at least one password source
  if [[ -n "${TAURI_SIGNING_PRIVATE_KEY_PASSWORD:-}" ]]; then
    return 0
  fi
  if [[ -n "${TAURI_SIGNING_PRIVATE_KEY_PASSWORD_ENV:-}" && -n "${!TAURI_SIGNING_PRIVATE_KEY_PASSWORD_ENV:-}" ]]; then
    return 0
  fi
  if [[ -n "${TAURI_SIGNING_PRIVATE_KEY_PASSWORD_FILE:-}" && -f "${TAURI_SIGNING_PRIVATE_KEY_PASSWORD_FILE:-}" ]]; then
    return 0
  fi
  return 1
}

# Resolve the minisign password from convenience env vars. Tauri itself only
# reads TAURI_SIGNING_PRIVATE_KEY_PASSWORD; the *_FILE / *_ENV forms are
# indirections so the secret need not be baked into the build script.
resolve_signing_password() {
  if [[ -n "${TAURI_SIGNING_PRIVATE_KEY_PASSWORD:-}" ]]; then
    return 0
  fi
  if [[ -n "${TAURI_SIGNING_PRIVATE_KEY_PASSWORD_FILE:-}" ]]; then
    if [[ ! -f "$TAURI_SIGNING_PRIVATE_KEY_PASSWORD_FILE" ]]; then
      echo "Error: signing password file '$TAURI_SIGNING_PRIVATE_KEY_PASSWORD_FILE' does not exist." >&2
      return 1
    fi
    local pw
    pw="$(tr -d '\r\n' < "$TAURI_SIGNING_PRIVATE_KEY_PASSWORD_FILE" | head -n1)"
    if [[ -z "$pw" ]]; then
      echo "Error: signing password file '$TAURI_SIGNING_PRIVATE_KEY_PASSWORD_FILE' is empty." >&2
      return 1
    fi
    export TAURI_SIGNING_PRIVATE_KEY_PASSWORD="$pw"
    echo "Info: signing password read from $TAURI_SIGNING_PRIVATE_KEY_PASSWORD_FILE" >&2
  elif [[ -n "${TAURI_SIGNING_PRIVATE_KEY_PASSWORD_ENV:-}" ]]; then
    if [[ -z "${!TAURI_SIGNING_PRIVATE_KEY_PASSWORD_ENV:-}" ]]; then
      echo "Error: ${TAURI_SIGNING_PRIVATE_KEY_PASSWORD_ENV} is set but the variable it points to is empty." >&2
      return 1
    fi
    export TAURI_SIGNING_PRIVATE_KEY_PASSWORD="${!TAURI_SIGNING_PRIVATE_KEY_PASSWORD_ENV}"
    echo "Info: signing password read from environment variable ${TAURI_SIGNING_PRIVATE_KEY_PASSWORD_ENV}" >&2
  fi
  return 0
}
resolve_signing_password || exit 1

# Extra --config overrides appended to the tauri build invocation.
EXTRA_CONF_ARGS=()

# 1) Try TAURI_PRIVATE_KEY_FILE (explicit key path)
if [[ -z "${TAURI_SIGNING_PRIVATE_KEY:-}" && -n "${TAURI_PRIVATE_KEY_FILE:-}" && -f "${TAURI_PRIVATE_KEY_FILE}" ]]; then
  if ! key_is_usable "$TAURI_PRIVATE_KEY_FILE"; then
    echo "Error: $TAURI_PRIVATE_KEY_FILE is encrypted but no signing password is available." >&2
    echo "       Set TAURI_SIGNING_PRIVATE_KEY_PASSWORD, TAURI_SIGNING_PRIVATE_KEY_PASSWORD_ENV," >&2
    echo "       or TAURI_SIGNING_PRIVATE_KEY_PASSWORD_FILE before running this script." >&2
    exit 1
  fi
  export TAURI_SIGNING_PRIVATE_KEY="$(cat "$TAURI_PRIVATE_KEY_FILE")"
fi

# 2) Auto-discover from default key locations
if [[ -z "${TAURI_SIGNING_PRIVATE_KEY:-}" ]]; then
  for default_key in "$HOME/.tauri/pico-agent.key" "$HOME/.tauri/pico-agent.key.pem"; do
    if [[ -f "$default_key" ]]; then
      if key_is_usable "$default_key"; then
        export TAURI_SIGNING_PRIVATE_KEY="$(cat "$default_key")"
        echo "Info: using updater signing key from $default_key" >&2
        break
      else
        echo "Warning: $default_key is encrypted; skipping auto-discovery (provide a signing password via environment)." >&2
      fi
    fi
  done
fi

# 3) No usable key: strip updater signing from Tauri's config so it never prompts.
#    Tauri auto-discovers ~/.tauri/pico-agent.key*.pem internally regardless of
#    what we export; the override is the only way to prevent the prompt.
if [[ -z "${TAURI_SIGNING_PRIVATE_KEY:-}" ]]; then
  NO_SIGN_CONF="$(mktemp /tmp/pico-tauri-no-sign-XXXXXX.json)"
  cat > "$NO_SIGN_CONF" <<'EOJ'
{
  "plugins": { "updater": { "pubkey": "" } },
  "bundle": { "createUpdaterArtifacts": false }
}
EOJ
  EXTRA_CONF_ARGS=(--config "$NO_SIGN_CONF")
  echo "Info: no usable signing key found; updater artifacts will be unsigned." >&2
  echo "      (auto-update channel disabled for this build)." >&2
  echo "      Set TAURI_SIGNING_PRIVATE_KEY_PASSWORD (or _ENV / _FILE) to enable signing." >&2
fi

# ── linuxdeploy AppImage plugin shim ───────────────────────────────────────────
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

# ── Assemble and run tauri build ──────────────────────────────────────────────
BUILD_ARGS=(build)
if [[ -n "$BUNDLES" ]]; then
  BUILD_ARGS+=(--bundles "$BUNDLES")
fi
if [[ ${#SIDE_CAR_CONF_ARGS[@]} -gt 0 ]]; then
  BUILD_ARGS+=("${SIDE_CAR_CONF_ARGS[@]}")
fi
if [[ ${#EXTRA_CONF_ARGS[@]} -gt 0 ]]; then
  BUILD_ARGS+=("${EXTRA_CONF_ARGS[@]}")
fi

echo "Bundling desktop with ${TAURI_CMD[*]} ${BUILD_ARGS[*]}..."
(
  cd "$TAURI_DIR"
  # shellcheck disable=SC2068
  "${TAURI_CMD[@]}" "${BUILD_ARGS[@]}"
)

echo "Bundling complete, output directory: $TAURI_DIR/target/release/bundle/"
