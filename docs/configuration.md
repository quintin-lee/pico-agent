# Configuration & Database

Environment variables, configuration files, segmented auto-continuation, and
SQLite migrations. For CLI subcommands see [cli.md](cli.md); for the project
overview see [../README.md](../README.md).

## Environment Variables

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

## Configuration Files

- `~/.pico-agent/ai.json` — user-level model provider configuration (CLI/TUI discovery order: `--config` > `AI_CONFIG` > `~/.pico-agent/ai.json` > `config/ai.json` > binary-adjacent config). Provider `api_key` accepts `${ENV_VAR}` references, e.g. `"api_key": "${GATEWAY_API_KEY}"`; an unset referenced variable fails instead of falling back to `AI_API_KEY`.
- `config/ai.json` — model providers, default provider/model, context window size, system prompt, privacy mode, and optional Qdrant vector store settings.
- `config/ai_tool_routing.sample.json` — sample tool routing rules.
- `~/.pico-agent/` (or `$PICO_AGENT_HOME`) — local coding config (`config.toml` / `config.json`), credentials (`auth.json`), MCP definitions (`mcp.json`), global instructions (`AGENTS.md`), skills (`skills/`), prompt templates (`prompts/`), and sessions (`sessions/`).

## Segmented Auto-Continuation (Main Coding Agent)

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

## Database Migrations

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