#!/usr/bin/env python3
"""Static guard: flag borrowed-JSON-pointer-after-free candidates in src/.

The csilk_json_* accessors return borrowed pointers into the document's
string pool / node tree. Using such a pointer after csilk_json_free(doc) is
a heap-use-after-free (one real instance was found and fixed in
cloud_automation_scheduler_run_now, 2026-12-29). This scanner reports
candidates where a borrowed pointer is declared, the owning document is
freed within a short forward window, and the pointer is referenced again
after that free.

Findings are heuristics, not proof: the later use may live on an early
return path that never executes, or the variable may be reassigned. Review
each hit manually; exit non-zero only when --strict is passed and hits
remain, so CI can adopt it incrementally as the debt burns down.

Usage:
  python3 tests/common/borrow_after_free_scan.py [src-dir] [--strict]
"""
import re
import sys
from pathlib import Path

BORROW_RE = re.compile(
    r'(?:const\s+)?char\s*\*\s*(\w+)\s*=\s*csilk_json_get(?:_string|_object|array)?\s*\(\s*(\w+)\s*,')
NUMBORROW_RE = re.compile(
    r'(?:int64_t|double|bool|size_t|int)\s+(\w+)\s*=\s*(?:db_get_(?:int|num|bool|str)|csilk_json_as_(?:int64|bool))\s*\(\s*(\w+)\s*[,)]')
FREE_RE = re.compile(r'csilk_json_free\s*\(\s*(\w+)\s*\)\s*;')


def scan_file(path: Path):
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return []
    hits = []
    borrows = []
    for i, ln in enumerate(lines):
        for m in BORROW_RE.finditer(ln):
            borrows.append((i, m.group(1), m.group(2)))
        for m in NUMBORROW_RE.finditer(ln):
            borrows.append((i, m.group(1), m.group(2)))
    for bline, var, doc in borrows:
        for j in range(bline + 1, min(bline + 120, len(lines))):
            fm = FREE_RE.search(lines[j])
            if not (fm and fm.group(1) == doc):
                continue
            for k in range(j + 1, min(j + 60, len(lines))):
                tail = lines[k]
                if not re.search(rf'\b{re.escape(var)}\b', tail):
                    continue
                # Skip re-declarations/assignments of the same variable.
                if re.search(
                        rf'(?:const\s+)?(?:char|int64_t|double|bool|size_t|int)\s*\*?\s*{re.escape(var)}\s*=',
                        tail):
                    continue
                hits.append((path, bline + 1, var, doc, j + 1, k + 1, tail.strip()))
            break
    return hits


def main():
    args = [a for a in sys.argv[1:] if a != "--strict"]
    strict = "--strict" in sys.argv[1:]
    root = Path(args[0] if args else "src")
    total = 0
    for p in sorted(root.rglob("*.c")):
        for path, bl, var, doc, fl, ul, text in scan_file(p):
            total += 1
            print(f"{path}:{bl}: borrowed '{var}' from '{doc}', freed at :{fl}, "
                  f"used at :{ul}: {text[:90]}")
    if total:
        print(f"\n{total} candidate(s) — review manually (heuristic scan, "
              f"early-return false positives expected).")
    else:
        print("no borrowed-pointer-after-free candidates found")
    return 1 if (strict and total) else 0


if __name__ == "__main__":
    sys.exit(main())