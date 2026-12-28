# pico-agent

A self-hosted, local-first general-purpose AI Agent runtime and coding assistant written in C23 (`csilk` / `csilk-ai` / `cmodel`), shipped as a single native binary paired with a unified React + Tauri Web/Desktop client.

A single `pico-agent` binary supports four runtime forms:

- **HTTP/SSE Agent Server (`serve`)** — multi-user AI chat, long-term memory, skills, MCP client and Streamable-HTTP MCP server, async tasks, trace observability, and JWT / TOTP-2FA / OAuth authentication.
- **Local Terminal Coding Agent (`cli`, `exec`, `resume`, `fork`, `review`, ...)** — interactive full-screen TUI and scriptable non-interactive agent with sandbox isolation, approval policies, and built-in coding tools.
- **Desktop Local Workbench (`app-server`)** — JSON-RPC 2.0 stdio sidecar powering local coding workspaces inside the Tauri desktop application.
- **Distributed Runner (`runner`)** — connects a local development workspace to a remote `serve` instance so Web/Desktop clients can operate on local repositories under local sandbox and approval controls.

> **Security boundary:** Host coding tools are disabled on the default remote HTTP chat API. They are only enabled in explicit local modes (`cli`, `exec`, `resume`, `fork`, `review`, `mcp-server`, `app-server`, `runner`).

---

## Architecture & Tech Stack

| Layer | Implementation |
|---|---|
| Language & Build | C23 (`-std=c23`), CMake ≥ 3.16, Release default, `-Wall -Wextra -Wpedantic`, `-fstack-protector-strong -D_FORTIFY_SOURCE=2` |
| Core Frameworks | `csilk` (HTTP / app / middleware / database / runtime), `csilk-ai` (AI runtime & skills), `cmodel` (model client) |
| System Libraries | `libcurl`, `OpenSSL`, `libuv`, `nghttp2`, `llhttp`, `libyaml`, `sqlite3` |
| Database & Vectors | SQLite (WAL mode) with automatic migrations (single consolidated `V001__baseline.sql`); optional Qdrant vector store for memory retrieval |
| Transport Protocols | HTTP REST, SSE streaming (`/api/ai/chat`), JSON-RPC 2.0 (`app-server`, `mcp-server`, `POST /mcp`) |
| Frontend & Desktop | React 19 + TypeScript + Vite (`web/`), Tauri v2 (`desktop/src-tauri/`) |
| Sandbox & Policy | `bwrap` isolation (auto-degraded when unavailable), `.git` / worktree protection, chained ExecPolicy, workspace trust gating |

### Repository Layout

```text
pico-agent/
├── src/
│   ├── domain/            # Entities, repositories, and domain rules
│   ├── application/       # Use cases (ai, auth, mcp, notification, skill, task)
│   ├── infrastructure/    # Config (DB/keys/secrets), repository implementations, database backup & guards
│   ├── interfaces/http/   # Server bootstrap, middlewares, and REST/SSE/MCP/Runner controllers
│   ├── services/ai/       # Runtime loop, coding tools, sandbox, memory, model, policy, runner, trace, workflow
│   ├── cli/               # CLI subcommands, TUI, config, sessions, app-server, mcp-server, runner client
│   └── common/            # Config, DB, JWT, TOTP, SSE, worker pool, HTTP safety helpers
├── web/                   # React 19 + TypeScript + Vite SPA
├── desktop/src-tauri/     # Tauri v2 desktop shell (shares web/dist)
├── config/                # ai.json and ai_tool_routing.sample.json
├── sql/migrations/sqlite/ # SQLite migrations (consolidated V001__baseline.sql)
├── scripts/               # build.sh, run.sh, build-desktop.sh, vibe.sh, release.sh, rebase_sqlite_baseline.sh
├── docs/                  # Architecture, design, deploy, protocol schemas, dev guides (see docs/README.md)
└── tests/                 # Common helpers, unit, PTY, CLI, app-server, runner, and E2E verification suites
```

---

## Core Capabilities

### HTTP/SSE Agent Server (`serve`)

- **Authentication & Cross-Device Sessions:** JWT access/refresh token rotation, TOTP 2FA, OAuth/OIDC, RSA payload encryption middleware, rate limiting, per-device session management, and 60-second single-use deep-link tickets (`pico-agent://auth?ticket=...`).
- **Chat, Long-Term Memory & Observability:** Streamed SSE chat with abort, thinking output, tool-call telemetry, multimodal image attachments, user memory distillation/consolidation/decay-merge/lifecycle (with optional Qdrant vector search), skills management, async task queue, and execution traces.
- **MCP Support:** Configure external stdio/HTTP MCP servers with tool routing, and expose a built-in Streamable-HTTP MCP JSON-RPC 2.0 endpoint at `POST /mcp`.

