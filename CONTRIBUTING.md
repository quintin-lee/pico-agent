# Contributing to pico-agent

This guide covers the day-to-day development workflow. Project-wide hard
constraints (architecture boundaries, security rules, file-size policy) live
in [AGENTS.md](AGENTS.md); the testing matrix is documented in
[docs/development/testing.md](docs/development/testing.md).

## Prerequisites

- C23-capable toolchain (GCC 14+ / Clang 18+) and CMake ≥ 3.16
- `csilk`, `csilk-ai`, `cmodel` dependencies (located via `cmake/Find*.cmake`;
  never hardcode local paths)
- Node.js 22+ for the web client; Rust stable for the desktop shell
- `python3` for the PTY E2E suite

## Development loop

Prefer the quiet wrapper — it batches build/test steps and keeps output
compact:

```bash
./scripts/vibe.sh build                # incremental C23 build
./scripts/vibe.sh unit <names...>      # C unit tests (builds first)
./scripts/vibe.sh test <targets...>    # E2E verification suites
./scripts/vibe.sh sanitize <targets>   # ASan/LSan/UBSan run + auto-restore
./scripts/vibe.sh web | desktop        # frontend / desktop checks
./scripts/vibe.sh guard                # file-size policy check
./scripts/vibe.sh auto                 # change-aware: build + affected tests
```

`./scripts/vibe.sh auto --dry-run` previews which steps your working-tree
changes would trigger; `--with-san` adds the sanitizer pass.

## Code conventions

- **C23 strict warnings**: the build must stay warning-free under
  `-Wall -Wextra -Wpedantic -Wformat -Wformat-security -D_FORTIFY_SOURCE=2`.
  Use `./scripts/vibe.sh build --strict` to fail on any warning.
- **File sizes**: C soft 300 / hard 500 lines; TS/TSX soft 250 / hard 400;
  Rust soft 300 / hard 500. Split oversized units into
  `*_internal.c` + `*_priv.h` (C) or hooks/components/utils (TS/Rust).
- **Layer boundaries**: `src/domain/` must not depend on `infrastructure/`,
  `interfaces/`, or `cli/`. Keep new logic out of large files; follow the
  existing split conventions.
- **Memory safety**: every error path must release resources; propagate
  cancellation; avoid dangling raw pointers. Run the sanitizer suite when
  touching allocation, parsing, or threading code.
- **Migrations are append-only**: never edit existing
  `sql/migrations/sqlite/` scripts; add the next `V00N__*.sql`.

## Cross-platform protocol sync

When changing HTTP APIs, SSE events, or the `app-server` JSON-RPC protocol,
update all consumers in the same change:

- `web/src/api/types.ts` and `web/src/coding/localAgent.ts`
- `desktop/src-tauri/src/` (sidecar bridge commands)
- Regenerate protocol schemas:
  `./build/pico-agent app-server generate-json-schema --out docs/protocol/app-server-v2`

## Commit conventions

Single-line Conventional Commits + gitmoji:

```text
<type>(<scope>): <emoji> <imperative lowercase summary>
```

Examples: `feat(tui): ✨ add model picker`, `fix(host): 🐛 stop double-free on
catalog save`, `refactor(core): 📦 split sse_async into control/data planes`.
Check `git log -n 5 --oneline` when unsure. Keep each commit scoped to one
concern; never commit unrelated working-tree changes together.

## Releasing

Maintainers cut releases with:

```bash
./scripts/release.sh <version>          # e.g. 0.2.0
./scripts/release.sh <version> --dry-run
```

The script bumps all four version sources (CMake, CLI `--version`, Cargo,
Tauri config), promotes `CHANGELOG.md` `[Unreleased]` to the new version,
runs verification, commits, and creates an annotated `v<version>` tag whose
note embeds the changelog section. CI builds signed desktop bundles
automatically on `v*` tags. See [CHANGELOG.md](CHANGELOG.md) for the current
release state.

## Getting help

- Architecture docs: [docs/README.md](docs/README.md)
- Design specs and plans: [docs/superpowers/](docs/superpowers/)
- CI definitions: `.github/workflows/`