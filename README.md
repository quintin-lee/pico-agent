# pico-agent

A standalone general-purpose C23 AI Agent service extracted from Minefolio, built on csilk / csilk-ai / cmodel.

**Positioning:** a self-hosted, locally-first AI programming assistant and conversation service for individuals and teams. It provides SSE chat, long-term memory, tool calling (MCP), skill and task management, and retains the JWT / 2FA / OAuth authentication system. It also ships a Codex-style local Coding Agent with three runtime forms — terminal CLI / full-screen TUI, Tauri desktop local workbench, and cloud service + local Runner. Host coding tools are **not** exposed over remote HTTP conversation by default; they are only enabled in explicit local modes.

---

## One-liner

> A compilable C23 codebase + configurable AI model providers = self-hosted, extensible AI Agent service with sandbox and approval (Web + Desktop + CLI).

---

## Tech Stack & Architecture

| Layer | Technology / Responsibility |
|---|---|
| Language & build | C23 (`-std=c23`), CMake ≥ 3.16, Release default optimization, `-Wall -Wextra -Wpedantic` |
| Foundation framework | csilk (HTTP/app/middleware/database/runtime), csilk-ai (AI runtime & skills), cmodel (model client) |
| System libraries | libcurl, OpenSSL, libuv, nghttp2, llhttp, libyaml, sqlite3 |
| Database | SQLite (WAL), migrations under `sql/migrations/sqlite/` (V001–V019) run on first startup |
| Identity & access | JWT (issue/refresh/revoke), 2FA (TOTP), OAuth state, device sessions & single-use tickets |
| Transport | HTTP REST + SSE (`/api/ai/chat` streamed chat), JSON-RPC (`app-server` mode) |
| Frontend | React 19 + TypeScript + Vite (Web), Tauri v2 (desktop shell, shared source with Web) |
| Security | `-fstack-protector-strong -D_FORTIFY_SOURCE=2`, bwrap sandbox (auto-degraded when unavailable), path traversal & `.git` protection, ExecPolicy with in-loop blocking approval, long-message compression |

Layered layout: `domain/` (domain models) → `application/` (use cases) → `infrastructure/` (database/repositories) → `interfaces/http/` (controllers & routes) → `services/` (AI service, memory, model, policy, Runner, tools, tracing, workflow) → `cli/` (CLI & TUI).

---

## Dependencies

csilk / csilk-ai / cmodel are resolved from sibling repositories by default. Paths are controlled via CMake cache variables — **no hardcoded absolute paths**:

```bash
cmake -S . -B build \
  -DCSILK_ROOT=/path/to/csilk -DCSILK_BUILD_DIR=/path/to/csilk/build \
  -DCSILK_AI_ROOT=/path/to/csilk-ai -DCSILK_AI_BUILD_DIR=/path/to/csilk-ai/build-ai \
  -DCMODEL_ROOT=/path/to/cmodel -DCMODEL_BUILD_DIR=/path/to/cmodel/build/lib
```

System libraries: libcurl, OpenSSL, libuv, nghttp2, llhttp, libyaml, sqlite3.

Or use the script directly (reads the above environment variables): `./scripts/build.sh`.

---

## Quick Start

### 1. Build

```bash
./scripts/build.sh
# Artifact: build/pico-agent
# config/ and sql/ are copied into build/ at build time
```

### 2. Start the HTTP/SSE service (serve mode, default)

```bash
JWT_SECRET='your-strong-random-secret' ./scripts/run.sh
# or: ./build/pico-agent serve --port 8080 --workers 4
```

After startup:

- `GET /healthz` → `{"status":"up","service":"pico-agent"}`
- `POST /api/auth/register`, `POST /api/auth/login` → obtain JWT
- `POST /api/ai/chat` → SSE streamed chat (Bearer Token required)
- `/api/ai/sessions`, `/api/ai/memories`, `/api/ai/skills`, `/api/ai/mcp/*`, `/api/ai/traces`, `/api/tasks` → resource management

Accessing `/api/*` without a token returns 401.

### 3. Configuration

