# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.2.0] - 2026-12-31

Second tagged release: 175 commits over three days (2026-12-28 → 2026-12-31).
Focus areas were the server-owned cloud automation stack, a major security and
memory-safety hardening pass, a large test/CI expansion (fuzz harness, dynamic
sandbox isolation tests, coverage anti-regression gate), and the first phase of
the Files & Rich Previews work. The product version is now unified across every
manifest under a single `VERSION` source of truth.

### Release Highlights

- **Cloud Automations (server-owned)**: SQLite-backed scheduler with atomic
  due claiming (V002/V003 migrations), CRUD + manual-run + history HTTP routes,
  run events streamed over SSE, per-definition IANA timezone for cron schedules,
  and the web client migrated off the browser localStorage ticker onto the
  server API with a one-time migration prompt.
- **Security & memory safety**: closed the ExecPolicy shell-wrapper `--rcfile`
  bypass and `env -S` / arithmetic-substitution escapes; fail-closed bwrap argv
  when masks or protected binds cannot fit; worker-teardown double-free race;
  borrowed-JSON-pointer-after-free in automations; SVG previews rendered via
  data-URI `img` instead of inline HTML; coding tools rejected on the remote
  MCP surface; JWT entropy gate with actionable guidance; OAuth mock gated
  behind test mode; rate-limit 429 instead of warm-bucket eviction.
- **Testing & CI**: seed-deterministic parser fuzz harness (cron / JSON /
  unified-diff / UTF-8) clean under ASan/UBSan; dynamic bwrap + Landlock sandbox
  runtime-isolation suite (network `--unshare-net`, private `/tmp` tmpfs,
  credential-dir masking, READ_ONLY/WORKSPACE_WRITE/DANGER boundaries) that
  fails closed instead of silently skipping; coverage anti-regression gate
  (percentage-based, environment-normalized) running on master pushes and pull
  requests; full unit sweep now runs in BOTH the release and sanitize legs; CI
  runners install bubblewrap and enable unprivileged user namespaces so the
  sandbox suite exercises a real backend.
- **Files & Rich Previews (Phase 5 start)**: Files tab with tree, previews and
  git overlay; workspace file list/read RPCs for the Files browser.
- **Coding tools**: batch paths for `read_file`, GB18030/GBK encoding
  preservation, structured review findings + impact plan, per-turn execution
  policy restrictions, background task ledger persisted across daemon restarts,
  compaction precompute sidecars with lifecycle validation.
- **TUI / desktop**: clipboard image paste (Ctrl+V) with async system-clipboard
  fetch, image downscaling before encoding, configurable vision timeout, git
  mutation intent classification, welcome banner redesign with ASCII spark
  wordmark, dedicated monochrome tray icon, macOS notification permission.
- **Versioning**: single `VERSION` file is the source of truth; CMake, CLI
  `--version`, web `package.json`, desktop `Cargo.toml`/`Cargo.lock`/
  `tauri.conf.json`, and every C-side product-version broadcast (serverInfo /
  initialize / doctor / host info) are unified at 0.2.0 and enforced by
  `scripts/check_version.sh` (wired into `release.sh` before tagging).

### Fixed — search / find fallback engine

- Search fallback now compiles regex patterns (was literal-only), honors the
  `literal` flag (rg `-F`), supports whole-file multiline dotall matching, and
  drains ALL overflow lines into the spill file (was: first overflow only).
- Spill writes clamp the remaining budget BEFORE any subtraction — a previous
  version wrapped `size_t` to a huge value near a full spill file and turned the
  head write into an out-of-bounds read (memory safety; ASan-verified).
- Workspace file finder honors `.gitignore` in the no-rg walk fallback, and a
  subdirectory's `.gitignore` now propagates to its whole subtree (was: lost for
  descendants, leaking ignored files into results).
- LSP transport frame unit tests free the read buffer (was: 98 KB leaked in 12
  allocations, surfaced by the sanitize-leg sweep under LSan).

### Infrastructure

- `VERSION` single-source-of-truth file + `scripts/check_version.sh` consistency
  gate; `release.sh` bumps every manifest (CMake, CLI, web, desktop
  `Cargo.toml`/`Cargo.lock`/`tauri.conf.json`, C-side broadcasts, TUI e2e
  assertion) and verifies agreement before tagging.
- Coverage gate is percentage-based and environment-normalized (the instrumented
  denominator differs between the local gcc 16 and CI gcc 13 builds), with a
  committed baseline and a hard floor.

## [0.1.0] - 2026-12-28

First tagged release: a self-hosted, local-first general-purpose AI agent
runtime in a single C23 binary (`serve` / `cli` / `exec` / `app-server` /
`runner` / `mcp-server`) with a React 19 web client and a Tauri v2 desktop
shell. 399 commits over six days (2026-12-22 → 2026-12-28).

### Release Highlights (post-first-tag polish)

- **Docs & tooling**: `CHANGELOG.md`, `CONTRIBUTING.md`, documentation index
  (`docs/README.md`), testing guide (`docs/development/testing.md`), CLI and
  configuration reference pages; `scripts/release.sh` release helper; README
  split into overview + `docs/` pages.
- **Memory safety**: `thread_host` catalog save double-free fixed
  (ASan-confirmed heap-use-after-free); direct unit tests added for
  AES-256-GCM/TOTP/SSRF guards and the unified coding-tools gate.
