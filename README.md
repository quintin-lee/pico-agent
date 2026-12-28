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

#### Key API Endpoints

| Endpoint | Purpose |
|---|---|
| `GET /healthz` | Health check (`{"status":"up","service":"pico-agent"}`) |
| `POST /api/auth/register`, `POST /api/auth/login`, `POST /api/auth/refresh` | Registration, login, and refresh token rotation |
| `POST /api/auth/device-ticket`, `POST /api/auth/device-ticket/exchange` | Generate and redeem 60s single-use cross-device login tickets |
| `GET /api/auth/devices`, `DELETE /api/auth/devices/:id` | List and revoke active device sessions |
| `POST /api/ai/chat` | SSE streamed chat (Bearer JWT required) |
| `/api/ai/sessions` | Session CRUD and incremental sync (`GET /api/ai/sessions/sync?since=<ts>`, `GET /api/ai/sessions/:id/messages/sync?after_id=<id>`) |
| `/api/ai/memories/*`, `/api/ai/skills/*`, `/api/ai/mcp/*`, `/api/ai/traces/*`, `/api/tasks/*` | Memory, skills, MCP servers, traces, and async task management |
| `/api/runners/register`, `/api/runners`, `/api/runners/:id/poll`, `/api/runners/:id/jobs/:job_id/result`, `/api/ai/approvals/:id/respond` | Distributed local Runner registration, polling, result reporting, and approval responses |
| `POST /mcp` | Built-in Streamable-HTTP MCP server (JSON-RPC 2.0) |

### Local Coding Agent & Built-in Tools

The local coding runtime registers Codex-compatible built-in tools (plus 2 optional web tools enabled with `--search`):

- **Filesystem & Patching**
  - `read_file` — line-sliced reads (`offset`/`limit` aliases) and Codex indentation-block extraction (`mode: "indentation"` with `anchor_line`/`max_levels`/`include_header`/`include_siblings`) with long-line truncation
  - `list_dir` — sorted directory listing with pagination (`offset`/`limit`/`depth`)
  - `find_files` — `.gitignore`-aware file discovery (via `rg --files`) with `include_hidden` and `sort_by: "mtime"`
  - `search_files` — content search (`case_insensitive`, `literal`, `files_only`, `context_lines`, `offset`, `sort_by: "mtime"`)
  - `apply_patch` — atomic multi-file `*** Begin Patch` patching (`*** End Patch` required, `*** End of File` support, V4A `@@ <context_anchor>` seeking, 4-pass fuzzy line matching, CRLF preservation, binary guards, `dry_run`, and multi-file undo snapshots)
- **Execution & Background Shells**
  - `shell_exec` — foreground command execution under sandbox and ExecPolicy (`workdir`, `justification`, `sandbox_permissions: "require_escalated"`)
  - `shell_start`, `shell_poll`, `shell_stop` — managed background shells with stdin (`chars`), polling (`yield_time_ms`), signal termination (`TERM`/`INT`/`KILL`), and optional zero-dependency POSIX PTY (`tty: true`, `cols`/`rows`, plus live `write_stdin` PTY resize)
- **Planning, Interaction & Subagents**
  - `update_plan` — live structured task checklist updates
  - `request_user_input` — interactive clarifying questions inside the agent loop
  - `delegate_task` — bounded synchronous delegation (supports built-in & custom roles, `background`, `fork_context`, `cwd`, model/effort overrides)
  - `spawn_agent`, `send_to_agent` (`send_input`), `wait_agent` (`wait`), `list_agents`, `close_agent`, `resume_agent`, `spawn_agents_on_csv` — async multi-turn subagent orchestration with mid-turn steering, closed-agent resume archive, RFC-4180 CSV batch fan-out, `wait_all`/first-done synchronization, cooperative cancellation, and concurrency/depth limits
