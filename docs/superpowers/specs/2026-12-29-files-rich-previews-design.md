# Files 富预览 — Files Sidebar & Rich Previews (Phase 5, Design)

Status: **Approved design** · Author: quintin · Date: 2026-12-29

Companion to the desktop thread-host docs (`docs/architecture/automations.md`
covers the host catalog conventions this design reuses).

## 1. Problem & Goals

The desktop workbench has no file browsing capability: the sidebar only
navigates projects/threads, and the right Context Panel exposes Diff /
Worktrees / Checkpoints / Memories tabs. The C thread host has repo RPCs
(`workspace/git/*`, `workspace/worktree/*`) but **no file listing/reading
RPCs**.

Phase 5 adds a **Files tab to the right Context Panel**, bound to the active
thread's `cwd`, with:

1. Lazy single-level file tree with a filter box.
2. Tree/preview **full-screen toggle** inside the panel (no split view in
   phase 5; a detachable central preview may come later).
3. Rich previews: syntax-highlighted code (with line numbers), rendered
   Markdown (source toggleable), and image previews (thumbnail + zoom).
4. Git status overlay on tree nodes (`M` / `U` / `A`), with a jump-to-Diff
   affordance for modified files.

Non-goals (later phases): PDF/other binary previews, split-pane browsing,
file editing/writing, remote `serve` file browsing.

## 2. Architecture

Everything goes through the existing local thread host; Tauri stays a thin
bridge and no new frontend dependency is introduced.

| Layer | Change |
|---|---|
| C host (`src/cli/app_server/host/`) | new `thread_host_files.c` + `thread_host_files_rpc.c`: `workspace/file/list`, `workspace/file/read`; registered only in local thread-host mode |
| Capabilities | `workspace/hostInfo` caps gain `fileBrowser: true` (local only; remote `serve` stays `false`) |
| Frontend data (`web/src/desktop/repo/`) | `repoSource.listFiles/readFile` wrappers + types; new `FilesPanel.tsx` (tree) and `FilePreview.tsx` (renderer dispatch) |
| Frontend shell | `ContextPanel.tsx` adds a "Files" tab (local connections only, same capability gate as Automations) |
| Rendering reuse | `web/src/chat/codeHighlight.ts` (highlight.js) and `web/src/chat/Markdown.tsx` (incl. Mermaid) — zero new npm deps |
| Git overlay | reuses existing `workspace/git/diff` (working mode) — no new backend surface |

### 2.1 Backend RPCs

Dispatched from `th_dispatch_ext_request` (`thread_host_ext.c`), same error
conventions as the rest of the host surface (`-32602` invalid params,
`-32003` policy/sandbox denial, `-32000` internal).

**`workspace/file/list`**

```jsonc
// params
{ "threadId": "sess-...",          // or {cwd} / {projectId}; resolved like other repo RPCs
  "path": "src/desktop" }           // relative to workspace root; "" = root
// result
{ "entries": [
    { "name": "shell", "path": "src/desktop/shell", "kind": "dir",
      "size": 0, "mtimeMs": 1735459200000 },
    { "name": "App.tsx", "path": "src/desktop/shell/App.tsx", "kind": "file",
      "size": 4096, "mtimeMs": 1735459200000 } ],
  "parent": "src", "truncated": false }
```

- Single level per call (lazy tree); directories sorted first, then files,
  each alphabetically.
- Skips `.git` always; skips a configurable noise list by default
  (`node_modules`, `target`, `dist`, `build`, `.deps`, `__pycache__`) —
  hidden dot-directories other than the above are listed (they may be legit).
- `truncated: true` when a level exceeds 2000 entries.
- Max path depth 32; `path` must normalize inside the workspace root.

**`workspace/file/read`**

```jsonc
// params
{ "threadId": "sess-...", "path": "README.md", "maxBytes": 1048576 }  // maxBytes optional, clamped
// result — one of three shapes
{ "encoding": "utf8",   "content": "...", "truncated": false, "size": 4096 }
{ "encoding": "base64", "mime": "image/png", "data": "...", "size": 20480 }
{ "encoding": "binary-unsupported", "size": 999999 }
```

- Default and hard cap `maxBytes` = 1 MiB (request values above the cap are
  clamped, `truncated: true` set when content was cut on a UTF-8 boundary).
- Text vs binary detection: NUL-byte sniff in the first 8 KiB (same heuristic
  as git); image mimes supported: png, jpeg, gif, webp, svg (svg treated as
  text for highlighting but rendered as image when previewed).
- Images capped at 4 MiB decoded; larger images return
  `binary-unsupported` (thumbnailing is out of scope for phase 5; the UI
  shows a size hint instead).

