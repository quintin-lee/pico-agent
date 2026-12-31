#!/usr/bin/env bash
# pico-agent release helper: bump versions, move CHANGELOG, tag, and push.
#
# Usage:
#   ./scripts/release.sh <version> [--dry-run] [--no-tag] [--no-push] [--skip-verify] [--tag-only]
#
# Steps (each idempotent-checked, aborts on first failure):
#   1. Preflight: clean tree, on a release branch, valid semver, no existing tag.
#   2. Bump versions: VERSION (source of truth) + CMakeLists.txt, src/main.c
#      --version, web/package.json, desktop Cargo.toml/Cargo.lock/tauri.conf.json,
#      C-side product-version broadcasts and the TUI e2e assertion (all must
#      agree before tagging; enforced by scripts/check_version.sh).
#   3. CHANGELOG: rename [Unreleased] -> [version] - date, append a fresh
#      empty [Unreleased] section.
#   4. Verify (unless --skip-verify): guard + unit smoke + web build/test.
#   5. Commit + annotated tag vX.Y.Z.
#   6. Push branch + tag (unless --no-push); CI (desktop-release.yml) builds
#      the signed desktop bundle automatically on the v* tag.
#
# --tag-only: the version bump and CHANGELOG promotion were already committed
# separately (e.g. a dedicated "unify version" commit); skip steps 2-3 and the
# bump commit, but still run preflight, verify, tag and push. Use when the
# release commit and the version-unification commit are distinct.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

DRY_RUN=0
DO_TAG=1
DO_PUSH=1
DO_VERIFY=1
TAG_ONLY=0
VERSION=""

usage() {
  sed -n '2,26p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    -h|--help) usage; exit 0 ;;
    --dry-run) DRY_RUN=1 ;;
    --no-tag) DO_TAG=0 ;;
    --no-push) DO_PUSH=0 ;;
    --skip-verify) DO_VERIFY=0 ;;
    --tag-only) TAG_ONLY=1 ;;
    -*) echo "release: unknown option: $1" >&2; exit 2 ;;
    *)
      if [[ -z "$VERSION" ]]; then VERSION="$1"; else echo "release: extra argument: $1" >&2; exit 2; fi
      ;;
  esac
  shift
done

if [[ -z "$VERSION" ]]; then
  usage
  exit 2
fi

# Strip an optional leading v for convenience.
VERSION="${VERSION#v}"

