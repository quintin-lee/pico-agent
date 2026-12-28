# AGENTS.md - pico-agent engineering constraints

This file only guides and constrains AI agents; it does not contain the full feature specification (see `README.md`).

## 1. Project layout and directory boundaries

Single-binary C23 backend (`serve` / `cli` / `exec` / `app-server` / `runner` / `mcp-server`) + React 19/TS/Vite frontend (`web/`) + Tauri v2 desktop shell (`desktop/src-tauri/`).

- `src/domain/`: domain entities and repository interfaces, **must not** depend backwards on `infrastructure/`, `interfaces/`, `cli/`.
- `src/application/`: use-case orchestration (`ai` / `auth` / `mcp` / `notification` / `skill` / `task`).
- `src/infrastructure/`: config (`db_config`, `key_manager`, `secret`), SQLite repository implementations and database guards.
- `src/interfaces/http/`: HTTP/SSE/MCP/Runner controllers, server bootstrap and `middlewares/`.
- `src/services/ai/`: AI runtime, coding tools, sandbox/ExecPolicy, subagents, memory, models, tracing and workflows.
- `src/cli/`: CLI subcommands, TUI, configuration, sessions, `app-server`, `mcp-server`, `runner`.
- `src/common/`: common infrastructure modules, DB/JWT/SSE/HTTP security and crypto helpers.
- `web/src/`: frontend code shared by Web and Tauri (`web/dist/` is used directly as the desktop `frontendDist`).
- `desktop/src-tauri/`: Tauri shell, system capabilities and `app-server` sidecar bridge.
- `sql/migrations/sqlite/`: SQLite migration scripts; the historical `V001..V020` chain is consolidated into the single idempotent baseline `V001__baseline.sql` (next script is `V002__*.sql`).

## 2. Hard security and architecture constraints

- **Remote / local security boundary**: the default remote HTTP chat API (`serve`) **must not** expose host coding tools; they may only be enabled in explicit local modes (`cli`, `exec`, `resume`, `fork`, `review`, `mcp-server`, `app-server`, `runner`).
- **No downgrading sandbox or trust**: never bypass or weaken `bwrap`/Landlock isolation, `.git`/worktree write protection, `.pico-agent`/`.codex`/`.agents` read-only mounts, ExecPolicy rule validation, or untrusted workspace restrictions.
- **Secrets and sensitive files**: never write or commit real secrets, `.env`, `data/*.db`, or plaintext `api_key` in `config/ai.json` (use `${ENV_VAR}` or `AI_API_KEY`); keep `auth.json` at mode `0600`; `serve` must reject empty/weak `JWT_SECRET`.
- **Migrations are append-only**: never modify existing `sql/migrations/sqlite/` scripts (including the consolidated `V001__baseline.sql`); schema changes must add the next versioned migration (`V002__*.sql` onwards). Databases carrying a pre-consolidation `V001..V020` ledger are automatically converged onto `V001__baseline.sql` on startup (with `./scripts/rebase_sqlite_baseline.sh` available for offline rebase with a timestamped backup).
- **Module cohesion and private boundaries**: avoid piling new logic into large files; follow the existing split conventions and isolate internal symbols with `*_internal.h` / `*_priv.h` / `*_shared.h`.

## 3. Coding and change conventions

- **Strict C23 warnings**: the backend uses `-std=c23` and must keep zero new warnings under `-Wall -Wextra -Wpedantic -Wformat -Wformat-security -D_FORTIFY_SOURCE=2`.
- **File size thresholds**: avoid oversized translation units and components.
  - C files: **soft warning at 300 lines**, **mandatory split at 500 lines**.
    - 300–500 lines: reviewer must justify why not split (e.g., single FSM, protocol codec table).
    - > 500 lines: split into `*_internal.c` + `*_priv.h` + public header; isolate internal symbols.
  - TypeScript/TSX files: **soft warning at 250 lines**, **mandatory split at 400 lines**.
  - Rust (`desktop/src-tauri/src/*.rs`): **soft warning at 300 lines**, **mandatory split at 500 lines**.
    - 250–400 lines: reviewer must justify (e.g., single page component, no reusable logic).
    - > 400 lines: extract hooks, stores, sub-components, or utility modules.
  - Rationale: C compilation-unit / symbol-visibility costs and TS hot-reload / type-inference performance both grow super-linearly with file size.