- **Multimodal & MCP Resources**
  - `view_image` — magic-byte image inspection (`PNG`, `JPEG`, `GIF`, `WEBP`)
  - `list_mcp_resources`, `list_mcp_resource_templates`, `read_mcp_resource` — query resources and URI templates exposed by connected MCP servers
- **Optional Web Tools (`--search`)**
  - `web_search`, `fetch_webpage`

#### Context, Configuration & Extensibility

- **Hierarchical Instructions:** Discovers `AGENTS.override.md`, `AGENTS.md`, and `CLAUDE.md` across workspace levels with `project_doc_max_bytes` / `project_doc_fallback_filenames` limits, plus `personality`, `model_verbosity`, `hide_agent_reasoning`, `developer_instructions`, and `model_instructions_file` controls.
- **Skills, Prompt Templates & Subagent Roles:** Local `SKILL.md` discovery (with sibling `agents/openai.yaml` metadata: `display_name`, `short_description`, `default_prompt`, `allow_implicit_invocation`), custom `/prompts:<name>` templates (`$1`–`$9`, `$ARGUMENTS`, `KEY=VALUE`), and custom subagent role definitions under `.pico-agent/agents/*.md`, `~/.pico-agent/agents/*.md`, or `[agents.<role>]` TOML entries (with `config_file` refs, `mode`, `model`, `reasoning_effort`, `max_turns`, `tools`, `disallowed_tools`, and `agents.job_max_runtime_seconds`; `.codex/` and `.agents/` compatibility supported).
- **Layered Config, Requirements & Auth Store:** Supports `config.json` and zero-dependency `config.toml` (including `.codex/config.toml`, `[sandbox_workspace_write]`, `[history].persistence`, `[tui]`, `[agents]`, `service_tier` / `fast_mode`, `model_reasoning_summary`, `minimal`/`xhigh` effort levels, and `web_search = "live"|"cached"|"disabled"`), enterprise `requirements.toml` enforcement (`PICO_AGENT_REQUIREMENTS_FILE` / `CODEX_REQUIREMENTS_FILE` / `/etc/pico-agent/requirements.toml` / `/etc/codex/requirements.toml`) with per-key origin/layer tracking, named profiles, feature flags, Git-enriched session metadata (`git_branch`, `git_commit`, `forked_from`), and `0600`-permissioned `auth.json` credentials.
- **Model Wire Options:** Supports Responses API `text.verbosity`, `reasoning.summary`, `service_tier` (`fast` -> `priority`, `flex`), and `minimal` / `xhigh` reasoning effort levels.
- **MCP Integration:** Persistent pooled stdio and HTTP MCP transports (`mcp_pool`), `${ENV}` interpolation in `env`/`headers`, `enabled_tools`/`disabled_tools`/`env_vars` filtering, resource reads, and standalone stdio `mcp-server` exposure (`tools`, `logging`, `prompts`, `resources`, live `notifications/message` and `notifications/progress`).
- **Hooks & Resilience:** Trust-gated lifecycle hooks (`SessionStart`, `UserPromptSubmit`, `PreToolUse`, `PostToolUse`, `Stop`, `PreCompact`, `PostCompact`) with glob/pipe matchers and structured JSON stdout (`decision`/`reason`/`updatedInput`/`additionalContext`), mixed-batch parallel read-only tool partitioning, `Retry-After` + jitter backoff, empty-response recovery, doom-loop protection, and model-aware automatic + emergency context-overflow compaction.

### Sandboxing, Trust & Execution Policy

