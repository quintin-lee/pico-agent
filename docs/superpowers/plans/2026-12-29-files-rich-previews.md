# Files 富预览 Implementation Plan (Phase 5)

> **For agentic workers:** Execute inline task-by-task, writing tests first and verifying with `./scripts/vibe.sh`. Design contract: `docs/superpowers/specs/2026-12-29-files-rich-previews-design.md`. Repository rules in `AGENTS.md` forbid unsolicited `git commit`; batch commits happen only on explicit user request.

**Goal:** A "Files" tab in the desktop Context Panel: lazy file tree of the active thread's workspace with client-side filter, tree/preview full-screen toggle, rich previews (highlighted code, rendered Markdown with source toggle, image thumbnail + zoom), and a git status overlay with jump-to-Diff.

**Architecture:** Two new C host RPC units (`thread_host_files.c` core + `thread_host_files_rpc.c` handlers) dispatched via `th_dispatch_ext_request`, registered local-host-only with a `fileBrowser` capability flip. Frontend: thin `hostRpc` wrappers + two panels under `web/src/desktop/repo/`, reusing `chat/codeHighlight.ts` and `chat/Markdown.tsx` (zero new npm deps). Git overlay reuses the existing `workspace/git/diff` RPC.

**Tech Stack:** C23 strict warnings (`-Wall -Wextra -Wpedantic`), `csilk_json_t`, existing host policy guards (`thread_host_policy.c`), vitest-style frontend tests under `web/src/desktop/__tests__/`, E2E extension in `tests/e2e/verify_app_server.sh`.

---

## Contract

```jsonc
// workspace/file/list  {threadId | cwd | projectId, path?}
// → { entries: [{name, path, kind:"dir"|"file", size, mtimeMs}], parent, truncated }
// workspace/file/read  {threadId | cwd | projectId, path, maxBytes?}
// → { encoding:"utf8", content, truncated, size }
// | { encoding:"base64", mime, data, size }
// | { encoding:"binary-unsupported", size }
```

- Path rules: `path` is workspace-root-relative; resolved + realpath'd; must stay
  inside the root or the request fails `-32602` (symlink escape included).
  Max depth 32. `.git` always skipped; noise list skipped unless the exact
  directory is requested: `node_modules`, `target`, `dist`, `build`, `.deps`,
  `__pycache__`. Dirs sort first, then files, alphabetical. >2000 entries at a
  level → `truncated: true`.
- Read rules: default/hard cap `maxBytes` = 1 MiB (clamp larger requests, set
  `truncated` cutting on a UTF-8 boundary). Binary sniff: NUL byte in first
  8 KiB. Image mimes: png/jpeg/gif/webp (base64, decoded cap 4 MiB); svg is
  utf8. Non-image binary → `binary-unsupported`.
- Errors: `-32602` invalid params / path escape; `-32003` workspace unresolved
  or denied; `-32000` internal IO failure.
- Capability: `workspace/hostInfo` caps gain `fileBrowser: true` locally;
  remote `serve` stays absent/false. Handlers never registered in serve mode.

## Files

- Create: `src/cli/app_server/host/thread_host_files.c` — listing, containment,
  sniffing, size caps (core, ≤300 lines).
- Create: `src/cli/app_server/host/thread_host_files_rpc.c` — two RPC handlers
  + target resolution (≤250 lines).
- Modify: `src/cli/app_server/host/thread_host_ext.c` — dispatch
  `workspace/file/` prefix (one `strncmp` line).
- Modify: `src/cli/app_server/host/thread_host_catalog_rpc.c` — `fileBrowser`
  cap in local `hostInfo`.
- Create: `tests/unit/test_files_host.c` — core logic tests via
  `./scripts/vibe.sh unit files_host`.
- Modify: `tests/e2e/verify_app_server.sh` — append Files section.
- Create: `web/src/desktop/repo/fileTypes.ts` — response types.
- Create: `web/src/desktop/repo/filesSource.ts` — `listFiles`/`readFile`
  wrappers with shape checks.