if ! [[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "release: version must be semver X.Y.Z, got: $VERSION" >&2
  exit 2
fi

TAG="v$VERSION"
DATE="$(date +%Y-%m-%d)"
BRANCH="$(git rev-parse --abbrev-ref HEAD)"

run() {
  if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[dry-run] $*"
  else
    echo "+ $*"
    "$@"
  fi
}

echo "==> Release $TAG (branch: $BRANCH, dry-run: $DRY_RUN)"

# ── 1. Preflight ────────────────────────────────────────────────────────────
if ! git diff --quiet || ! git diff --cached --quiet; then
  echo "release: working tree has uncommitted changes; commit or stash first." >&2
  exit 1
fi
if [[ "$BRANCH" != "master" && "$BRANCH" != "main" && "$BRANCH" != release/* ]]; then
  echo "release: refusing to tag from branch '$BRANCH' (expected master/main/release/*)." >&2
  exit 1
fi
if git rev-parse -q --verify "refs/tags/$TAG" >/dev/null; then
  echo "release: tag $TAG already exists." >&2
  exit 1
fi
if ! git fetch --quiet --tags origin 2>/dev/null; then
  echo "release: warning: could not fetch tags from origin (offline?); continuing." >&2
fi
if git rev-parse -q --verify "refs/tags/$TAG" >/dev/null 2>&1; then
  echo "release: tag $TAG exists on origin; pick a new version." >&2
  exit 1
fi
if [[ ! -f CHANGELOG.md ]]; then
  echo "release: CHANGELOG.md not found; create it first (see docs convention)." >&2
  exit 1
fi
if ! grep -q '^## \[Unreleased\]' CHANGELOG.md; then
  echo "release: CHANGELOG.md has no [Unreleased] section to promote." >&2
  exit 1
fi
if [[ ! -f VERSION ]]; then
  echo "release: VERSION file not found (single source of truth for the product version)." >&2
  exit 1
fi
CURRENT_VERSION="$(tr -d '[:space:]' <VERSION)"
if [[ -z "$CURRENT_VERSION" ]]; then
  echo "release: VERSION file is empty." >&2
  exit 1
fi
if [[ "$CURRENT_VERSION" != "$VERSION" && "$TAG_ONLY" -eq 0 ]]; then
  echo "release: VERSION says $CURRENT_VERSION but you asked for $VERSION; re-run without --tag-only to bump, or pass the current version." >&2
  exit 1
fi
if [[ "$TAG_ONLY" -eq 1 && "$CURRENT_VERSION" != "$VERSION" ]]; then
  echo "release: --tag-only but VERSION ($CURRENT_VERSION) != requested ($VERSION); nothing was pre-bumped." >&2
  exit 1
fi

# ── 2. Version bumps ────────────────────────────────────────────────────────
# VERSION is the single source of truth (scripts/check_version.sh enforces it);
# every manifest below must end up agreeing with it after the bump.
# --tag-only skips the whole bump section (versions were pre-committed).
if [[ "$TAG_ONLY" -eq 1 ]]; then
  echo "==> --tag-only: skipping version bump and CHANGELOG promotion."
else

bump_file() {
  local file="$1" from="$2" to="$3"
  if [[ ! -f "$file" ]]; then
    echo "release: missing file: $file" >&2
    exit 1
  fi
  if ! grep -qF "$from" "$file"; then
    echo "release: expected '$from' not found in $file (already bumped?)." >&2
    exit 1
  fi
  run sed -i.bak "s|$from|$to|" "$file"
  run rm -f "${file}.bak"
}

bump_file VERSION "$CURRENT_VERSION" "$VERSION"

CURRENT_CMAKE="$(sed -n 's/^project(pico-agent VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt | head -1)"
CURRENT_CLI="$(sed -n 's/.*printf("pico-agent \([0-9.]*\).*/\1/p' src/main.c | head -1)"
CURRENT_CARGO="$(sed -n 's/^version = "\([0-9.]*\)"/\1/p' desktop/src-tauri/Cargo.toml | head -1)"
CURRENT_TAURI="$(sed -n 's/.*"version": "\([0-9.]*\)".*/\1/p' desktop/src-tauri/tauri.conf.json | head -1)"
CURRENT_WEB="$(sed -n 's/^  "version": "\([0-9.]*\)",$/\1/p' web/package.json | head -1)"

echo "    versions: cmake=$CURRENT_CMAKE cli=$CURRENT_CLI cargo=$CURRENT_CARGO tauri=$CURRENT_TAURI web=$CURRENT_WEB"

for v in "$CURRENT_CMAKE" "$CURRENT_CLI" "$CURRENT_CARGO" "$CURRENT_TAURI" "$CURRENT_WEB"; do
  if [[ -z "$v" ]]; then
    echo "release: could not read current version from one of the version files." >&2
    exit 1
  fi
done

NEW_CMAKE="project(pico-agent VERSION $VERSION LANGUAGES C)"
# The CLI line literally contains backslash-n; build the needle without
# re-escaping it (a doubled backslash would never match the source).
NEW_CLI=$(printf 'printf("pico-agent %s\\n")' "$VERSION")
OLD_CLI_LINE=$(sed -n 's/.*printf("pico-agent \([0-9.]*\)\\n");.*/&/p' src/main.c | head -1)
OLD_CLI=$(sed -n 's/.*printf("pico-agent \([0-9.]*\)\\n");.*/\1/p' src/main.c | head -1)
bump_file CMakeLists.txt \
  "project(pico-agent VERSION $CURRENT_CMAKE LANGUAGES C)" "$NEW_CMAKE"
if [[ -n "$OLD_CLI_LINE" ]]; then
  NEW_CLI_LINE=$(printf '            %s;' "$NEW_CLI")
  bump_file src/main.c "$OLD_CLI_LINE" "$NEW_CLI_LINE"
else
  echo "release: could not locate the --version printf line in src/main.c." >&2
  exit 1
fi
bump_file desktop/src-tauri/Cargo.toml \
  "version = \"$CURRENT_CARGO\"" "version = \"$VERSION\""
bump_file desktop/src-tauri/tauri.conf.json \
  "\"version\": \"$CURRENT_TAURI\"" "\"version\": \"$VERSION\""
bump_file web/package.json \
  "\"version\": \"$CURRENT_WEB\"," "\"version\": \"$VERSION\","

# Cargo.lock: bump only the pico-agent-desktop package block (its version line
# follows the name line), leaving every dependency version untouched.
if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "[dry-run] bump pico-agent-desktop version in desktop/src-tauri/Cargo.lock"
else
  awk -v from="$CURRENT_CARGO" -v to="$VERSION" '
    /^name = "pico-agent-desktop"$/ { inpkg=1; print; next }
    inpkg && /^version = / { print "version = \"" to "\""; inpkg=0; next }
    { print }
  ' desktop/src-tauri/Cargo.lock > desktop/src-tauri/Cargo.lock.tmp \
    && mv desktop/src-tauri/Cargo.lock.tmp desktop/src-tauri/Cargo.lock
fi

# C-side product-version broadcasts (serverInfo / initialize / doctor / host
# info). Bump every "version", "<old semver>" literal in the known broadcast
# call sites; protocolVersion dates and config "v2" markers are not semver and
# are naturally skipped.
BROADCAST_FILES=(
  src/cli/app_server/host/thread_host.c
  src/cli/app_server/host/thread_host_catalog_rpc.c
  src/cli/app_server/app_server_config_read.c
  src/cli/exec/coding_cli_doctor_cmd.c
  src/cli/mcp/mcp_server_main.c
  src/services/ai/tools/mcp/mcp_client.c
  src/interfaces/http/controllers/mcp_server_controller.c
)
for bf in "${BROADCAST_FILES[@]}"; do
  if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[dry-run] bump product-version broadcasts in $bf"
  else
    sed -i.bak -E "s/(\"version\", \")$CURRENT_VERSION(\")/\1$VERSION\2/" "$bf" && rm -f "${bf}.bak"
  fi
done

# The TUI e2e asserts the CLI --version output; keep it in step.
if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "[dry-run] bump CLI version assertion in tests/e2e/verify_tui.sh"
else
  sed -i.bak "s/pico-agent $CURRENT_VERSION\" in r.stdout/pico-agent $VERSION\" in r.stdout/g" tests/e2e/verify_tui.sh \
    && rm -f tests/e2e/verify_tui.sh.bak
fi

fi # end of non---tag-only bump section

# Enforce that every manifest agrees with VERSION before tagging — in BOTH
# modes: a --tag-only release still depends on the pre-committed versions
# being consistent, and this gate is cheap.
if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "[dry-run] scripts/check_version.sh"
else
  ./scripts/check_version.sh
fi

# ── 3. CHANGELOG promotion (skipped under --tag-only) ───────────────────────
if [[ "$TAG_ONLY" -eq 0 ]]; then
  if grep -q "^## \[$VERSION\]" CHANGELOG.md; then
    echo "release: CHANGELOG already has a [$VERSION] section." >&2
    exit 1
  fi
  if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[dry-run] promote CHANGELOG [Unreleased] -> [$VERSION] - $DATE"
  else
    # Insert a fresh empty [Unreleased] right after the header, then rename the
    # old one. Uses awk for portable in-place editing.
    awk -v ver="$VERSION" -v date="$DATE" '
      /^## \[Unreleased\]$/ && !done_unreleased {
        print "## [Unreleased]"
        print ""
        print "## [" ver "] - " date
        done_unreleased=1
        next
      }
      { print }
    ' CHANGELOG.md > CHANGELOG.md.tmp && mv CHANGELOG.md.tmp CHANGELOG.md
  fi
else
  if ! grep -q "^## \[$VERSION\]" CHANGELOG.md; then
    echo "release: --tag-only but CHANGELOG has no [$VERSION] section." >&2
    exit 1
  fi
  echo "==> --tag-only: CHANGELOG already has [$VERSION]; skipping promotion."
fi

# ── 4. Verify ───────────────────────────────────────────────────────────────
if [[ "$DO_VERIFY" -eq 1 ]]; then
  echo "==> Running release verification (guard + unit smoke + web)..."
  ./scripts/vibe.sh guard --all
  ./scripts/vibe.sh unit compact fast_tools path_gate security_core http_safety_units coding_gate cli_vibe
  (cd web && npm run build && npm test)
else
  echo "==> Skipping verification (--skip-verify)."
fi

# ── 5. Commit + tag ─────────────────────────────────────────────────────────
# --tag-only: the version/CHANGELOG were committed separately, so there is
# nothing left to stage — skip the release commit and go straight to tagging.
if [[ "$TAG_ONLY" -eq 0 ]]; then
  run git add CMakeLists.txt src/main.c desktop/src-tauri/Cargo.toml desktop/src-tauri/tauri.conf.json CHANGELOG.md
  run git commit -m "chore(release): 🏷️ cut $TAG"
else
  echo "==> --tag-only: no release commit (versions pre-committed); tagging HEAD."
fi

NOTES_FILE="$(mktemp)"
# The promoted heading reads "## [X.Y.Z] - DATE"; match the prefix, not the
# bare "## [X.Y.Z]" form.
if grep -q "^## \[$VERSION\]" CHANGELOG.md; then
  awk -v ver="$VERSION" '
    index($0, "## [" ver "]") == 1 { capture=1; next }
    capture && /^## \[/ { exit }
    capture { print }
  ' CHANGELOG.md > "$NOTES_FILE" || true
fi

TAG_MSG="pico-agent $TAG"
if [[ -s "$NOTES_FILE" ]]; then
  TAG_MSG="$TAG_MSG

$(cat "$NOTES_FILE")"
fi
if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "[dry-run] git tag -a $TAG"
  rm -f "$NOTES_FILE"
else
  git tag -a "$TAG" -m "$TAG_MSG"
  rm -f "$NOTES_FILE"
  echo "==> Created annotated tag $TAG"
fi

# ── 6. Push ─────────────────────────────────────────────────────────────────
if [[ "$DO_PUSH" -eq 1 ]]; then
  run git push origin "$BRANCH"
  run git push origin "$TAG"
  echo "==> Pushed $BRANCH + $TAG. CI (desktop-release.yml) now builds signed desktop bundles."
else
  echo "==> Skipped push (--no-push). Run: git push origin $BRANCH && git push origin $TAG"
fi

echo "==> Release $TAG complete."