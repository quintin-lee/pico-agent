#!/usr/bin/env bash
# Thread-safety gate for TUI streaming callbacks (defense-in-depth review gate).
#
# Background: the TUI runs its render loop on the main thread while the coding
# turn streams through worker threads. Every streaming callback in
# src/cli/tui/coding_tui_callbacks*.c that touches shared app state MUST hold
# app->state_lock for the whole critical section (see the tui_on_* contract in
# coding_tui_priv.h). A new callback that forgets the lock is a data race that
# no functional test will catch — this gate makes "new consumer without a lock
# audit" fail loudly at review/CI time.
#
# The check is deliberately conservative (regex-level, not semantic):
#   1. Every tui_on_* callback definition must appear in a TU that also locks
#      app->state_lock (or explicitly opts in via a `// thread-safety: n/a`
#      marker comment on the definition, for callbacks that provably only
#      touch thread-local data).
#   2. Every callback declaration added to coding_tui_priv.h must have a
#      matching definition, so a dangling contract cannot accumulate.
#
# Run after any change touching:
#   src/cli/tui/coding_tui_callbacks*.c
#   src/cli/tui/coding_tui_priv.h
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

CB_SOURCES=(src/cli/tui/coding_tui_callbacks.c
            src/cli/tui/coding_tui_callbacks_lifecycle.c
            src/cli/tui/coding_tui_callbacks_prompt.c)

fail=0

echo "[1/2] Auditing tui_on_* callback definitions for state_lock discipline..."
for f in "${CB_SOURCES[@]}"; do
  [[ -f "$f" ]] || { echo "ERROR: expected callback TU missing: $f"; fail=$((fail + 1)); continue; }
  # Definitions look like: "tui_on_<name>(" at column 0 (return type on the
  # previous line), possibly preceded by the opt-in marker comment.
  while IFS= read -r line; do
    fn="${line%%(*}"
    # Locate the definition start (2 lines above: return type + name line).
    ln="$(grep -n "^${fn}(" "$f" | head -1 | cut -d: -f1)"
    [[ -n "$ln" ]] || continue
    ctx="$(sed -n "$((ln - 3)),$((ln + 40))p" "$f")"
    if ! grep -q 'pthread_mutex_lock(&app->state_lock)' <<<"$ctx" \
      && ! grep -q 'thread-safety: n/a' <<<"$ctx"; then
      echo "ERROR: $f:${ln}: ${fn} touches shared state without state_lock"
      echo "       (hold app->state_lock for the whole critical section, or mark"
      echo "        'thread-safety: n/a' on the definition if it only touches thread-local data)"
      fail=$((fail + 1))
    fi
  done < <(grep -oE '^tui_on_[a-z_]+\(' "$f" | sort -u)
done
[[ "$fail" -eq 0 ]] || { echo "FAIL: $fail callback thread-safety finding(s)"; exit 1; }
echo "  all callback definitions hold state_lock (or opted out explicitly)"

echo "[2/2] Cross-checking callback contracts in coding_tui_priv.h..."
# Every "extern void tui_on_*" declared in the private header must be defined
# in one of the callback TUs above; an undeclared contract means the header
# and implementation drifted apart.
decls="$(grep -oE 'extern void (tui_on_[a-z_]+)\(' src/cli/tui/coding_tui_priv.h | grep -oE 'tui_on_[a-z_]+' | sort -u)"
drift=0
for d in $decls; do
  if ! grep -qE "^${d}\(" "${CB_SOURCES[@]}"; then
    echo "ERROR: ${d} declared in coding_tui_priv.h but never defined in callback TUs"
    drift=$((drift + 1))
  fi
done
[[ "$drift" -eq 0 ]] || { echo "FAIL: $drift callback contract drift finding(s)"; exit 1; }
echo "  all declared callbacks have definitions ($(wc -w <<<"$decls") contracts checked)"

echo "PASS verify_callback_thread_safety"