- **Bubblewrap (`bwrap`) & Landlock LSM Isolation:** Enforces `read-only`, `workspace-write`, and `danger-full-access` modes with `--unshare-pid` (automatically falls back to Linux Landlock LSM kernel sandboxing when `bwrap` is unavailable). Protects against path traversal and unauthorized `.git` / git-worktree (`gitdir` + `commondir`) writes, and mounts config/hook directories (`.pico-agent`, `.codex`, `.agents`) read-only across workspace and `--add-dir` roots (including background shells).
- **Environment Scrubbing:** `shell_environment_policy` controls which variables reach shell commands (`core` / `all` / `none`, plus `include` / `exclude` / `set`).
- **Chained ExecPolicy & Approvals:** Evaluates commands against `allow` / `prompt` / `forbid` rules with shell-wrapper unwrapping and safe-readonly / danger guards. Supports Starlark `.rules` `prefix_rule` parsing with `justification` and `match`/`not_match` validation (`execpolicy check|validate`). Approval modes support `on-request`, `on-failure` (unsandboxed escalation on failure), and `never`.
- **Workspace Trust Gating:** Managed via `config trust|untrust`. Untrusted workspaces cannot activate `danger-full-access`, `approval: never`, extra writable roots, sandbox network access, `exec_policy` allow rules, `notify`, `hooks`, `model_instructions_file`, or workspace MCP servers.

### Interactive TUI & Desktop Local Workbench

#### Terminal TUI (`cli`)

- **Rendering & Navigation:** Full-screen alternate-screen layout with synchronized flicker-free rendering and SGR mouse capture (`?1000h`/`?1006h`) enabled by default (hold `Shift` to select). Press `/mouse off` (`Alt+M`) or set `tui_mouse_scroll=false` to switch to native terminal drag selection with terminal Alternate Scroll (`?1007h`). Includes syntax-highlighted Markdown and code blocks, colorized diffs with `(+N -M)` stats, collapsed exploration summaries (`Explored N reads, M searches — Ctrl+O expand`), large bracketed paste pills (`[Pasted #K: ...]`), live `update_plan` checklist, model-aware context gauge (`ctx %`), `[img:N]` attachment badge, and per-tool elapsed timers.
- **Modal Pickers:** `/model` (live filtering), `/resume`, `/rewind` (also double-`Esc` when idle), `/approvals` (`/permissions`), `/effort`, `/personality` (`pragmatic` / `friendly` / `terse`), `/features` (`/experimental`), `/prompts`, `/skills`, `/mcp`, `/find` (`Ctrl+F`), `request_user_input` Q&A modal, and `Ctrl+R` persistent history search.
- **Workflow Commands:** `/plan`, `/review`, `/diff`, `/undo`, `/compact`, `/steer` (live mid-turn steering), `/retry` (`Alt+R`), `/fast [on|off|flex|priority|status]`, `/effort`, `/mouse`, `/theme [codex|nord|mono]` (honors `NO_COLOR`), `/statusline`, `/rename` (`/title`), `/rules`, `/hooks`, `/search`, `/image`, `/ps`, `/clean` (stop background shells & close subagents), `/agents` (`/agent` alias; `defs`, `inspect <id>`, `stop <id|all>`), `/add-dir`, `/config`, `/debug-config`, `/fork`, `/status`, `/export`, `/copy` (OSC52 + `wl-copy`/`xclip`), `/init`, `/help`, `/new` (`/clear`), `!<cmd>` shell passthrough, and fuzzy `@file` (incl. `@file:L10-L30`), `$skill`, and `/prompts:<name>` Tab completion.
- **Keybindings:** `Shift+Tab` (cycle `PLAN` / `EDIT` / `AUTO`), prompt queueing while running (`Alt+↑` to edit queued prompt), `Esc` interrupt, `Ctrl+G` external editor (`$VISUAL` / `$EDITOR`), `Ctrl+O` expand/collapse tool outputs and diffs, `Ctrl+T` toggle thinking, `Ctrl+L` redraw, `Ctrl+Z` suspend/resume, multiline bracketed paste, word-wise navigation/deletion (`Ctrl+←/→`, `Alt+B/F/D/Backspace`), and `1`–`5` / `a`/`s`/`d`/`f`/`p` approval shortcuts (`p` persists an allow rule).

#### Desktop Local Workbench (`app-server`)

The JSON-RPC 2.0 stdio sidecar mirrors local TUI capabilities for the Tauri desktop app:

