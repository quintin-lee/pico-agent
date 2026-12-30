import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import type { RepoTarget } from './repoSource';
import { repoSource } from './repoSource';
import { buildGitStatusMap, buildVisibleTreeRows, filesSource } from './filesSource';
import type { FileEntry, FileReadResult, GitStatusLetter } from './fileTypes';
import { FilePreview } from './FilePreview';
import { useDesktopStore } from '../store/DesktopStoreProvider';

interface Props {
  target: RepoTarget;
  cwd: string;
  threadId: string;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
  onViewDiff?: (path: string) => void;
}

export function FilesPanel({ target, threadId, onToast, onViewDiff }: Props) {
  const { state } = useDesktopStore();
  const [rootEntries, setRootEntries] = useState<FileEntry[] | null>(null);
  const [children, setChildren] = useState<Record<string, FileEntry[]>>({});
  const [expanded, setExpanded] = useState<Record<string, boolean>>({});
  const [filter, setFilter] = useState('');
  const [selected, setSelected] = useState<{ path: string; result: FileReadResult } | null>(null);
  const [loading, setLoading] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [statusMap, setStatusMap] = useState<Map<string, GitStatusLetter>>(new Map());
  const [manualRefresh, setManualRefresh] = useState(0);

  const refreshTick = state.repoRefreshTick;
  const targetProjectId = target.projectId;
  const targetThreadId = target.threadId;
  const targetCwd = target.cwd;
  const stableTarget = useMemo<RepoTarget>(
    () => ({ projectId: targetProjectId, threadId: targetThreadId, cwd: targetCwd }),
    [targetProjectId, targetThreadId, targetCwd],
  );
  const workspaceGenRef = useRef(0);
  const rootReqRef = useRef(0);
  const openReqRef = useRef(0);

  const loadRoot = useCallback(async () => {
    const reqId = ++rootReqRef.current;
    const wsGen = workspaceGenRef.current;
    setLoading(true);
    setError(null);
    try {
      const res = await filesSource.listFiles(stableTarget, '');
      if (rootReqRef.current !== reqId || workspaceGenRef.current !== wsGen) return;
      setRootEntries(res.entries);
    } catch (err) {
      if (rootReqRef.current !== reqId || workspaceGenRef.current !== wsGen) return;
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      if (rootReqRef.current === reqId && workspaceGenRef.current === wsGen) {
        setLoading(false);
      }
    }
  }, [stableTarget]);

  // Git overlay: reuse the existing gitDiff RPC; degrade silently on failure.
  useEffect(() => {
    let cancelled = false;
    repoSource
      .gitDiff(stableTarget, 'working')
      .then((res) => {
        if (!cancelled) setStatusMap(buildGitStatusMap(res.status ?? ''));
      })
      .catch(() => {
        if (!cancelled) setStatusMap(new Map());
      });
    return () => {
      cancelled = true;
    };
  }, [stableTarget, refreshTick, manualRefresh]);

  useEffect(() => {
    workspaceGenRef.current += 1;
    openReqRef.current += 1;
    setChildren({});
    setExpanded({});
    setSelected(null);
    void loadRoot();
  }, [loadRoot, refreshTick, manualRefresh]);

  const handleRefresh = useCallback(() => {
    setManualRefresh((n) => n + 1);
  }, []);

  const toggleDir = useCallback(
    async (entry: FileEntry) => {
      const nextOpen = !expanded[entry.path];
      setExpanded((prev) => ({ ...prev, [entry.path]: nextOpen }));
      if (nextOpen && !children[entry.path]) {
        const wsGen = workspaceGenRef.current;
        try {
          const res = await filesSource.listFiles(stableTarget, entry.path);
          if (workspaceGenRef.current !== wsGen) return;
          setChildren((prev) => ({ ...prev, [entry.path]: res.entries }));
        } catch (err) {
          if (workspaceGenRef.current !== wsGen) return;
          setExpanded((prev) => ({ ...prev, [entry.path]: false }));
          onToast('error', err instanceof Error ? err.message : 'Failed to list directory');
        }
      }
    },
    [expanded, children, stableTarget, onToast],
  );

  const openFile = useCallback(
    async (entry: FileEntry) => {
      const reqId = ++openReqRef.current;
      const wsGen = workspaceGenRef.current;
      try {
        const result = await filesSource.readFile(stableTarget, entry.path);
        if (openReqRef.current !== reqId || workspaceGenRef.current !== wsGen) return;
        setSelected({ path: entry.path, result });
      } catch (err) {
        if (openReqRef.current !== reqId || workspaceGenRef.current !== wsGen) return;
        onToast('error', err instanceof Error ? err.message : 'Failed to read file');
      }
    },
    [stableTarget, onToast],
  );

  const rows = useMemo(
    () => buildVisibleTreeRows(rootEntries, children, expanded, filter),
    [rootEntries, children, expanded, filter],
  );

  if (selected) {
    return (
      <FilePreview
        path={selected.path}
        result={selected.result}
        gitStatus={statusMap.get(selected.path)}
        onBack={() => setSelected(null)}
        onViewDiff={onViewDiff ? () => onViewDiff(selected.path) : undefined}
      />
    );
  }

  return (
    <div className="files-panel">
      <div className="files-toolbar">
        <input
          className="files-filter"
          type="search"
          placeholder="Filter files…"
          value={filter}
          onChange={(e) => setFilter(e.target.value)}
          aria-label="Filter files"
        />
        <button type="button" className="md-toggle-btn" onClick={handleRefresh}>
          Refresh
        </button>
      </div>
      {loading && <p className="ds-muted">Loading…</p>}
      {error && (
        <div className="ds-error-box">
          <p>{error}</p>
          <button type="button" className="md-toggle-btn" onClick={() => void loadRoot()}>
            Retry
          </button>
        </div>
      )}
      <ul className="files-tree" role="tree" aria-label="Workspace files">
        {rows.map((node) => {
          const e = node.entry;
          const status = statusMap.get(e.path);
          return (
            <li key={e.path} role="treeitem" aria-expanded={node.expanded}>
              <div className="files-row" style={{ paddingLeft: `${8 + node.depth * 14}px` }}>
                {e.kind === 'dir' ? (
                  <button
                    type="button"
                    className="files-dir-btn"
                    onClick={() => void toggleDir(e)}
                  >
                    <span className="files-chevron">{node.expanded ? '▾' : '▸'}</span>
                    {e.name}
                  </button>
                ) : (
                  <button
                    type="button"
                    className="files-file-btn"
                    onClick={() => void openFile(e)}
                    title={`${e.path} (${e.size} bytes)`}
                  >
                    {e.name}
                  </button>
                )}
                {status && <span className={`files-git-badge is-${status}`}>{status}</span>}
              </div>
            </li>
          );
        })}
      </ul>
      {threadId === '' && <p className="ds-muted">No thread context.</p>}
    </div>
  );
}