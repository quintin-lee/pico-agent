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
| `exec` | Non-interactive one-shot execution | CI / script automation, e.g. `pico-agent exec --auto --search -i ui.png --experimental-json --output-schema schema.json -o out.json "audit repo"` or `exec resume --last` |
| `cli` | Interactive REPL / full-screen TUI | Local development; enters full-screen ANSI/termios TUI in interactive terminals |
| `resume` / `fork` | Resume or branch a saved session | `pico-agent resume` (opens interactive picker), `resume --last`, `pico-agent fork <session-id>` |
| `sessions` | Manage persisted CLI/TUI sessions | `pico-agent sessions list\|search\|show\|rename\|delete\|export\|prune` |
| `review` | Read-only git code review | `pico-agent review --uncommitted`, `--base main`, `--commit <sha>`, `--title <name>` (48KB diff budget) |
| `mcp` | Manage local MCP servers | `pico-agent mcp list\|add\|get\|enable\|disable\|remove\|test\|tools\|resources\|read-resource` (supports `--env`, `--header`, `--bearer-env`, `--timeout`, `${ENV}` interpolation) |
| `sandbox` | Run a command directly in sandbox | `pico-agent sandbox -s read-only -- make test` (applies `bwrap` + env scrubbing) |
| `config` | Inspect/update layered coding config | `pico-agent config show\|get\|set\|unset\|trust\|untrust\|rules\|profiles` |
| `completion` | Generate shell completions | `pico-agent completion bash\|zsh\|fish` (subcommand-aware) |
| `apply` | Apply patch directly without LLM | `pico-agent apply -C /repo [--check] [--stat] < change.patch` (supports Codex `*** Begin Patch`) |
| `mcp-server` | Expose pico-agent as an MCP stdio server | `pico-agent mcp-server -C /repo` (`tools`, `logging`, `prompts`, `resources`, live `notifications/message` & `notifications/progress`) |
| `execpolicy` | Evaluate/validate shell commands & `.rules` | `pico-agent execpolicy check\|validate -C /repo [--rules <file>] [--json] [-- <cmd...>]` (supports Codex Starlark `prefix_rule` + `match`/`not_match`) |
| `doctor` | Inspect config, auth, sandbox, MCP & trust health | `pico-agent doctor [-C /repo] [-p <profile>] [--config <path>] [--json]` |
| `login` / `logout` / `auth` | Manage local API credentials (`0600`) | `pico-agent login --with-api-key --provider openai`, `pico-agent auth status [--json]`, `pico-agent logout` |
| `features` | Inspect/toggle feature flags | `pico-agent features [list\|enable\|disable] [web_search\|hooks\|mcp_pool\|auto_compact\|bell\|thinking]` |
| `app-server` | JSON-RPC sidecar | Tauri desktop local coding workbench, paired with the "Local Workbench" button on login page |
| `runner` | Cloud service + local Runner | Dev machine as Runner bound to a cloud account; Web/Desktop drives the local codebase |
| `--version` / `-V` | Print binary version | `pico-agent --version` |

### Examples