- Live plan checklist, reasoning effort & personality selectors, and web search toggle
- Undo, Rewind checkpoints, Compact, and Review / Git diff
- Sessions drawer (`session/list`, `session/search`, `session/rename`, `session/fork`, Markdown `session/export`), Processes drawer (`process/*`), and Subagents drawer (`subagent/list`, `subagent/defs`, `subagent/get`, `subagent/spawn`, `subagent/send`, `subagent/cancel`, `subagent/close`, live `subagent/event` updates)
- Prompts & Skills quick insertion, `@file` autocomplete (`workspace/files`), `request_user_input` cards (`input/request` + `input/respond`), and live mid-turn steering (`turn/steer`)
- Policy & MCP drawer: workspace trust toggle (`config/trust`), `configRequirements/read`, `account/read`, `doctor/run` health diagnostics (with Landlock ABI & effective backend), `sandbox/status`, `model/list`, interactive PTY `command/exec` (`command/exec/write`, `command/exec/resize`, `command/exec/terminate`), `thread/read`, `thread/name/set`, feature flags (`features/*`), MCP CRUD/test/resources browser (`mcp/*`), and live `exec_policy/check` with rule management
- Transports: `stdio://`, `unix://PATH`, and loopback RFC 6455 WebSocket (`ws://127.0.0.1:PORT`)

---

## CLI Reference

| Subcommand | Purpose |
|---|---|
| `serve` *(default)* | Start the HTTP/SSE server (`--port N`, `--workers N`, `--loopback-only`) |
| `cli` | Interactive full-screen TUI (falls back to line-oriented REPL when non-TTY or with `--plain`) |
| `exec` | Non-interactive one-shot execution (`exec resume --last\|<id>`, `exec review`, `--effort minimal\|xhigh`, `--fast`, `--approve-for-me`, `--strict-config`, `--ignore-user-config`, `--ignore-rules`, `--remote`, `--output-schema`, `--experimental-json`, `--search`, `-i`) |
| `resume` / `fork` | Resume or branch a saved session (`--last`, `<id>`, or interactive picker) |
| `sessions` | Manage persisted sessions (`list`, `search`, `show`, `rename`, `delete`, `export`, `prune`) |
| `review` | Read-only git code review (`--uncommitted`, `--base <ref>`, `--commit <sha>`, `--title <name>`) |
| `mcp` | Manage local MCP servers (`list`, `add`, `get`, `enable`, `disable`, `remove`, `test`, `tools`, `resources`, `read-resource`, `login`, `logout`) |
| `mcp-server` | Expose `pico-agent` as a stdio MCP server |
| `sandbox` | Execute an arbitrary command directly inside the configured sandbox |
| `config` | Inspect and update layered config (`show`, `get`, `set`, `unset`, `trust`, `untrust`, `rules`, `profiles`) |
| `execpolicy` | Evaluate and validate shell commands and `.rules` files (`check --ignore-rules`, `validate`) |
| `apply` | Apply a patch directly without calling an LLM (`--check`, `--stat`, `--path`) |
| `worktree` | Manage isolated git worktrees (`list`, `create`, `diff`, `apply`, `merge`, `remove`, `clean`) |
| `memories` | Manage cross-session local memories (`list`, `add`, `forget`, `clear`) |
| `doctor` | Check config, auth, sandbox, MCP, subagent definitions, and trust health (`--json`) |
| `agents` | Inspect and scaffold built-in/custom subagent definitions (`list`, `show <name>`, `create <name>`) |
| `login` / `logout` / `auth` | Manage local API credentials in `auth.json` (`0600`) |
| `features` | List, enable, or disable feature flags (`web_search`, `hooks`, `mcp_pool`, `mcp_lazy_startup`, `auto_compact`, `bell`, `thinking`, `subagents`, `memories`) |
| `completion` | Generate shell completion scripts (`bash`, `zsh`, `fish`) |
| `app-server` | Run the JSON-RPC 2.0 server (`--listen stdio://\|unix://PATH\|ws://127.0.0.1:PORT`, `generate-json-schema --out <DIR>`, `generate-ts --out <DIR>`) |
| `runner` | Run a local workspace Runner connected to a remote `serve` instance |
| `--version` / `-V` | Print binary version |

