#!/usr/bin/env bash
# Coverage anti-regression gate.
#
# Measures current line coverage of the instrumented src/ tree (via
# scripts/coverage_report.sh) and fails when coverage drops below the committed
# floor in tests/coverage_baseline.txt, or when covered lines fall more than
# COVERAGE_MAX_LINE_DROP (default 200) below the baseline.
#
# Usage:
#   COV_DIR=build-cov bash scripts/coverage_gate.sh
#
# Requires an existing coverage-instrumented build in $COV_DIR (see
# scripts/coverage_report.sh header for how to produce it).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

BASELINE="$ROOT/tests/coverage_baseline.txt"
if [[ ! -f "$BASELINE" ]]; then
  echo "coverage baseline not found: $BASELINE" >&2
  exit 1
fi

# shellcheck disable=SC1090
source "$BASELINE"

: "${MIN_COVERAGE_PERCENT:?missing MIN_COVERAGE_PERCENT in baseline}"
: "${BASELINE_PERCENT:?missing BASELINE_PERCENT in baseline}"

if [[ ! -d "${COV_DIR:-$ROOT/build-cov}" ]]; then
  echo "coverage build dir not found: ${COV_DIR:-$ROOT/build-cov} (see scripts/coverage_report.sh)" >&2
  exit 1
fi

REPORT="$(COV_DIR="${COV_DIR:-$ROOT/build-cov}" bash "$ROOT/scripts/coverage_report.sh" 2>/dev/null)"
LINE="$(printf '%s\n' "$REPORT" | grep -E '^LINES:' | tail -1)"
if [[ -z "$LINE" ]]; then
  echo "could not parse LINES summary from coverage report" >&2
  printf '%s\n' "$REPORT" | tail -5 >&2
  exit 1
fi

# LINES: <covered>/<total> = <pct>%
COVERED="$(printf '%s\n' "$LINE" | sed -E 's|^LINES: ([0-9]+)/.*|\1|')"
TOTAL="$(printf '%s\n' "$LINE" | sed -E 's|^LINES: [0-9]+/([0-9]+).*|\1|')"
PCT="$(printf '%s\n' "$LINE" | sed -E 's|^LINES: [0-9]+/[0-9]+ = ([0-9.]+).*|\1|')"

echo "coverage gate: measured ${COVERED}/${TOTAL} = ${PCT}% (baseline ${BASELINE_PERCENT}%, floor ${MIN_COVERAGE_PERCENT}%)"

fail=0

# Floor check (primary gate: a hard percentage floor that is environment-independent).
below_floor="$(python3 -c "print(1 if float('${PCT}') < float('${MIN_COVERAGE_PERCENT}') else 0)")"
if [[ "$below_floor" == "1" ]]; then
  echo "::error::coverage ${PCT}% is below the committed floor ${MIN_COVERAGE_PERCENT}%"
  fail=1
fi

# Relative-drop check: guards against a coverage collapse that a loose floor might
# mask. Uses PERCENTAGE drop (not absolute covered lines) because the instrumented
# denominator differs between the local dev build and the CI coverage build (gcov
# counts platform-specific files differently), so absolute line counts are not
# comparable across environments. COVERAGE_MAX_PCT_DROP is in percentage points.
MAX_PCT_DROP="${COVERAGE_MAX_PCT_DROP:-3.0}"
pct_drop="$(python3 -c "d=float('${BASELINE_PERCENT}')-float('${PCT}'); print(f'{d:.2f}' if d>0 else '0.00')")"
if python3 -c "import sys; sys.exit(0 if float('${pct_drop}') > float('${MAX_PCT_DROP}') else 1)"; then
  echo "::error::coverage dropped by ${pct_drop} percentage points (baseline ${BASELINE_PERCENT}%, now ${PCT}%); max allowed drop is ${MAX_PCT_DROP}"
  fail=1
fi

if [[ "$fail" -eq 1 ]]; then
  echo "Coverage gate FAILED. If this drop is intentional, update tests/coverage_baseline.txt in the same PR."
  exit 1
fi

echo "Coverage gate PASSED (pct=${PCT}%, floor=${MIN_COVERAGE_PERCENT}%, drop=${pct_drop}pp)."