```bash
# Interactive full-screen TUI (Codex-style short flags, profile, extra writable dir, web search, image)
./build/pico-agent cli -C /path/to/repo --add-dir /path/to/shared --effort high --search -i shot.png -p default

# Resume or fork the latest session for the current workspace
./build/pico-agent resume -C /path/to/repo --last
./build/pico-agent fork -C /path/to/repo --last

# Read-only automated code review
./build/pico-agent review -C /path/to/repo --uncommitted -o review.md

# Manage local stdio / HTTP MCP servers
./build/pico-agent mcp add my-server -- npx -y @modelcontextprotocol/server-filesystem .
./build/pico-agent mcp list
./build/pico-agent mcp test my-server

# Run sandboxed commands directly, inspect/update config, generate completions, or apply patches
./build/pico-agent sandbox -C /path/to/repo -s read-only --verbose -- sh -c 'echo ok'
./build/pico-agent config set model gpt-5-codex
./build/pico-agent config show --json
./build/pico-agent completion bash > /etc/bash_completion.d/pico-agent
./build/pico-agent apply -C /path/to/repo - < multi_file.patch

# Expose pico-agent as a Codex-compatible MCP server, check execpolicy rules (.rules supported), run doctor, manage auth & features
./build/pico-agent mcp-server -C /path/to/repo -s read-only
./build/pico-agent execpolicy check -C /path/to/repo --rules policy.rules --json -- git status
./build/pico-agent doctor -C /path/to/repo --json
./build/pico-agent login --with-api-key --provider openai --model gpt-5-codex
./build/pico-agent auth status --json
./build/pico-agent features list --json
./build/pico-agent features enable web_search

# Non-interactive one-shot execution with real JSON Schema validation, web search, image analysis, Codex JSONL events, and notify hook
./build/pico-agent exec -C /path/to/repo --full-auto --search -i screen.png --output-schema schema.json -o result.json \
  -c max_turns=25 -c notify='printf "%s\n" "$1" >> ~/.pico-agent/notify.log' "audit build warnings"
./build/pico-agent exec --experimental-json -C /path/to/repo "audit repo"
./build/pico-agent exec resume --last -C /path/to/repo "now summarize the top 2 fixes"

# Non-TTY / piped fallback to line-oriented REPL
./build/pico-agent cli -C /path/to/repo --plain

# Desktop local workbench (JSON-RPC sidecar with config/update, session/compact, session/undo, process/*, review/start)
./build/pico-agent app-server --cwd /path/to/repo --sandbox workspace-write --approval on-request

# Cloud service + local Runner
JWT_SECRET='...' ./build/pico-agent serve --port 8080
./build/pico-agent runner --server http://your-server:8080 --token "$JWT" \
  --cwd /path/to/repo --sandbox workspace-write --approval on-request
```

### Interactive TUI Highlights

- **Rendering:** Codex-style rounded welcome card, synchronized flicker-free frame rendering, row-positioned clear-first output (no last-column erasure), live working status row with active plan progress, live `update_plan` checklist panel (`✔`/`▶`/`○`), context window gauge (`ctx %`), `[img:N]` attachment badge, per-tool elapsed timers, colorized diffs with `(+N -M)` stats, rich Markdown (inline styles, links, aligned tables), and keyword/string/comment syntax highlighting inside fenced code blocks.
- **Interactive modal pickers:** `/model` (with live filtering), `/resume` (with relative timestamps; auto-opens on bare `pico-agent resume`), `/rewind` (interactive multi-file checkpoint rollback; also triggered by double-`Esc` when idle), `/approvals` (`/permissions`), `/effort`, `/personality` (`pragmatic` / `friendly` / `terse`), `/features` (`/experimental` live toggle modal for `web_search`, `hooks`, `mcp_pool`, `auto_compact`, `bell`, `thinking`), `/prompts` (inserts `/prompts:<name>`), `/skills` (inserts `$skill-name`), `/mcp` (inspects, toggles enable/disable via `Space`/`e`, previews discovered tools, & tests via `Enter`/`t`), `/find [query]` (`Ctrl+F` transcript search), interactive `request_user_input` Q&A modal overlay (`1`–`6` / `↑`/`↓` / custom "Other" input / `Esc` cancel), and `Ctrl+R` persistent history search.
- **Workflow commands:** `/plan [prompt]`, `/review [ref]`, `/diff [file]`, `/undo [n]`, `/rewind`, `/compact` (LLM summary with heuristic fallback + automatic compaction at `auto_compact_pct`), `/steer <instruction>` (live mid-turn steering injected at tool boundaries), `/retry` (`Alt+R` to retry the last failed model call), `/mouse [on|off]` (`Alt+M` to toggle mouse wheel scrolling vs. native drag selection), `/find [query]`, `/theme [codex|nord|mono]` (honors `NO_COLOR`), `/statusline [git|tokens|effort|reset]`, `/rename <title>`, `/rules [list|allow|prompt|forbid|remove <prefix>]`, `/hooks` (inspect `PreToolUse` / `PostToolUse` / `Stop` hooks), `/search [on|off]`, `/image <path|clear>`, `/ps [stop <id|all>]`, `/add-dir <dir>`, `/config`, `/debug-config` (inspect config layers, trust, policy counts & instruction files), `/fork`, `/status` (shows trust level, personality, hooks, MCP pool, `AGENTS.md`, skills, prompts, MCP, rules, `--add-dir`, web search, bg procs, undo turns, and prompt/completion token breakdown), `/export`, `/copy [last|code]` (OSC52 + best-effort `wl-copy`/`xclip`), `/init`, `/help` (compact 3-column command table), `/new` (`/clear`), `!<cmd>` shell passthrough, fuzzy `@file` (with `@file:L10-L30` line-range expansion), `$skill`, and `/prompts:<name>` Tab completion, custom prompt templates (`$1`..`$9`, `$ARGUMENTS`, `KEY=VALUE`), `$skill-name` prompt expansion, and optional terminal bell / `notify` hooks.
- **Keybindings:** `Shift+Tab` (cycle `PLAN` / `EDIT` / `AUTO`), prompt queueing while a turn is running (`Alt+↑` to edit queued prompt; `/steer` for live mid-turn steering), `Esc` to interrupt (double-`Esc` to rewind when idle), `Alt+R` (`/retry`) to retry the last failed model call, `Alt+M` (`/mouse`) to toggle mouse wheel scrolling, `Ctrl+F` to search transcript, `Ctrl+L` to redraw, `Ctrl+G` to compose in `$VISUAL` / `$EDITOR`, `Ctrl+Z` to suspend/resume (`SIGSTOP`/`SIGCONT`), `Ctrl+O` to expand/collapse full tool outputs & diffs, `Ctrl+T` to toggle thinking, multiline bracketed paste (`\r`/`\r\n`/`\t` preserved), word-wise navigation/deletion (`Ctrl+←/→`, `Alt+B/F/D/Backspace`), and `1`–`5` / `a`/`s`/`d`/`f`/`p` approval shortcuts (`[p]` persists an `exec_policy` allow rule).
- **Selection & scrolling:** Full-screen alternate-screen layout with terminal **Alternate Scroll (`?1007h`)** enabled and SGR mouse capture off by default, so **native terminal drag selection** and **mouse-wheel scrolling** both work out of the box (arrow bursts sent by `?1007h` scroll the transcript smoothly instead of recalling input history). Keyboard scrolling also supports `PgUp`/`PgDn`, `Shift+↑`/`Shift+↓`, `Ctrl+↑`/`Ctrl+↓`, `Alt+↑`/`Alt+↓`, `Ctrl+B`/`Alt+V`, and `Home`/`End`; press `Ctrl+O` to expand/collapse full tool outputs & diffs, and `/copy` to copy the full last assistant reply. Run `/mouse on` (`Alt+M`) or set `tui_mouse_scroll=true` to opt into SGR mouse capture (hold `Shift` to select).

