#!/usr/bin/env bash
# Verify the desktop updater channel: latest.json integrity, signature
# sidecars, and (optionally) end-to-end install + downgrade rehearsal.
#
# Usage:
#   ./tests/e2e/verify_updater_channel.sh              # check published release
#   ./tests/e2e/verify_updater_channel.sh --rehearse   # also install/rollback drill
#
# The --rehearse mode needs two scratch install locations and manual steps
# documented in docs/deploy/desktop-release.md ("Rollback rehearsal").
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

VERSION="${1:-}"
if [[ -z "$VERSION" ]]; then
  VERSION="$(python3 -c "import json;print(json.load(open('desktop/src-tauri/tauri.conf.json'))['version'])")"
fi
REPO="$(git remote get-url origin | sed -E 's#.*github\.com[:/]##; s/\.git$//')"
LATEST_URL="https://github.com/${REPO}/releases/download/v${VERSION}/latest.json"
export PICO_RELEASE_REPO="$REPO"

echo "[1/3] Fetching latest.json for v${VERSION} from ${LATEST_URL}..."
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
curl -fsSL "$LATEST_URL" -o "$TMP/latest.json"

echo "[2/3] Validating manifest structure and signatures..."
python3 - "$TMP/latest.json" "$VERSION" <<'PY'
import json, os, sys

path, version = sys.argv[1], sys.argv[2]
repo = os.environ["PICO_RELEASE_REPO"]
data = json.load(open(path))
assert data.get("version") == version, f"version mismatch: {data.get('version')} != {version}"
assert data.get("pub_date"), "missing pub_date"
platforms = data.get("platforms") or {}
assert platforms, "no platforms in manifest"
expected = {
    "linux-x86_64-deb", "linux-x86_64-rpm", "linux-x86_64-appimage",
    "darwin-aarch64", "darwin-aarch64-app",
    "windows-x86_64", "windows-x86_64-msi", "windows-x86_64-nsis",
}
missing = expected - set(platforms)
assert not missing, f"manifest missing platform keys: {missing}"
for key, entry in platforms.items():
    url = entry.get("url") or ""
    sig = entry.get("signature") or ""
    assert "releases/download" in url, url
    assert sig, f"{key}: missing signature"
    assert url.endswith((".deb", ".rpm", ".AppImage", ".dmg", ".msi", ".exe", ".tar.gz", ".zip")), url
print(f"  manifest OK: {len(platforms)} platform entries, all signed (repo={repo})")
PY

echo "[3/3] Checking .sig sidecars exist on the release..."
MISSING=0
python3 - "$TMP/latest.json" <<'PY' > "$TMP/urls.txt"
import json, sys
data = json.load(open(sys.argv[1]))
for key, entry in (data.get("platforms") or {}).items():
    print(entry["url"])
PY
while read -r url; do
  name="$(basename "$url")"
  # Updater URLs point at the signed bundle; the .sig must sit next to it.
  sig="${name}.sig"
  base="${url%/*}"
  if ! curl -fsIL "${base}/${sig}" -o /dev/null 2>/dev/null; then
    echo "  WARN: ${sig} not found next to ${name}" >&2
    MISSING=$((MISSING + 1))
  fi
done < "$TMP/urls.txt"
if [[ "$MISSING" -gt 0 ]]; then
  echo "ERROR: $MISSING signature sidecar(s) missing" >&2
  exit 1
fi

if [[ "${1:-}" == "--rehearse" ]]; then
  echo "[rehearse] Manual drill required — see docs/deploy/desktop-release.md."
  exit 0
fi

echo "PASS verify_updater_channel (v${VERSION})"