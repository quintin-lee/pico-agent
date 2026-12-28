# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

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

[Unreleased]: https://github.com/quintin-lee/pico-agent/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/quintin-lee/pico-agent/releases/tag/v0.1.0