Fifteen built-in coding tools (`read_file` with `offset`/`limit` aliases & long-line truncation / sorted `list_dir` / `find_files` / `search_files` / `apply_patch` / `shell_exec` / `shell_start` / `shell_poll` / `shell_stop` / `view_image` / `delegate_task` / `update_plan` / `request_user_input` / `list_mcp_resources` / `read_mcp_resource`, plus optional `--search` toggle for `web_search` and `fetch_webpage`), featuring atomic multi-file Codex `*** Begin Patch` (`*** End Patch` required, `*** End of File` support, V4A `@@ <context_anchor>` seeking, 4-pass fuzzy line matching, CRLF preservation, binary guards, `dry_run`, and full multi-file undo snapshots), `.gitignore`-aware `find_files` (via `rg --files`), `search_files` flags (`case_insensitive`, `literal`, `files_only`, `context_lines`), managed background shells with stdin/poll/stop and optional zero-dep POSIX PTY (`tty: true`), interactive `request_user_input` clarifying questions and live mid-turn steering (`on_steer_poll`), magic-byte Vision image analysis (`PNG`/`JPEG`/`GIF`/`WEBP`), bounded depth-1 subagent delegation (with `role` presets `explorer`/`reviewer`/`worker`, `model`/`reasoning_effort` overrides, and progress streaming), transient HTTP retry backoff + one-shot emergency context-overflow compaction retry, persistent pooled stdio MCP session reuse (`mcp_pool`) plus MCP resources (`resources/list`, `resources/read`) and Codex MCP `enabled_tools`/`disabled_tools`/`env_vars` filtering, trust-gated lifecycle hooks (`PreToolUse` exit-2 blocking, `PostToolUse`, `Stop`), path traversal and `.git` / git-worktree `gitdir`+`commondir` protection (`bwrap` with `--unshare-pid` and read-only mounts for `.pico-agent`/`.codex`/hooks/config across workspace & `--add-dir` roots, including background shells), trusted project gating (`config trust|untrust` restricts workspace `danger-full-access`, `approval: never`, `sandbox_workspace_write.writable_roots`, `sandbox_workspace_write.network_access`, `exec_policy` allow rules, `notify`, `hooks`, `model_instructions_file`, and workspace MCP servers), `shell_environment_policy` secret scrubbing (`core`/`all`/`none` with `include`/`exclude`/`set`), hardened chained ExecPolicy rules (`allow` / `prompt` / `forbid` with shell-wrapper unwrapping, hardened safe-readonly/danger guards, Codex Starlark `.rules` `prefix_rule` parsing with `justification`, `execpolicy validate` for `match`/`not_match` checks, structured `coding_exec_policy_evaluate()`, and `execpolicy check --rules`), real `on-failure` unsandboxed escalation, real JSON Schema validation with single auto-repair retry for `exec --output-schema`, Codex-canonical JSONL events (`exec --experimental-json` / `--codex-events`), hierarchical `AGENTS.override.md` / `AGENTS.md` / `CLAUDE.md` discovery (plus `project_doc_max_bytes` / `project_doc_fallback_filenames`), `personality` / `model_verbosity` / `hide_agent_reasoning` / `developer_instructions` / `model_instructions_file` context overrides, `[history].persistence` control, local `SKILL.md` and custom `/prompts:<name>` discovery (with `.codex/` compat), layered `config.json` / zero-dep `config.toml` (`.codex/config.toml` compat incl. `[sandbox_workspace_write]`, isolated when `PICO_AGENT_HOME` is set) + profiles + feature flags + `0600` `auth.json` credential store, and local stdio/HTTP MCP server integration (`${ENV}` interpolation in `env`/`headers`). The Desktop Local Workbench (`app-server`) mirrors these capabilities with live plan checklist, reasoning effort & personality selectors, web search toggle, Undo, Rewind checkpoints drawer, Compact, Review, Sessions drawer (with live `session/search` & Markdown `session/export`), Processes drawer, Prompts/Skills quick insert, clarifying-questions card (`input/request` + `input/respond`), live mid-turn steering (`turn/steer`), `@file` autocomplete (`workspace/files`), and a Policy & MCP drawer (workspace trust via `config/trust`, `doctor/run` health diagnostics, `model_verbosity` & `sandbox_network_access`, feature flags, MCP add/remove/toggle/test, MCP resources browser via `mcp/resources` & `mcp/read_resource`, live `exec_policy/check` with `justification` display, persistent rule CRUD). Remote HTTP conversation **does not** expose host coding tools by default; they are only enabled in the explicit local modes (`cli`, `exec`, `resume`, `fork`, `review`, `mcp-server`, `app-server`, `runner`).

