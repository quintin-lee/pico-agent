# pico-agent CLI Reference

Full subcommand reference, HTTP API endpoints, usage examples, and the
distributed Runner trust model. For the project overview see
[../README.md](../README.md); for configuration details see
[configuration.md](configuration.md).

## Key API Endpoints (`serve`)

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

## Subcommands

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

## Examples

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

## Distributed Runner Trust Model

- **Local execution:** Coding tools dispatched to a Runner execute locally on the Runner host under its configured `workspace_root` and `sandbox_mode` — never on the remote `serve` host.
- **Server-side sandbox ceiling:** `POST /api/runners/register` clamps the stored `sandbox_mode` to a server-side ceiling (default: `workspace-write`, configurable via `PICO_RUNNER_MAX_SANDBOX_MODE`) and returns the effective `sandbox_mode`. The Runner only tightens (never loosens) its local sandbox to match. Tool dispatches requesting a higher `sandbox_mode` than the Runner's registered mode are rejected with `sandbox_escalation_denied`.
- **Approval mode:** `--approval-mode` defaults to `remote` (`local_approval = false`), meaning approval requests are routed to the cloud UI (`/api/ai/approvals/:id/respond`) without prompting on the Runner's local TTY, relying on `sandbox_mode` for local host isolation. Pass `--approval-mode local` to require interactive `/dev/tty` confirmation on the Runner machine.