### Examples

```bash
# Start HTTP/SSE server
JWT_SECRET='your-strong-random-secret' ./scripts/run.sh
./build/pico-agent serve --port 8080 --workers 4

# Interactive TUI with extra writable directory, web search, and image attachment
./build/pico-agent cli -C /path/to/repo --add-dir /path/to/shared --effort high --search -i ui.png -p default

# Resume, fork, or run a read-only git review
./build/pico-agent resume -C /path/to/repo --last
./build/pico-agent fork -C /path/to/repo --last
./build/pico-agent review -C /path/to/repo --uncommitted -o review.md

# Non-interactive exec with JSON Schema validation, JSONL events, and notify hook
./build/pico-agent exec -C /path/to/repo --full-auto --search -i screen.png \
  --output-schema schema.json -o result.json \
  -c max_turns=25 -c notify='printf "%s\n" "$1" >> ~/.pico-agent/notify.log' "audit build warnings"
./build/pico-agent exec --experimental-json -C /path/to/repo "audit repo"
./build/pico-agent exec resume --last -C /path/to/repo "summarize the top 2 fixes"

# Sandbox, policy, patch, MCP, auth, config, and diagnostics
./build/pico-agent sandbox -C /path/to/repo -s read-only -- make test
./build/pico-agent execpolicy check -C /path/to/repo --rules policy.rules --json -- git status
./build/pico-agent apply -C /path/to/repo --check < change.patch
./build/pico-agent mcp add fs -- npx -y @modelcontextprotocol/server-filesystem .
./build/pico-agent mcp-server -C /path/to/repo -s read-only
./build/pico-agent login --with-api-key --provider openai --model gpt-4o-mini
./build/pico-agent auth status --json
./build/pico-agent doctor -C /path/to/repo --json
./build/pico-agent config set model gpt-4o-mini
./build/pico-agent features enable web_search

# Desktop sidecar, schema generation, remote unix socket, and distributed local Runner
./build/pico-agent app-server --cwd /path/to/repo --sandbox workspace-write --approval on-request
./build/pico-agent app-server generate-json-schema --out docs/protocol/app-server-v2
./build/pico-agent app-server generate-ts --out web/src/coding
./build/pico-agent app-server --listen unix:///tmp/pico.sock --cwd /path/to/repo
./build/pico-agent exec --remote unix:///tmp/pico.sock "summarize repo status"
./build/pico-agent cli --no-alt-screen --approve-for-me --strict-config --cwd /path/to/repo
./build/pico-agent runner --server http://your-server:8080 --token "$JWT" \
  --cwd /path/to/repo --sandbox workspace-write --approval on-request
```

#### Distributed Runner Trust Model

- **Local execution:** Coding tools dispatched to a Runner execute locally on the Runner host under its configured `workspace_root` and `sandbox_mode` — never on the remote `serve` host.
- **Server-side sandbox ceiling:** `POST /api/runners/register` clamps the stored `sandbox_mode` to a server-side ceiling (default: `workspace-write`, configurable via `PICO_RUNNER_MAX_SANDBOX_MODE`) and returns the effective `sandbox_mode`. The Runner only tightens (never loosens) its local sandbox to match. Tool dispatches requesting a higher `sandbox_mode` than the Runner's registered mode are rejected with `sandbox_escalation_denied`.
- **Approval mode:** `--approval-mode` defaults to `remote` (`local_approval = false`), meaning approval requests are routed to the cloud UI (`/api/ai/approvals/:id/respond`) without prompting on the Runner's local TTY, relying on `sandbox_mode` for local host isolation. Pass `--approval-mode local` to require interactive `/dev/tty` confirmation on the Runner machine.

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