Key API endpoints (auth, chat/SSE, sessions sync, memories, skills, MCP, traces, tasks, runners, approvals) are listed in [docs/cli.md](docs/cli.md) alongside the full subcommand reference.

### Local Coding Agent & Built-in Tools

Codex-compatible built-in tools: line-sliced/indentation-aware `read_file`, paginated `list_dir`, `.gitignore`-aware `find_files` / `search_files`, atomic multi-file `apply_patch` (V4A anchors, fuzzy matching, undo snapshots), sandboxed `shell_exec` plus managed background/PTY shells, `update_plan`, `request_user_input`, bounded `delegate_task`, and a full async subagent orchestration suite (`spawn_agent` … `resume_agent`, CSV fan-out, mid-turn steering). Optional web tools (`--search`): `web_search`, `fetch_webpage`.

Extensibility: hierarchical `AGENTS.md`/`CLAUDE.md` discovery, local `SKILL.md` skills, `/prompts:<name>` templates, custom subagent roles (`.pico-agent/agents/*.md`, `.codex/` compatible), layered TOML/JSON config with enterprise `requirements.toml` enforcement, named profiles, pooled stdio/HTTP MCP transports, and trust-gated lifecycle hooks with structured JSON matchers.

### Sandboxing, Trust & Execution Policy

- **Bubblewrap (`bwrap`) & Landlock LSM Isolation:** `read-only` / `workspace-write` / `danger-full-access` modes with `--unshare-pid` (automatic Landlock fallback), `.git`/worktree write protection, and read-only config-directory mounts.
- **Environment Scrubbing:** `shell_environment_policy` controls which variables reach shell commands.
- **Chained ExecPolicy & Approvals:** `allow` / `prompt` / `forbid` rules with shell-wrapper unwrapping, Starlark `.rules` `prefix_rule` support, and `on-request` / `on-failure` / `never` approval modes.
- **Workspace Trust Gating:** untrusted workspaces cannot escalate sandbox, disable approvals, add writable roots, or activate hooks/MCP/network features.

### Interactive TUI & Desktop Local Workbench

- **Terminal TUI (`cli`):** full-screen flicker-free rendering with SGR mouse capture, syntax-highlighted Markdown and colorized diffs, collapsed exploration summaries, 50+ slash commands with modal pickers (`/model`, `/resume`, `/rewind`, `/approvals`, `/effort`, `/mcp`, `/skills`, …), prompt queueing, mid-turn steering, `Ctrl+R` history search, `Ctrl+G` external editor, and `Shift+Tab` PLAN/EDIT/AUTO cycling. Full command list: [docs/cli.md](docs/cli.md).
- **Desktop Local Workbench (`app-server`):** JSON-RPC 2.0 stdio sidecar mirroring TUI capabilities for the Tauri desktop app — plan checklist, approvals, undo/rewind/compact/review, sessions/processes/subagents drawers, MCP and policy management, interactive PTY, and `stdio://` / `unix://` / loopback WebSocket transports.

---

## Build & Quick Start

### Native Build

`csilk`, `csilk-ai`, and `cmodel` are resolved via custom CMake Find modules (`cmake/`). Override paths with cache variables or environment variables:

```bash
cmake -S . -B build \
  -DCSILK_ROOT=/path/to/csilk -DCSILK_BUILD_DIR=/path/to/csilk/build \
  -DCSILK_AI_ROOT=/path/to/csilk-ai -DCSILK_AI_BUILD_DIR=/path/to/csilk-ai/build-ai \
  -DCMODEL_ROOT=/path/to/cmod -DCMODEL_BUILD_DIR=/path/to/cmod/build/lib
cmake --build build -j"$(nproc)"
```

System libraries required: `libcurl`, `OpenSSL`, `libuv`, `nghttp2`, `llhttp`, `libyaml`, `sqlite3`.

Or run the helper script (outputs `build/pico-agent` and copies `config/` and `sql/` into `build/`):

```bash
./scripts/build.sh
JWT_SECRET='your-strong-random-secret' ./scripts/run.sh
```

For the everyday development loop (build + unit tests + E2E suites +
sanitizers + file-size guard, with compact output) prefer the quiet
wrapper:

