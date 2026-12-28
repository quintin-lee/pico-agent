# Testing Guide

pico-agent uses a three-layer test strategy. Everything is driven through the
quiet wrapper `./scripts/vibe.sh` (low-token output, logs in
`/tmp/pico-vibe-logs/`); raw `tests/e2e/verify_*.sh` scripts remain usable
directly.

## 1. Unit tests (`tests/unit/`)

33 focused C unit tests linked directly against `build/CMakeFiles/pico-agent.dir/src/*.o`
(see `tests/common/unit_test_helper.sh`). **Build before running tests** —
`vibe.sh unit` rebuilds automatically unless `--no-build` is passed.

```bash
./scripts/vibe.sh build
./scripts/vibe.sh unit compact fast_tools        # named targets
./scripts/vibe.sh unit --list                    # discover targets
```

Conventions:

- One file per target: `tests/unit/test_<name>.c` with a plain `main()` and
  `assert()`-based checks; no external test framework.
- Targets are auto-discovered from the filename; `vibe.sh auto` maps changed
  sources to affected unit targets.
- For heap/OOM-path coverage the helper exposes allocation-failure hooks
  (`g_oom_count`); use them when touching allocator-heavy code.

Frontend tests (vitest) live beside the code:

```bash
cd web && npm test                                # vitest run
```

## 2. E2E verification suites (`tests/e2e/`)

20 shell suites that compile and run real scenarios against the built binary,
plus one mock-LLM PTY suite (`verify_tui_e2e.py`). Run the suite matching the
area you changed:

| Area | Suite |
|---|---|
| TUI / CLI (PTY, mock LLM) | `verify_tui.sh` |
| Coding core, tools, patch, sandbox, ExecPolicy, trust | `verify_coding_core.sh` |
| Subagents (parallel, steering, limits, fork) | `verify_subagent.sh` |
| Context compaction | `verify_compact.sh` |
| Fast tools (outline / patch / checks) | `verify_fast_tools.sh` |
| Codex parity / gap tracking / wire format | `verify_codex_*.sh` |
| Desktop `app-server` JSON-RPC | `verify_app_server.sh` |
| Desktop sidecar resolution & thread-host handshake | `verify_desktop_sidecar.sh` |
| Updater channel integrity (latest.json + .sig) | `verify_updater_channel.sh` |
| Cloud (server-side) automation scheduler | `verify_cloud_automations.sh` |
| Thread host catalog / repo / ext | `verify_thread_host*.sh` |
| Runner broker & integration | `verify_runner.sh` |
| Auto-continuation, LSP | `verify_auto_continue*.sh`, `verify_lsp.sh` |

```bash
./scripts/vibe.sh test tui compact --no-build    # via wrapper
./scripts/vibe.sh test --list                    # discover suites
```

Rules:

- Suites link `build/` object files, so a stale build produces misleading
  failures — rebuild first.
- `verify_tui.sh` drives a real PTY through `verify_tui_e2e.py`; it needs a
  working `python3` (unset `PYTHONHOME`/`PYTHONPATH` if the environment
  injects them).

## 3. Memory safety (ASan / LSan / UBSan)

Required when changing memory-, concurrency-, or parsing-core code:

```bash
# Via wrapper (auto-restores the default build afterwards):
./scripts/vibe.sh sanitize smoke                 # or named targets

# Manual:
PICO_SANITIZE=ON ./scripts/build.sh
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
./tests/e2e/verify_<target>.sh
PICO_SANITIZE=OFF ./scripts/build.sh             # always restore
```

## Continuous integration

`.github/workflows/ci.yml` runs the backend build, unit tests, the E2E suites,
ASan/UBSan checks, frontend build/test, and `cargo check` for the desktop
shell. `.github/workflows/desktop-release.yml` builds signed desktop bundles
on `v*` tags.

## File-size guard

`./scripts/vibe.sh guard` enforces the AGENTS.md size policy (C soft 300 /
hard 500 lines, TS/TSX soft 250 / hard 400, Rust soft 300 / hard 500).
Default mode scans only changed files and reports `SKIP` on a clean tree;
use `--all` for a full-repo audit and `--strict` to fail on soft warnings.