- **Desktop parity with TUI**: per-turn model and reasoning-effort pickers
  (with the `reasoning_effort` snake_case contract fix), shell tool calls
  rendered as terminal cards with live output streaming, assistant output
  streaming indicators, and shell polish (draggable sidebar resizer,
  theme-token colors, skeleton loading, motion-safe animations).
- **TUI**: thinking blocks share one reasoning header with char-count
  badges and terminal-width-safe folds; shell tools show colored exit
  badges and stdout previews; thinking mode enabled by default.
- **Security & structure**: bounded `snprintf` replaces manual-size `strcpy`
  (activating `_FORTIFY_SOURCE`); five 500-line boundary files pre-split;
  guard enforces Rust size thresholds and reports `SKIP` on empty scans.
- **CI**: Linux sidecar built on ubuntu-24.04 for the C23 toolchain; csilk
  v2.0.4 pinned; updater signing-key handling hardened.

### Added — Runtime & Agent Core

- **Coding agent runtime**: segmented LLM loop with budget wrap-up, retry
  with `Retry-After` + jitter backoff, mixed-batch parallel tool scheduling
  (read-only partition, up to 8-way), per-call hash deduplication, and
  immediate cancellation across LLM calls, subagents, and tools.
- **Coding tools** (Codex parity): `read_file` (slices/indentation mode),
  `write_file`, multi-file `apply_patch` with fuzzy/V4A matching and inline
  verify, `find_files`, `file_outline`, `list_dir`, concurrent `run_checks`,
  `update_plan`, `web_search`/`fetch`, `view_image`, background shell
  sessions and PTY shells, `request_user_input`.
- **Subagents**: full subagent engine with definition discovery
  (`.codex/agents/*`), task-aware automatic routing and role inference,
  git worktree isolation, layered config, and sandbox integration.
- **Context management**: tiered context compaction (runtime/CLI/TUI/
  app-server), prompt caching with cached-token accounting, overflow
  compaction, auto-compaction triggers.
- **Sessions**: SQLite-authoritative session store with ghost-commit
  undo/rewind snapshots, fsync/flock durability, session search/prune/
  fork/export, and same-second ordering tie-breaks.
- **Memories**: local cross-session memory store, context injection, and
  management tools.
- **MCP**: pooled stdio + HTTP MCP session pools, tools pagination and
  annotations, prompts/resources endpoints, live progress notifications,
  and LLM-safe tool-name sanitization.

### Added — Security & Sandboxing

- **Sandbox**: bwrap-first isolation with automatic Landlock LSM fallback;
  unified mount plans with `.git`/worktree write protection, credential
  masking, and read-only `.pico-agent`/`.codex` mounts; shell env scrubbing.
- **ExecPolicy**: Codex `.rules` parser, chained rule matching, shell
  parsing hardening, and approval gating with per-project policy clamping
  against `requirements.toml` ceilings.
- **Remote boundary**: default `serve` never exposes host coding tools;
  Runner has a server-side sandbox-mode ceiling; `serve` rejects empty/weak
  `JWT_SECRET`; auth via JWT + TOTP + OAuth device flow.

### Added — Interfaces

- **TUI**: fullscreen Codex-style interface — welcome card, live status
  row, rich markdown, diff stats, 50+ slash commands (`/model`, `/effort`,
  `/review`, `/rewind`, `/compact`, `/mcp`, `/skills`, `/plan`, …),
  interactive modals, prompt queueing, mid-turn steering, mouse drag
  selection with auto-copy, `Ctrl+R` search, `Ctrl+G` editor, and
  collapsed exploration grouping.
- **CLI**: `serve`/`cli`/`exec`/`resume`/`fork`/`review`/`mcp-server`/
  `runner` subcommands, Codex config.toml parity, `@file` line-range
  mentions, exec policy checks, login/logout, completion.
- **app-server**: JSON-RPC 2.0 stdio sidecar (100+ methods: turn control,
  sessions, workspaces, config, MCP CRUD, memories, doctor, automations)
  with async RPC workers.
- **Web client**: React 19 chat UI with streaming markdown, thinking
  display, tool-call cards, approval/input/elicitation interaction cards,
  runner UI, and Docker Compose deployment.
- **Desktop (Tauri v2)**: thread workbench with sidebar project/thread
  navigation, right context panel (diff/worktrees/checkpoints/PRs/
  memories), local host bridge, system tray, autostart, native
  notifications, and a signed updater channel.

### Infrastructure

- CMake ≥ 3.16 build with `-std=c23`, strict warnings, and
  `PICO_SANITIZE` ASan/UBSan toggle; `vibe.sh` quiet wrapper for build /
  unit / e2e / sanitize / guard / auto-plan workflows.
- SQLite migrations with an idempotent consolidated `V001__baseline.sql`.
- OpenTelemetry OTLP/HTTP JSON trace + metrics exporter.
- GitHub Actions CI (build, tests, ASan/UBSan, frontend, desktop) with
  signed multi-platform desktop releases.

[Unreleased]: https://github.com/quintin-lee/pico-agent/compare/v0.2.0...HEAD
[0.2.0]: https://github.com/quintin-lee/pico-agent/releases/tag/v0.2.0
[0.1.0]: https://github.com/quintin-lee/pico-agent/releases/tag/v0.1.0