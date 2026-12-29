import { useCallback, useEffect, useMemo, useState } from 'react';
import type { RepoTarget } from './repoSource';
import { repoSource } from './repoSource';
import { buildGitStatusMap, filesSource } from './filesSource';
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

interface TreeNode {
  entry: FileEntry;
  depth: number;
  expanded?: boolean;
  children?: FileEntry[];
}

function sortKey(e: FileEntry): [number, string] {
  return [e.kind === 'dir' ? 0 : 1, e.name.toLowerCase()];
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

  const refreshTick = state.repoRefreshTick;

  const loadRoot = useCallback(async () => {
    setLoading(true);
    setError(null);
    try {
      const res = await filesSource.listFiles(target, '');
      setRootEntries(res.entries);
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setLoading(false);
    }
  }, [target]);

  // Git overlay: reuse the existing gitDiff RPC; degrade silently on failure.
  useEffect(() => {
    let cancelled = false;
    repoSource
      .gitDiff(target, 'working')
      .then((res) => {
        if (!cancelled) setStatusMap(buildGitStatusMap(res.status ?? ''));
      })
      .catch(() => {
        if (!cancelled) setStatusMap(new Map());
      });
    return () => {
      cancelled = true;
    };
  }, [target, refreshTick]);

  useEffect(() => {
    void loadRoot();
    setChildren({});
    setExpanded({});
    setSelected(null);
  }, [loadRoot, refreshTick]);

  const toggleDir = useCallback(
    async (entry: FileEntry) => {
      const nextOpen = !expanded[entry.path];
      setExpanded((prev) => ({ ...prev, [entry.path]: nextOpen }));
      if (nextOpen && !children[entry.path]) {
        try {
          const res = await filesSource.listFiles(target, entry.path);
          setChildren((prev) => ({ ...prev, [entry.path]: res.entries }));
        } catch (err) {
          onToast('error', err instanceof Error ? err.message : 'Failed to list directory');
        }
      }
    },
    [expanded, children, target, onToast],
  );

  const openFile = useCallback(
    async (entry: FileEntry) => {
      try {
        const result = await filesSource.readFile(target, entry.path);
        setSelected({ path: entry.path, result });
      } catch (err) {
        onToast('error', err instanceof Error ? err.message : 'Failed to read file');
      }
    },
    [target, onToast],
  );

  const rows = useMemo(() => {
    if (!rootEntries) return [];
    const out: TreeNode[] = [];
    const walk = (entries: FileEntry[], depth: number, prefix: string) => {
      const sorted = [...entries].sort((a, b) => {
        const [ak, an] = sortKey(a);
        const [bk, bn] = sortKey(b);
        return ak !== bk ? ak - bk : an.localeCompare(bn);
      });
      for (const e of sorted) {
        if (prefix && !e.path.toLowerCase().includes(filter.toLowerCase()) &&
            !e.name.toLowerCase().includes(filter.toLowerCase())) {
          // Keep ancestors visible when a descendant matches.
          const childMatches = (children[e.path] ?? []).some((c) =>
            c.path.toLowerCase().includes(filter.toLowerCase()));
          if (!childMatches) continue;
        }
        const node: TreeNode = { entry: e, depth };
        if (e.kind === 'dir') {
          node.expanded = Boolean(expanded[e.path]);
          node.children = node.expanded ? (children[e.path] ?? []) : undefined;
        }
        out.push(node);
        if (node.expanded && children[e.path]) {
          walk(children[e.path]!, depth + 1, e.path);
        }
      }
    };
    walk(rootEntries, 0, '');
    return out;
  }, [rootEntries, children, expanded, filter]);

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
        <button type="button" className="md-toggle-btn" onClick={() => void loadRoot()}>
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