- **Memory and cancellation safety**: when dealing with heap allocation, string parsing, file/process handles, multithreading or streaming callbacks, ensure all error paths release resources without leaks, avoid dangling raw pointers, and propagate cancellation correctly.
- **Decoupled dependency paths**: `CMakeLists.txt` collects `src/*.c` via `file(GLOB_RECURSE ... CONFIGURE_DEPENDS)` and locates `csilk` / `csilk-ai` / `cmodel` via `cmake/Find*.cmake`; never hardcode absolute local dependency paths.
- **Cross-platform protocol sync**: when changing HTTP APIs, SSE events or the `app-server` JSON-RPC protocol, check and update `web/src/api/types.ts`, `web/src/coding/localAgent.ts` and `desktop/src-tauri/src/` accordingly.
- **Workspace hygiene**: never roll back, delete or overwrite uncommitted changes unrelated to the current task; do not directly edit build artifact directories such as `build/`, `data/`, `web/dist/`, `desktop/src-tauri/target/`.

## 4. Build and verification (by area of change)

`tests/e2e/verify_*.sh` compiles and runs unit tests by linking directly against `build/CMakeFiles/pico-agent.dir/src/*.o`, so **build before running tests**.

- **Quiet vibe-coding wrapper (preferred to save tokens)**:
  - Build: `./scripts/vibe.sh build` (add `--strict` to fail on warnings, `--reconfigure` to force CMake reconfigure)
  - Unit tests: `./scripts/vibe.sh unit <name...>` (e.g. `compact fast_tools`, `--no-build` to skip rebuild)
  - Verify suites: `./scripts/vibe.sh test <targets|smoke|main|all...>` (`--fail-fast`, `--list`)
  - Memory safety: `./scripts/vibe.sh sanitize <targets|smoke|main...>` (ASan/LSan/UBSan + auto-restore default build)
  - Frontend / Desktop: `./scripts/vibe.sh web` | `./scripts/vibe.sh desktop` (`--test` for `cargo test`)
  - File-size guard: `./scripts/vibe.sh guard` (`--all` to scan full repo, `--strict` to fail on soft warnings)
  - Guard soft-warning policy is incremental by design: default mode scans only changed files (reports `SKIP` when the working tree is clean, never a misleading empty `PASS`); full-repo soft-warning debt is triaged via `guard --all` batches, while hard violations always fail.
  - Change-aware auto plan: `./scripts/vibe.sh auto` (`--dry-run`, `--base <ref>`, `--with-san`)
  - Arbitrary command: `./scripts/vibe.sh run --label <name> -- <cmd...>`
  - Logs are written to `/tmp/pico-vibe-logs/` (auto-pruned); pass `-v`/`--verbose` for full output.
- **Release**: `./scripts/release.sh <version>` bumps CMake/CLI/desktop versions, promotes `CHANGELOG.md` `[Unreleased]` to the new version, verifies (guard + unit smoke + web), commits, and creates an annotated `v<version>` tag; `--dry-run` previews, `--skip-verify`/`--no-push` skip stages. CI (`desktop-release.yml`) builds signed desktop bundles automatically on `v*` tags.
- **Backend build**: `./scripts/build.sh`
- **Memory safety checks (when changing memory/concurrency/parsing core)**:
  - `PICO_SANITIZE=ON ./scripts/build.sh`
  - `ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 ./tests/e2e/verify_<target>.sh`
  - Restore the default build after testing: `PICO_SANITIZE=OFF ./scripts/build.sh`
- **Run the verification script matching the affected area**:
  - TUI / CLI: `./tests/e2e/verify_tui.sh`
  - Coding core / tools / sandbox / policy / config: `./tests/e2e/verify_coding_core.sh`
  - Subagents: `./tests/e2e/verify_subagent.sh`
  - Context compaction: `./tests/e2e/verify_compact.sh`
  - Fast tools (outline / patch / checks): `./tests/e2e/verify_fast_tools.sh`
  - Codex parity: `./tests/e2e/verify_codex_parity.sh`
  - Desktop `app-server`: `./tests/e2e/verify_app_server.sh`
  - Runner: `./tests/e2e/verify_runner.sh`
- **Frontend verification**: `cd web && npm run build` (includes `tsc --noEmit`)
- **Desktop verification**: `cd desktop/src-tauri && cargo check`

## 5. Git and delivery constraints

- Commit messages follow the repository's single-line Conventional Commits + gitmoji format: `<type>(<scope>): <emoji> <imperative lowercase summary>` (e.g. `feat(scope): ✨ ...`, `feat(tui): 🎨 ...`, `fix(scope): 🐛 ...`, `perf(scope): ⚡ ...`, `refactor(scope): 📦 ...`, `chore(scope): ♻️ ...`; check `git log -n 5 --oneline` when unsure).
- Do not run `git commit`, `git push` or destructive git operations unless explicitly requested by the user.
- When delivering results, truthfully report the build/test commands run and any uncovered areas; never falsely claim passing.