- Create: `web/src/desktop/repo/FilesPanel.tsx` — tree + filter + badges.
- Create: `web/src/desktop/repo/FilePreview.tsx` — encoding dispatch renderers.
- Modify: `web/src/desktop/store/desktopState.ts` — add `'files'` to
  `RightPanelTab`.
- Modify: `web/src/desktop/shell/ContextPanel.tsx` — add Files tab to
  `LOCAL_TABS` (local connections only).
- Modify: `web/src/desktop/model/normalize.ts` — `LOCAL_CAPABILITIES`
  `fileBrowser: true`; remote unchanged.
- Create: `web/src/desktop/__tests__/files.test.ts` — source/badge/dispatch
  tests.

No `web/src/api/types.ts` / `localAgent.ts` / Tauri changes: host RPC surface
is desktop-only and the Tauri bridge forwards arbitrary methods already.

---

### Batch 1 — C host RPCs (test-first)

- [ ] Write `tests/unit/test_files_host.c` with failing tests (temp workspace
      via `mkdtemp`):
  - list: root returns dirs-then-files alphabetical; nested path works;
    `.git`/`node_modules` skipped; explicit `path=node_modules` still lists;
    2001-entry level sets `truncated`; depth >32 rejected.
  - containment: `../outside`, absolute path, and symlink-to-outside all
    rejected; symlink inside root allowed and resolved.
  - read: utf8 content + size; oversized file clamps to 1 MiB with
    `truncated` on a UTF-8 boundary (multi-byte char split test); NUL-sniff
    binary → `binary-unsupported`; small PNG bytes → `base64` + `image/png`;
    >4 MiB image → `binary-unsupported`.
- [ ] Implement `thread_host_files.c` + `thread_host_files_rpc.c`; wire
      dispatch and cap. Run `./scripts/vibe.sh build --strict` and
      `./scripts/vibe.sh unit files_host` until green.
- [ ] `./scripts/vibe.sh guard` — both new C units under budget; no new
      warnings.

### Batch 2 — Frontend (depends on Batch 1 RPC names frozen)

- [ ] Write `web/src/desktop/__tests__/files.test.ts` failing tests:
      `listFiles`/`readFile` shape checks reject malformed responses;
      git-diff → `path→status` map builder (M/A/U, rename both sides);
      encoding dispatch picks code/markdown/image/unsupported cards.
- [ ] Implement `fileTypes.ts`, `filesSource.ts`, `FilesPanel.tsx`
      (expand cache keyed by path, invalidated on cwd change and
      `repoRefreshTick`; filter = case-insensitive path substring),
      `FilePreview.tsx`; add `'files'` tab + capability + `LOCAL_TABS` entry.
- [ ] `cd web && npm run build` (tsc + vite) green; new TSX files within
      250/400-line budget (`FilesPanel` may justify up to 300).

### Batch 3 — Verification (depends on Batches 1+2)

- [ ] Extend `tests/e2e/verify_app_server.sh` (append, keep existing
      assertions): `workspace/file/list` root + nested; `read` text/image/
      unsupported shapes; traversal (`../../etc/passwd`) → `-32602`;
      `hostInfo.caps.fileBrowser === true`.
- [ ] `./scripts/vibe.sh test app_server` and `./scripts/vibe.sh sanitize
      files_host` green; `./scripts/vibe.sh web` green.
- [ ] Optional polish (non-blocking): image zoom modal keyboard close,
      drag-select text in preview.

## Dependency matrix

| Batch | Depends on | Ownership notes |
|---|---|---|
| 1 | spec approved | C units + unit test; `thread_host_ext.c` single-line dispatch only |
| 2 | Batch 1 merged | `repo/` new files + 3 one-line modifications (state/panel/normalize) |
| 3 | Batches 1+2 | E2E append + verification runs |

Notes: `CMakeLists.txt` GLOB picks up new `.c` files automatically. Do not
touch `sql/migrations/` (no schema change), `web/dist/`, or
`desktop/src-tauri/`. All list/read responses are read-only; no ExecPolicy
or sandbox changes — browsing never escalates trust.