## Configuration & Database

### Environment Variables

| Variable | Scope | Description | Default |
|---|---|---|---|
| `JWT_SECRET` | Server | **Required.** JWT signing secret (rejects empty/weak defaults) | — |
| `PORT` | Server | HTTP listening port | `8080` |
| `PICO_AGENT_WORKERS` | Server | Worker thread count (`1`–`16`) | `4` |
| `PICO_AGENT_DB_DRIVER` | Server | Database driver | `sqlite` |
| `PICO_AGENT_DB_DSN` | Server | SQLite database file path | `./data/pico-agent.db` |
| `PICO_AGENT_READ_TIMEOUT_MS` | Server | Read timeout in ms (`0` disables timeout for long SSE streams) | `0` |
| `RSA_KEY_PATH` | Server | RSA private key path (auto-generated when unset) | — |
| `CORS_ORIGIN` | Server | Comma-separated allowed CORS origins (empty = wildcard) | `*` |
| `AI_CONFIG` | Server | Path to AI provider configuration file | `config/ai.json` |
| `AI_API_KEY` | Server / CLI | Fallback API key when provider `api_key` is empty or holds a placeholder | — |
| `AI_API_ENDPOINT` / `OPENAI_BASE_URL` | CLI / TUI | Endpoint override when using the default placeholder config | — |
| `AI_MODEL` | CLI / TUI | Model override when using the default placeholder config | — |
| `PICO_AGENT_HOME` | CLI / TUI | Home directory for `config.toml`/`config.json`, `auth.json`, `mcp.json`, `AGENTS.md`, `skills/`, `prompts/` | `~/.pico-agent` |
| `PICO_AGENT_DOC_MAX_BYTES` | CLI / TUI | Combined byte budget for hierarchical `AGENTS.md` loading | `32768` |
| `PICO_AGENT_SESSION_DIR` | CLI / TUI | Directory for persisted CLI/TUI sessions | `~/.pico-agent/sessions` |
| `PICO_AGENT_HISTORY_FILE` | CLI / TUI | Persistent JSONL input history path | `<session_dir>/history.jsonl` |
| `PICO_AGENT_CTX_WINDOW` | CLI / TUI | Context window size used for the TUI `ctx %` gauge | `128000` |
| `VISUAL` / `EDITOR` | CLI / TUI | External editor invoked by `Ctrl+G` | `vi` |

### Configuration Files

- `~/.pico-agent/ai.json` — user-level model provider configuration (CLI/TUI discovery order: `--config` > `AI_CONFIG` > `~/.pico-agent/ai.json` > `config/ai.json` > binary-adjacent config). Provider `api_key` accepts `${ENV_VAR}` references, e.g. `"api_key": "${GATEWAY_API_KEY}"`; an unset referenced variable fails instead of falling back to `AI_API_KEY`.
- `config/ai.json` — model providers, default provider/model, context window size, system prompt, privacy mode, and optional Qdrant vector store settings.
- `config/ai_tool_routing.sample.json` — sample tool routing rules.
- `~/.pico-agent/` (or `$PICO_AGENT_HOME`) — local coding config (`config.toml` / `config.json`), credentials (`auth.json`), MCP definitions (`mcp.json`), global instructions (`AGENTS.md`), skills (`skills/`), prompt templates (`prompts/`), and sessions (`sessions/`).

### Segmented Auto-Continuation (Main Coding Agent)

When enabled, the main Coding Agent (`cli`, `exec`, `review`, `tui`, `app-server`) can continue across multiple bounded segments within a single turn after hitting the per-segment `max_turns` tool-use iteration limit, using an internal hidden checkpoint summary between segments.