### 2.2 Security boundaries (red lines)

1. **Path containment**: after `realpath()`-style resolution the target must
   stay inside the resolved workspace root; symlinks escaping the root are
   rejected with `-32602`. Reuse/extend the guards in
   `th_check_session_file_safe` (`thread_host_policy.c`) rather than
   duplicating logic.
2. **Local only**: handlers registered exclusively in local thread-host
   mode; `hostInfo` caps `fileBrowser` stays `false` on remote `serve`
   connections and the frontend hides the tab (same pattern as
   `capabilities.automations`).
3. **Read-only**: no write RPCs. Untrusted-workspace rules are unchanged —
   browsing does not escalate sandbox or trust.
4. **No secrets sprawl**: read results carry no environment; the response
   never includes paths outside the workspace root.
5. Denylist parity: `.pico-agent` / `.codex` / `.agents` directories are
   listed (read-only view) but never rendered as editable — there is no
   edit path at all in phase 5.

### 2.3 Frontend components

| File | Responsibility | Budget |
|---|---|---|
| `repo/fileTypes.ts` | `FileEntry`, `FileReadText`, `FileReadImage`, `FileReadUnsupported` types | ≤100 lines |
| `repo/filesSource.ts` | `listFiles(target, path)`, `readFile(target, path)` thin `hostRpc` wrappers, response-shape checks (mirrors `repoSource.ts` style) | ≤120 lines |
| `repo/FilesPanel.tsx` | tree view: expand/collapse cache, filter input (client-side, matches path substring), git-status badges, breadcrumb + preview toggle state | ≤300 lines (justify if 300–500) |
| `repo/FilePreview.tsx` | encoding dispatch: code → `codeHighlight` + line numbers; markdown → `Markdown` component with source toggle; image → thumbnail + click-to-zoom modal; unsupported → size hint | ≤250 lines |
| `shell/ContextPanel.tsx` | add "Files" tab to `LOCAL_TABS` (local connections only) | minimal diff |

State is component-local (`useState`/`useCache`), consistent with the other
repo panels (`CheckpointsPanel`, `WorktreesPanel`) — no global reducer
churn. A `Map<path, entries>` cache in `FilesPanel` avoids re-listing
collapsed subtrees; invalidated on thread `cwd` change and on
`repoRefreshTick` bump.

### 2.4 Git status overlay

- When the Files tab mounts (and on `repoRefreshTick`), call the existing
  `workspace/git/diff` (working mode) once; build a `path → status` map
  (`M` modified, `A` added/staged, `U` untracked; renames map both sides).
- Tree nodes render a colored status letter; preview header shows a
  "View in Diff" button for status ≠ clean that switches the panel to the
  Diff tab with the file pre-selected (reuses the existing
  `DiffReviewPanel.handleOpenFile` path).
- Diff call failure degrades gracefully: tree renders without badges.

### 2.5 Data flow

```text
ContextPanel "Files" tab
  → FilesPanel: workspace/file/list (lazy, per expanded dir)
  → click file: workspace/file/read → FilePreview (encoding dispatch)
  → mount: workspace/git/diff → status badges (existing RPC)
```

## 3. Error handling

- `-32602`: invalid params, path escape, unreadable symlink target.
- `-32003`: workspace unresolved / read-only policy denial (consistent with
  worktree RPCs).
- `-32000`: internal IO failure — surfaced as an inline panel error with a
  Retry button (same pattern as `CheckpointsPanel`).
- Frontend guards every response shape (missing `entries`, unknown
  `encoding` → generic "unsupported" card).

## 4. Testing & verification

- **C unit tests** (`tests/unit/`, wired via `vibe.sh unit`): path
  containment/traversal rejection, symlink escape, text/binary sniffing,
  maxBytes clamping + UTF-8-boundary truncation, noise-list skipping.
- **E2E** (`tests/e2e/verify_app_server.sh`, append Files section):
  `workspace/file/list` root + nested; `workspace/file/read` text/image/
  unsupported shapes; traversal (`../../etc/passwd`) rejected `-32602`;
  caps gate — `hostInfo.fileBrowser === true` locally.
- **Frontend**: `web/src/desktop/__tests__/files.test.ts` (source wrappers,
  status-map building, encoding dispatch) + `cd web && npm run build`.
- **Sanitizers**: `vibe.sh sanitize` covering the new host unit
  (parsing/IO paths).

## 5. Rollout

Single phase, dependency-ordered: (1) C RPCs + unit tests → (2) frontend
data layer + panels + capability flip → (3) E2E + build verification.
File budgets per AGENTS.md: each new C unit ≤300 lines soft / 500 hard;
TSX ≤250 soft / 400 hard.