| Environment variable | Description | Default |
|---|---|---|
| `JWT_SECRET` | **Required.** JWT signing key (must not be a default weak secret) | none |
| `PORT` | Listening port | `8080` |
| `PICO_AGENT_WORKERS` | Worker threads (1–16) | `4` |
| `PICO_AGENT_DB_DRIVER` | Database driver | `sqlite` |
| `PICO_AGENT_DB_DSN` | Database connection string | `./data/pico-agent.db` |
| `PICO_AGENT_READ_TIMEOUT_MS` | SSE read timeout (`0` = disabled, suited for long connections) | `0` |
| `RSA_KEY_PATH` | RSA private key path (auto-generated when empty) | none |
| `CORS_ORIGIN` | Allowed CORS origins (empty = wildcard) | `*` |
| `AI_CONFIG` | AI configuration file path | `config/ai.json` |
| `AI_API_KEY` | API key fallback when `config/ai.json` is empty or uses the placeholder value | none |
| `AI_API_ENDPOINT` / `OPENAI_BASE_URL` | Base URL override in CLI/TUI when auto-loading the default placeholder config | none |
| `AI_MODEL` | Model override in CLI/TUI when auto-loading the default placeholder config | none |
| `PICO_AGENT_HOME` | Base directory for global `AGENTS.md`, `config.json`, `mcp.json`, and `skills/` | `~/.pico-agent` |
| `PICO_AGENT_DOC_MAX_BYTES` | Combined byte budget for hierarchical `AGENTS.md` instruction loading | `32768` |
| `PICO_AGENT_SESSION_DIR` | Directory for persisted CLI/TUI sessions | `~/.pico-agent/sessions` |
| `PICO_AGENT_HISTORY_FILE` | Path to persistent JSONL input history | `<session_dir>/history.jsonl` |
| `PICO_AGENT_CTX_WINDOW` | Context window size used for the TUI `ctx %` gauge | `128000` |
| `VISUAL` / `EDITOR` | External editor invoked by `Ctrl+G` in the TUI | `vi` |

Secret lookup also accepts the `MINEFOLIO_` prefix for compatibility with existing deployments. Model provider configuration lives in `config/ai.json`; example tool routing rules live in `config/ai_tool_routing.sample.json`.

---

## Runtime Modes

A single binary selects its runtime mode via subcommand:

| Subcommand | Purpose | Typical scenario |
|---|---|---|
| `serve` (default) | Start HTTP/SSE service | Cloud/server deployment, Web & Desktop clients connect |
| `exec` | Non-interactive one-shot execution | CI / script automation, e.g. `pico-agent exec --auto --output-schema schema.json -o out.json "audit repo"` or `exec resume --last` |
| `cli` | Interactive REPL / full-screen TUI | Local development; enters full-screen ANSI/termios TUI in interactive terminals |
| `resume` / `fork` | Resume or branch a saved session | `pico-agent resume --last`, `pico-agent fork <session-id>` |
| `review` | Read-only git code review | `pico-agent review --uncommitted`, `--base main`, or `--commit <sha>` |
| `mcp` | Manage local MCP servers | `pico-agent mcp list\|add\|remove\|test` (stored in `~/.pico-agent/mcp.json`) |
| `app-server` | JSON-RPC sidecar | Tauri desktop local coding workbench, paired with the "Local Workbench" button on login page |
| `runner` | Cloud service + local Runner | Dev machine as Runner bound to a cloud account; Web/Desktop drives the local codebase |

### Examples

```bash
# Interactive full-screen TUI (Codex-style short flags, profile, extra writable dir)
./build/pico-agent cli -C /path/to/repo --add-dir /path/to/shared --effort high -p default

# Resume or fork the latest session for the current workspace
./build/pico-agent resume -C /path/to/repo --last
./build/pico-agent fork -C /path/to/repo --last

# Read-only automated code review
./build/pico-agent review -C /path/to/repo --uncommitted -o review.md

# Manage local stdio / HTTP MCP servers
./build/pico-agent mcp add my-server -- npx -y @modelcontextprotocol/server-filesystem .
./build/pico-agent mcp list
./build/pico-agent mcp test my-server

# Non-interactive one-shot execution with structured JSON output and resume
./build/pico-agent exec -C /path/to/repo --full-auto --output-schema schema.json -o result.json \
  -c max_turns=25 "audit build warnings"
./build/pico-agent exec resume --last -C /path/to/repo "now summarize the top 2 fixes"

# Non-TTY / piped fallback to line-oriented REPL
./build/pico-agent cli -C /path/to/repo --plain

# Desktop local workbench (JSON-RPC sidecar)
./build/pico-agent app-server --cwd /path/to/repo --sandbox workspace-write --approval on-request

# Cloud service + local Runner
JWT_SECRET='...' ./build/pico-agent serve --port 8080
./build/pico-agent runner --server http://your-server:8080 --token "$JWT" \
  --cwd /path/to/repo --sandbox workspace-write --approval on-request
```

### Interactive TUI Highlights

