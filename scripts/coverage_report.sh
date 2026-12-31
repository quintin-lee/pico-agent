#!/usr/bin/env bash
# Run all unit test suites against the coverage-instrumented build and print
# the lowest-coverage hotspots. Usage: scripts/coverage_report.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

COV_DIR="${COV_DIR:-$ROOT/build-cov}"
if [[ ! -d "$COV_DIR" ]]; then
  echo "coverage build dir not found: $COV_DIR (see README for setup)" >&2
  exit 1
fi

# Resolve dependency paths from the COVERAGE build's own cache. The CI coverage
# job configures only build-cov (no plain build/), so reading build/CMakeCache.txt
# would fail and leave the link vars empty -> every test fails to link -> 0 files.
CACHE="$COV_DIR/CMakeCache.txt"
if [[ ! -f "$CACHE" ]]; then
  echo "coverage CMakeCache.txt not found: $CACHE" >&2
  exit 1
fi
CB="$(grep '^CSILK_BUILD_DIR:' "$CACHE" | cut -d= -f2)"
CAB="$(grep '^CSILK_AI_BUILD_DIR:' "$CACHE" | cut -d= -f2)"
CM="$(grep '^CMODEL_BUILD_DIR:' "$CACHE" | cut -d= -f2)"
CSR="$(grep '^CSILK_ROOT:' "$CACHE" | cut -d= -f2)"
CAR="$(grep '^CSILK_AI_ROOT:' "$CACHE" | cut -d= -f2)"
CMR="$(grep '^CMODEL_ROOT:' "$CACHE" | cut -d= -f2)"

cd "$COV_DIR"
find . -name "*.gcda" -delete 2>/dev/null || true

OBJS=$(find CMakeFiles/pico-agent.dir/src -name '*.o' ! -name 'main.c.o')
echo "  [diag] COV_DIR=$COV_DIR objs=$(printf '%s\n' $OBJS | grep -c . ) tests=$(printf '%s\n' "$ROOT"/tests/unit/test_*.c | grep -c . )"
# libcsilk-db.a may reference libpq (PQconnectdb/PQsocket/PQflush) when csilk is
# built with PostgreSQL support. Link -lpq only when the archive actually needs
# it, mirroring unit_test_helper.sh, so the coverage link works on runners that
# have libpq and on those that do not.
EXTRA_DB_LIBS=""
if nm -u "$CB/libcsilk-db.a" 2>/dev/null | grep -q 'PQconnectdb'; then
  EXTRA_DB_LIBS="-lpq"
fi

LIBS="-Wl,--start-group $CB/libcsilk-base.a $CB/libcsilk-db.a $CB/libcsilk-http.a \
$CB/libcsilk-app.a $CB/libcsilk-middleware.a $CB/libcsilk-runtime.a $CB/libyyjson.a \
$CAB/libcsilk_ai.a $CM/libcmodel.a -lssl -lcrypto -lcurl -luv -lnghttp2 -lllhttp \
-lyaml -lsqlite3 $EXTRA_DB_LIBS -lpthread -ldl -lm -Wl,--end-group"
INC="-I$ROOT/src -I$CSR/include -I$CB/include -I$CAR/packages/ai/include -I$CMR/include"

# Pick the C standard flag the local gcc actually understands. CI runners ship
# GCC 13 (no -std=c23, only -std=c2x); local dev machines may have GCC 14+ with
# -std=c23. Probe once instead of hardcoding, mirroring unit_test_helper.sh.
C_STD_FLAG="-std=c23"
if ! gcc -std=c23 -x c -fsyntax-only /dev/null >/dev/null 2>&1; then
  C_STD_FLAG="-std=c2x"
fi

echo "  [diag] C_STD_FLAG=$C_STD_FLAG"

for src in "$ROOT"/tests/unit/test_*.c; do
  t="$(basename "$src" .c)"
  # Skip suites that need a live server/binary rather than object linking.
  case "$t" in
    test_cli_vibe|test_tui_e2e) continue ;;
  esac
  bin="/tmp/covrun_$t"
  if ! gcc "$C_STD_FLAG" -D_GNU_SOURCE --coverage $INC "$src" $OBJS -L"$CB" $LIBS -o "$bin" 2>/tmp/covrun_err_$t.log; then
    echo "  [diag] gcc failed for $t: $(tail -3 /tmp/covrun_err_$t.log | tr '\n' ' ')"
  else
    "$bin" >/dev/null 2>&1 || echo "  (non-zero exit: $t)"
  fi
  rm -f "$bin" /tmp/covrun_err_$t.log
done

python3 - "$ROOT" <<'PY'
import subprocess, re, glob, os, sys
root = sys.argv[1]
os.chdir(os.path.join(root, "build-cov"))
objs = sorted(glob.glob("CMakeFiles/pico-agent.dir/src/**/*.c.o", recursive=True))
file_re = re.compile("File.{0,3}[\u2018\u2019']([^\u2019']+)")
line_re = re.compile(r"([\d.]+)%\s*[(\uFF08]\s*共\s*(\d+)\s*行[)\uFF09]|Lines executed:\s*([\d.]+)% of (\d+)")
total = covered = 0
stats = {}
for o in objs:
    r = subprocess.run(["gcov", "-n", o], capture_output=True, text=True)
    for b in re.split("(?=File.{0,3})", r.stdout):
        mf, ml = file_re.search(b), line_re.search(b)
        if not mf or not ml:
            continue
        f = mf.group(1)
        if "/src/" not in f or "/csilk/" in f or "/cmod/" in f:
            continue
        pct = float(ml.group(1) or ml.group(3)); n = int(ml.group(2) or ml.group(4))
        k = f.replace(root + "/", "")
        if n * pct / 100 > stats.get(k, (0, 0))[0]:
            stats[k] = (n * pct / 100, n)
for _, (cov, n) in stats.items():
    total += n; covered += int(round(cov))
print(f"FILES: {len(stats)}")
print(f"LINES: {covered}/{total} = {100*covered/max(total,1):.1f}%")
print("\nLowest-coverage files >120 lines (by uncovered lines):")
rows = [(f, c, n, n - int(round(c))) for f, (c, n) in stats.items() if n > 120 and 100*c/n < 45]
for f, c, n, unc in sorted(rows, key=lambda x: -x[3])[:20]:
    print(f"  {100*c/n:5.1f}%  {n:5d}L  {unc:5d} unc  {f}")
PY