```bash
./scripts/vibe.sh auto            # change-aware: builds and runs affected tests
./scripts/vibe.sh unit compact    # named C unit tests
./scripts/vibe.sh test tui        # E2E verification suites
./scripts/vibe.sh sanitize smoke  # ASan/LSan/UBSan (auto-restores default build)
```

Verify the server is running:

```bash
curl http://localhost:8080/healthz
# {"status":"up","service":"pico-agent"}
```

### Docker Compose Deployment

The multi-stage [`Dockerfile`](Dockerfile) clones and statically builds `csilk`, `csilk-ai`, `cmod`, and `yyjson` (plus shared `llhttp`) from pinned git tags — no sibling repositories are required on the Docker host.

```bash
cp .env.example .env
# Edit .env and set a strong JWT_SECRET (e.g. openssl rand -hex 32)
docker compose up -d --build
curl http://localhost:8080/healthz
```

- **Ports:** `HOST_PORT` (default `8080`) exposes the backend API; `WEB_PORT` (default `8081`) serves the Web UI via nginx with SPA fallback and unbuffered `/api` + `/healthz` proxying.
- **Storage & Config:** SQLite data persists in the named volume `pico-agent-data` (`/app/data/pico-agent.db`). Host `./config/ai.json` is mounted read-only; edit and restart the container to apply model changes. Optional `AI_API_KEY` in `.env` overrides placeholder keys.

---

## Web & Desktop Client

`web/` is a React 19 + TypeScript + Vite SPA shared directly with the Tauri v2 desktop shell in `desktop/src-tauri/` (`frontendDist: ../../web/dist`, deep-link scheme `pico-agent://`, cross-platform system keychain integration).

### Key Features

- **Authentication & Device Management:** Login, registration, TOTP 2FA, configurable server URL with connectivity check, 60s single-use deep-link ticket login (`pico-agent://auth?ticket=...`), active device list with per-device revocation, light/dark/system themes, and admin AI provider management with connection testing.
- **Chat & Sync:** SSE streaming with abort, Markdown rendering with code copy, collapsible thinking blocks, tool-call and memory reference cards, multimodal image attachments, regenerate/edit/resend, paginated history, Markdown export, and incremental session sync with visibility pause and error backoff.
- **Local Coding Workbench:** Connects to the local `app-server` sidecar inside Tauri for workspace editing, diffs, approvals, plan tracking, sessions, processes, MCP tools/resources, and diagnostics.

### Development & Packaging

```bash
# Web development and production build (override API base with VITE_API_BASE_URL)
cd web && npm install && npm run dev
cd web && npm run build

# Tauri desktop development
cd desktop/src-tauri && cargo tauri dev

# Standalone desktop installers (output: desktop/src-tauri/target/release/bundle/)
./scripts/build-desktop.sh
./scripts/build-desktop.sh --bundles deb,appimage --api-base https://your-server.example.com
./scripts/build-desktop.sh --binary-only
```

When `build/pico-agent` exists, `build-desktop.sh` stages it as a Tauri sidecar (`pico-agent-sidecar`) and bundles it next to the desktop executable, so packaged apps can start the local `app-server` without a separate backend installation; run `./scripts/build.sh` first if the backend binary is missing (otherwise the bundle is built without the sidecar, with a warning).

Linux desktop builds require WebKitGTK 4.1 and related development libraries (e.g., on Ubuntu/Debian: `libwebkit2gtk-4.1-dev build-essential curl wget file libxdo-dev libssl-dev libayatana-appindicator3-dev librsvg2-dev patchelf`; on Arch/Manjaro: `webkit2gtk-4.1 base-devel curl wget file openssl appmenu-gtk-module libappindicator-gtk3 librsvg patchelf`). Cross-platform release builds for Linux, macOS, and Windows are automated in [`.github/workflows/desktop-release.yml`](.github/workflows/desktop-release.yml).

---

## Documentation

| Document | Contents |
|---|---|
| [docs/cli.md](docs/cli.md) | Full CLI subcommand reference, examples, API endpoint table, and the distributed Runner trust model |
| [docs/configuration.md](docs/configuration.md) | Environment variables, configuration files, segmented auto-continuation, and SQLite migrations |
| [docs/development/testing.md](docs/development/testing.md) | Testing matrix: unit tests, E2E suites, sanitizer workflow, and the `vibe.sh` wrapper |
| [docs/README.md](docs/README.md) | Documentation index (architecture, design, deploy, protocol schemas) |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Development workflow, conventions, commit format, and releasing |
| [CHANGELOG.md](CHANGELOG.md) | Release history (Keep a Changelog format) |
| [AGENTS.md](AGENTS.md) | Engineering constraints enforced on AI-assisted changes |