- **Rendering:** Codex-style rounded welcome card, synchronized flicker-free frame rendering, row-positioned clear-first output (no last-column erasure), live working status row with active plan progress, live `update_plan` checklist panel (`✔`/`▶`/`○`), context window gauge (`ctx %`), per-tool elapsed timers, colorized diffs with `(+N -M)` stats, rich Markdown (inline styles, links, aligned tables), and keyword/string/comment syntax highlighting inside fenced code blocks.
- **Interactive modal pickers:** `/model` (with live filtering), `/resume` (with relative timestamps), `/approvals` (`/permissions`), `/effort`, `/skills` (inserts `$skill-name`), `/mcp` (inspects & tests local MCP servers), and `Ctrl+R` persistent history search.
- **Workflow commands:** `/review [ref]`, `/diff [file]`, `/undo`, `/compact` (LLM summary with heuristic fallback), `/fork`, `/status` (shows `AGENTS.md`, skills, MCP, and `--add-dir` counts), `/export`, `/copy`, `/init`, `/new` (`/clear`), `!<cmd>` shell passthrough, fuzzy `@file` Tab completion, and `$skill-name` prompt expansion.
- **Keybindings:** `Shift+Tab` (cycle `PLAN` / `EDIT` / `AUTO`), prompt queueing while a turn is running (`Alt+↑` to edit queued prompt), `Esc` to interrupt, `Ctrl+G` to compose in `$VISUAL` / `$EDITOR`, `Ctrl+O` to expand/collapse outputs & diffs, `Ctrl+T` to toggle thinking, word-wise navigation/deletion (`Ctrl+←/→`, `Alt+B/F/D/Backspace`), and `1`–`4` / `a`/`s`/`d`/`f` approval shortcuts.

Seven built-in coding tools (`read_file` / `list_dir` / `find_files` / `search_files` / `apply_patch` / `shell_exec` / `update_plan`), with atomic multi-file Codex `*** Begin Patch` and fuzzy hunk matching, single-file delete, `search_files` flags (`case_insensitive`, `literal`, `files_only`, `context_lines`), path traversal and `.git` protection (`bwrap` read-only mounts for `.git/hooks` and `.git/config`), `--add-dir` extra writable directories, hardened ExecPolicy rules (`allow` / `prompt` / `forbid` and no prefix caching on chained shell commands), real `on-failure` unsandboxed escalation, hierarchical `AGENTS.override.md` / `AGENTS.md` / `CLAUDE.md` discovery, local `SKILL.md` discovery, layered `config.json` + profiles (`-p` / `-c key=value`), and local stdio/HTTP MCP server integration. Remote HTTP conversation **does not** expose host coding tools by default; they are only enabled in the explicit local modes (`cli`, `exec`, `resume`, `fork`, `review`, `app-server`, `runner`).

### Verification

```bash
# Unit tests, real-PTY checks, Codex CLI subcommand checks, and full 14-scenario mock-LLM E2E TUI suite
./tests/verify_tui.sh

# Coding core, sandbox, hierarchical AGENTS.md, local SKILL.md, config/exec_policy, and local stdio MCP E2E verification
./tests/verify_commit1.sh

# app-server JSON-RPC check (plus optional Rust/Web checks)
./tests/verify_commit2.sh
```

---

## Web & Desktop

`web/` is a React 19 + TypeScript + Vite SPA; Web and Tauri desktop share the same source. `desktop/src-tauri/` is the Tauri shell, with `frontendDist` pointing to `web/dist`.

```bash
# Web dev (defaults to http://localhost:8080; overridable on login page/settings or via VITE_API_BASE_URL)
cd web && npm install && npm run dev

# Web build
cd web && npm run build

# Desktop: build web first, then compile the Tauri shell
cd desktop/src-tauri && cargo tauri dev
```

### Desktop standalone packaging

Tauri `bundle` config is enabled with full-platform icons (PNG / `.ico` / `.icns`) and cross-platform system keychain conditional compilation (`linux-native` / `apple-native` / `windows-native`).

```bash
# Package current-platform installer (output to desktop/src-tauri/target/release/bundle/)
./scripts/build-desktop.sh

# Specify bundle formats or compile-time default backend address
./scripts/build-desktop.sh --bundles deb,appimage --api-base https://your-server.example.com

# Without Tauri CLI installed, compile a single-file Release binary with embedded frontend only
./scripts/build-desktop.sh --binary-only
```

