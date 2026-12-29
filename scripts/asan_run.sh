#!/usr/bin/env bash
# Run pico-agent under AddressSanitizer for heap-corruption debugging.
#
# Why this wrapper exists: on machines with a system-wide /etc/ld.so.preload
# (e.g. libeagleaudithook.so), that library loads BEFORE libasan, and ASan
# aborts with "ASan runtime does not come first in initial library list".
# This script overrides LD_PRELOAD so libasan is first, which is the only
# way to get a usable ASan report in that environment.
#
# Usage:
#   ./scripts/asan_run.sh [pico-agent args...]
# Requires an ASan-instrumented build: PICO_SANITIZE=ON ./scripts/build.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="${ROOT}/build/pico-agent"

if [[ ! -x "$BIN" ]]; then
  echo "ERROR: $BIN not found. Build with: PICO_SANITIZE=ON ./scripts/build.sh" >&2
  exit 1
fi

# Locate libasan (path varies by distro/gcc version).
ASAN_LIB="$(gcc -print-file-name=libasan.so 2>/dev/null || true)"
if [[ -z "$ASAN_LIB" || ! -f "$ASAN_LIB" ]]; then
  for cand in /usr/lib/libasan.so.8 /usr/lib/libasan.so.6 /usr/lib/libasan.so; do
    if [[ -f "$cand" ]]; then ASAN_LIB="$cand"; break; fi
  done
fi
if [[ -z "$ASAN_LIB" || ! -f "$ASAN_LIB" ]]; then
  echo "ERROR: libasan.so not found; install the ASan runtime." >&2
  exit 1
fi

# Verify the binary is actually ASan-instrumented. (Avoid `nm | grep -q`:
# grep -q exits on first match, SIGPIPEs nm, and pipefail would flag it.)
if ! nm "$BIN" 2>/dev/null | grep -cE "__asan_(report|init)" | grep -qE "^[1-9]"; then
  echo "WARNING: $BIN does not look ASan-instrumented." >&2
  echo "         Rebuild with: PICO_SANITIZE=ON ./scripts/build.sh" >&2
fi

export LD_PRELOAD="$ASAN_LIB"
# detect_leaks=0 keeps focus on memory errors; halt_on_error stops at the
# first overflow so the report points at the write site, not a later free.
export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1:halt_on_error=1:malloc_context_size=30}"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}"

echo "[asan_run] libasan: $ASAN_LIB" >&2
echo "[asan_run] LD_PRELOAD override active (system preload bypassed)" >&2
exec "$BIN" "$@"