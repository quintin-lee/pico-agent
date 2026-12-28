# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Fixed

- **CI**: gate unix-only editor checks and pin csilk v2.0.4 for CI builds.
- **Memory safety**: `thread_host` catalog save double-freed the JSON document
  attached via `csilk_json_add_array`/`add_object` ownership transfer
  (heap-use-after-free, ASan-confirmed); items are now deep-copied before
  attach (`thread_host_catalog.c`).
- **Desktop chat contract**: `turn/start` now sends `reasoning_effort`
  (snake_case) matching the app-server parser — the camelCase key was
  silently dropped, so per-turn effort never took effect.
- **Web design tokens**: defined the missing `--surface` token that 13
  desktop CSS rules referenced, restoring panel/surface layering in both
  themes.
- **TUI**: folded thinking bodies now fit the terminal width (no hard
  wraps that break selection geometry); shell exit summaries no longer
  duplicate between the header badge and the error elbow.
- **Scripts**: `vibe.sh guard` reports `SKIP` instead of a misleading empty
  `PASS` when there are no changed files to scan; updater signing-key
  auto-discovery now refuses encrypted minisign keys and exposes the cached
  linuxdeploy AppImage plugin during desktop bundling.

### Changed

- **Desktop composer**: per-turn model and reasoning-effort pickers are now
  available (parity with the TUI `/model` and `/effort`), loaded from
  `workspace/models/list` + `workspace/config/read` and persisted across
  restarts.
- **Tool call rendering (web + TUI)**: shell-family tool calls render as
  terminal cards — `$ command` line, separated stdout/stderr panels, colored
  `exit N` badges, sandbox backend and hint surfacing, and live
  `tool/output` streaming with sticky auto-follow on web.
- **TUI thinking blocks**: consecutive folds share one `◆ Reasoning` header
  with an inline char-count badge; thinking mode is enabled by default.
- **Security**: manual-size `strcpy` calls replaced with bounded `snprintf`
  copies so `_FORTIFY_SOURCE` checks apply; the remote/local coding-tools
  gate is unified into a single shared helper with one rejection contract.
- **File-size governance**: five 500-line boundary translation units
  pre-split into internal units (`sse_async`, `coding_sandbox_path`,
  `coding_tui_mermaid_canvas`, `local_agent.rs`, etc.); guard now enforces
  Rust size thresholds (soft 300 / hard 500).

### Added

- **Desktop shell**: draggable sidebar resizer with persisted width, view
  transition animations, slim scrollbars, `:focus-visible` outlines, modal
  enter animation with `prefers-reduced-motion` support, and a shimmer
  skeleton for history loading.
- **Desktop assistant output**: streaming typing indicator, auto-expanding
  reasoning panel, and per-message copy/model footer.
- **Cloud automations**: server-side scheduled automations via the remote
  serve pipeline, parallel board for active threads/subagents, and a
  unified review inbox.
- **Docs**: `AGENTS.md` documents the incremental guard policy and Rust size
  thresholds.

### Tests

- Direct unit tests for AES-256-GCM/TOTP envelope/SSRF guards
  (`test_security_core`), the unified coding-tools gate
  (`test_coding_gate`), tool-output streaming reducer and shell-exec
  parsing (vitest).
- ASan/LSan/UBSan smoke suite green; `verify_tui`, `verify_app_server`,
  `verify_runner`, `verify_thread_host*` suites pass.

## [0.1.0] - 2026-12-28

First tagged release: a self-hosted, local-first general-purpose AI agent
runtime in a single C23 binary (`serve` / `cli` / `exec` / `app-server` /
`runner` / `mcp-server`) with a React 19 web client and a Tauri v2 desktop
shell. 392 commits over six days (2026-12-22 → 2026-12-28).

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

[Unreleased]: https://github.com/quintin-lee/pico-agent/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/quintin-lee/pico-agent/releases/tag/v0.1.0