Prerequisites:
- Install Tauri v2 CLI (either): `cargo install tauri-cli --version "^2"` or `npm --prefix web install -D @tauri-apps/cli`.
- Linux system libraries:
  - Ubuntu / Debian: `sudo apt install -y libwebkit2gtk-4.1-dev build-essential curl wget file libxdo-dev libssl-dev libayatana-appindicator3-dev librsvg2-dev patchelf`
  - Arch / Manjaro: `sudo pacman -S --needed webkit2gtk-4.1 base-devel curl wget file openssl appmenu-gtk-module libappindicator-gtk3 librsvg patchelf`
- Cross-platform builds: Tauri cannot cross-compile macOS `.dmg` from Linux. Push a `v*` tag or manually trigger [`.github/workflows/desktop-release.yml`](.github/workflows/desktop-release.yml) to produce installers for Linux / macOS / Windows automatically.

Key frontend features:
- **Login & cross-device authentication:** login, registration, 2FA verification, configurable server address & connectivity check; Web can generate a 60s single-use ticket for passwordless desktop login via `pico-agent://auth?ticket=...` deep link; desktop also supports pasting a ticket for redemption.
- **Device & settings management:** view active device sessions and sign out per device, sign out of current device or all devices, light/dark/system theme switching, and admin online configuration of AI providers/models with connection testing.
- **Chat experience:** streamed SSE responses (with abort), safe Markdown rendering with one-click code block copy, collapsible deep-thought display, tool call & memory reference cards, multimodal image attachments (select/paste/drag, up to 3 images), model switching, regenerate, edit & resend, paginated history, Markdown export.
- **Session management & incremental sync:** sidebar search, rename, inline delete confirmation, `Ctrl+N`/`Ctrl+B` shortcuts, responsive drawer; incremental sync combined with periodic reconciliation, pause on page invisibility, and error backoff.

Cross-device session sharing relies on backend extension interfaces (applied automatically by migration `V019`):
- `POST /api/auth/login` with `device_id` returns `refresh_token` and `device_session_id`;
- `POST /api/auth/device-ticket` (authenticated) generates a 60s single-use ticket; desktop deep-links via `pico-agent://auth?ticket=...` to call `POST /api/auth/device-ticket/exchange` for passwordless login;
- `POST /api/auth/refresh` rotates the refresh token;
- `GET /api/auth/devices` / `DELETE /api/auth/devices/:id` manage and revoke device sessions individually;
- `GET /api/ai/sessions/sync?since=<unix seconds>` and `GET /api/ai/sessions/:id/messages/sync?after_id=<message ID>` perform incremental sync (conversation history is naturally shared across devices by `user_id`).

---

## Docker Compose Deployment

The image clones csilk / csilk-ai / cmodel from fixed git tags during the build stage and statically builds them; the host does not need these repositories.

```bash
cp .env.example .env
# Edit .env, set a strong random JWT_SECRET (e.g. openssl rand -hex 32)
docker compose up -d --build
curl http://localhost:8080/healthz
```

- Port: `HOST_PORT` (default 8080) mapped to container port 8080.
- Data: SQLite database lives in the named volume `pico-agent-data` at `/app/data/pico-agent.db`.
- Config: `config/ai.json` mounted read-only; edit model config on the host and restart the container to take effect.
- See `.env.example` for additional environment variables; authentication remains enabled in the container and `JWT_SECRET` is required.
- Health check: `GET /healthz`.

---

## Database & Migrations

First startup automatically runs migrations under `sql/migrations/sqlite/`. SQLite only for now, V001–V019:

- V001 initial auth tables; V002–V007 AI core, session summaries, thinking process, tool calls, trace cascade, consumed nonces;
- V008 MCP servers; V009 AI skills; V010 async tasks; V011 user management; V012–V015 user memories and lifecycle/refs/decay-merge;
- V016 user refresh tokens; V017 OAuth state & TOTP; V018 runtime instances; V019 auth device tickets (cross-device session sharing).

Minefolio's ledger / finance / market tables have been stripped; only the minimal auth + AI set is kept.

---

## Differences from Minefolio

`pico-agent` is a standalone general-purpose Agent service decoupled from Minefolio. Key differences:

- Removed ledger hooks, market/news/scheduler, instance guard, CSRF, static assets, and OpenAPI spec.
- Retained authentication, AI runtime, SSE, and task manager.
- Stripped ledger / finance / market tables; database migrations contain only auth + AI tables.
- Added `exec` / `cli` / `app-server` / `runner` local agent runtime modes and the full-screen TUI.
- Added Web + Tauri desktop clients with cross-device incremental session sync.

---

## License

See the `LICENSE` file in the project root.