| Key | Type | Default | Range | Notes |
| --- | --- | --- | --- | --- |
| `auto_continue` | boolean | `false` | `true` / `false` | Disabled by default; legacy single-segment behavior is unchanged when `false` |
| `max_segments` | integer | `10` (when unset) | `1..100` | Maximum segments executed within one turn |
| `task_timeout_sec` | integer | `0` | `0..604800` | Task-wide wall-clock timeout in seconds (`0 = unlimited`) |
| `task_token_budget` | integer | `0` | `0..INT_MAX` | Task-wide cumulative token budget (`0 = unlimited`), includes hidden checkpoints |
| `task_cost_budget_usd` | number | `0.0` | `>= 0.0` | Task-wide cumulative cost budget in USD (`0 = unlimited`), includes hidden checkpoints |

- `max_turns` controls tool-use iterations **per segment** (pass `-c auto_continue=true` to enable continuation, e.g. `pico-agent exec -c auto_continue=true -c max_segments=5 --max-turns 40 "..."`).
- Hidden checkpoint summaries are internal only: they are never streamed, displayed, saved to session history, or exported into compacted history.
- Subagents, `mcp-server`, and the remote HTTP chat API do not auto-continue.
- When a segment or global budget limit is reached, sending `continue` starts a new turn with refreshed per-turn budgets.

### Database Migrations

On startup, `serve` automatically applies SQLite migrations under `sql/migrations/sqlite/`. The historical
`V001`–`V020` chain is consolidated into a single idempotent baseline, `V001__baseline.sql` (every statement is
`IF NOT EXISTS`, so re-running it on an already-migrated database is a no-op). It creates:

- **Auth & Sessions:** `users`, `user_refresh_tokens`, `oauth_auth_states`, `totp_used_steps`, `auth_device_tickets`, `runtime_instances`
- **AI Chat, Tools & Traces:** `ai_sessions`, `ai_messages`, `ai_session_summaries`, `ai_traces`, `ai_settings`, `ai_consumed_nonces`
- **MCP, Skills & Tasks:** `mcp_server`, `mcp_server_tool`, `ai_skills`, `async_tasks`
- **User Memories:** `ai_user_memories`, `ai_memory_sync_outbox`

Schema changes are append-only: add the next versioned script (`V002__*.sql` onwards) rather than editing the
baseline. Databases created from the pre-consolidation chain (`V001..V020` ledger) are automatically converged onto
`V001__baseline.sql` inside a single transaction on startup; `./scripts/rebase_sqlite_baseline.sh` is also available
for offline rebase with a timestamped backup.

---

## Verification & Testing

```bash
# Unit tests, real-PTY checks, CLI subcommands, and mock-LLM E2E TUI suite (tests/e2e/verify_tui_e2e.py)
./tests/e2e/verify_tui.sh

# Subagent engine, custom definitions, async parallel/multi-turn/steering, limits, tool filtering, and fork_context
./tests/e2e/verify_subagent.sh

# Coding core, tools, patch engine, sandbox/bwrap, ExecPolicy/.rules, trust gating, TOML config, prompts/skills, local MCP, and subagent suite
./tests/e2e/verify_coding_core.sh

# app-server JSON-RPC parity suite (plus optional Rust/Web checks)
./tests/e2e/verify_app_server.sh

# Runner broker and integration checks
./tests/e2e/verify_runner.sh

# Memory safety checks (ASan + UBSan; custom flags also accepted, e.g. PICO_SANITIZE=address)
PICO_SANITIZE=ON ./scripts/build.sh
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
./tests/e2e/verify_tui.sh
# Restore a normal build: PICO_SANITIZE=OFF ./scripts/build.sh
```

---

## Project Documents

- [CONTRIBUTING.md](CONTRIBUTING.md) — development workflow, conventions, commit format, and releasing
- [docs/README.md](docs/README.md) — documentation index (architecture, design, deploy, protocol schemas)
- [docs/development/testing.md](docs/development/testing.md) — testing matrix and sanitizer workflow
- [CHANGELOG.md](CHANGELOG.md) — release history (Keep a Changelog format)
- [AGENTS.md](AGENTS.md) — engineering constraints enforced on AI-assisted changes