### Verification

```bash
# Unit tests, real-PTY checks, Codex CLI subcommand checks (sessions/sandbox/config/completion/apply/doctor/execpolicy --rules/exec --experimental-json/--search/-i/notify/auto-repair), and full 20-scenario mock-LLM E2E TUI suite (incl. /theme, /statusline, /find, request_user_input modal, and mid-turn steering)
./tests/verify_tui.sh

# Coding core, multi-file undo, .gitignore find_files, project trust, custom prompts, sandbox env scrubbing, bwrap, chained ExecPolicy & .rules, PTY bg shells, fuzzy/V4A patch, config.toml/.codex compat, MCP resources, image encoding, subagent limits, AGENTS.md, SKILL.md, and local stdio MCP verification
./tests/verify_commit1.sh

# app-server JSON-RPC parity check (config/update, session/compact, session/undo, session/rename, prompts/list, exec_policy/*, process/*, turn/steer, workspace/files, mcp/resources, plus optional Rust/Web checks)
./tests/verify_commit2.sh

# Runner / integration verification suite
./tests/verify_commit3.sh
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
# Web UI: http://localhost:8081 (nginx proxies /api and /healthz to pico-agent)
```

- Ports: `HOST_PORT` (default `8080`) maps to the backend API (`8080/tcp`); `WEB_PORT` (default `8081`) maps to the Web UI (`80/tcp`). The Web UI is built from `web/Dockerfile` and served by nginx with SPA fallback, same-origin API/SSE proxying, and unbuffered streaming.
- Data: SQLite database lives in the named volume `pico-agent-data` at `/app/data/pico-agent.db`.
- Config: `config/ai.json` mounted read-only; edit model config on the host and restart the container to take effect. Optional `AI_API_KEY` in `.env` overrides the placeholder provider key from `config/ai.json`.
- See `.env.example` for additional environment variables; authentication remains enabled in the container and `JWT_SECRET` is required.
- Health check: `GET /healthz` (backend and via the Web UI origin).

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
