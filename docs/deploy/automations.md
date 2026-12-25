# Deploy — Phase 4 Automations & Background Work

Scope: thread-host scheduler (`workspace/automation/*`), review queue
(`workspace/review/*`), reusable threads (`workspace/threadTemplate/*`),
heartbeat notification, and the desktop **Automations** view.

No database migration, no new dependency, no Tauri/desktop shell change: the
existing `app-server` bridge forwards arbitrary host RPC methods and events, so
only the `pico-agent` binary and `web/dist/` are rebuilt.

## 1. Preflight

- Target: Linux desktop (thread host runs in `app-server --thread-host`).
- Data files added under `$PICO_AGENT_HOME/desktop/` (directory `0700`, files
  `0600`):
  - `automations.json` (`{"version":2,"automations":[...]}`)
  - `automation_runs.json` (`{"version":2,"runs":[...]}`, newest ≤ 500)
  - `review_queue.json` (`{"version":2,"items":[...]}`)
  - `thread_templates.json` (`{"version":2,"templates":[...]}`)
- Existing catalogs (`projects.json`, `entries.json`, `APP_HOST_CATALOG_VERSION
  1`) and SQLite migrations are untouched.
- Upgrade path: files with `"version":1` are treated as empty (no error).
  Unknown versions or corrupt JSON produce a host warning and the file is moved
  to `<name>.corrupt-<timestamp>`; the host continues with an empty catalog.
- No secrets are written to any automation catalog (schemas carry no
  credential fields). Review content is treated as untrusted data.
- Remote `serve` connections keep `capabilities.automations = false`; the
  Automations view shows a local-host-only notice there.

## 2. Build

```bash
./scripts/vibe.sh build --strict      # C backend, zero warnings
cd web && npm run build               # tsc --noEmit + Vite build
cd desktop/src-tauri && cargo check   # no changes; sanity only
```

## 3. Verification gates

```bash
./scripts/vibe.sh unit --no-build automation_cron automation_catalog thread_host
./tests/e2e/verify_app_server.sh      # includes the Phase 4 section
./scripts/vibe.sh web                 # vitest + tsc + vite build
./scripts/vibe.sh guard               # 0 violations (soft warnings only)
```

Memory-safety spot check (restore the default build afterwards):

```bash
PICO_SANITIZE=ON ./scripts/build.sh
LD_PRELOAD=/usr/lib/libasan.so.8 ./build/pico-agent app-server --thread-host --listen stdio
PICO_SANITIZE=OFF ./scripts/build.sh
```

## 4. Runtime preflight after deploy

1. Start the desktop app (or `pico-agent app-server --thread-host --listen
   stdio`).
2. `workspace/hostInfo` → `capabilities.automations === true` for the local
   connection; remote `serve` connection reports `false`.
3. `workspace/automation/list` returns `{ "automations": [...] }` (empty on a
   fresh home, no error).
4. Wait one heartbeat cycle (≤ 30 s) → `workspace/automation/heartbeat`
   notifications carry `{ nowMs, dueCount, runningCount }`.
5. Catalog files exist with mode `0600` after the first save.

## 5. Rollback

- Behaviour is additive: the new RPCs are only registered in thread-host mode
  and the UI is capability-gated. Rolling back the binary/`web/dist` to the
  previous release leaves the new JSON files in place; they are simply ignored
  by older builds and can be deleted safely.
- If a catalog file is corrupted by a failed write, the host already backs it
  up to `<name>.corrupt-<ts>` and starts empty; restore the backup only if its
  contents are known good.
- No destructive remote operations, no `git push`, no production config
  changes are part of this phase.
