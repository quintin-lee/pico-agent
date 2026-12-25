import { useCallback, useEffect, useState } from 'react';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { repoSource } from './repoSource';
import type { WorktreeInfo } from './repoTypes';

interface Props {
  threadId: string;
  projectId: string;
  cwd: string;
  isWorktree: boolean;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function WorktreesPanel({ threadId, projectId, cwd, isWorktree, onToast }: Props) {
  const { state, dispatch, selectThread, createThreadInProject, refreshLocal, bumpRepoRefresh } = useDesktopStore();
  const [items, setItems] = useState<WorktreeInfo[]>([]);
  const [loading, setLoading] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [wtName, setWtName] = useState('');
  const [baseRef, setBaseRef] = useState('');
  const [carryChanges, setCarryChanges] = useState(true);
  const [dryRun, setDryRun] = useState(true);
  const [squash, setSquash] = useState(false);
  const [deleteAfter, setDeleteAfter] = useState(false);

  const load = useCallback(async () => {
    setLoading(true);
    setError(null);
    try {
      const list = await repoSource.listWorktrees({ projectId });
      setItems(list);
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setLoading(false);
    }
  }, [projectId]);

  useEffect(() => {
    void load();
  }, [load, state.repoRefreshTick]);

  const handleCreate = async () => {
    try {
      const wt = await repoSource.createWorktree({ projectId }, wtName.trim() || undefined, baseRef.trim() || undefined);
      setWtName('');
      setBaseRef('');
      onToast('success', `Created worktree ${wt.name}`);
      await load();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Create worktree failed');
    }
  };

  const handleHandoffToWt = async () => {
    try {
      const res = await repoSource.handoff({
        threadId,
        mode: 'to-worktree',
        name: wtName.trim() || undefined,
        baseRef: baseRef.trim() || undefined,
        carryChanges,
      });
      setWtName('');
      onToast('success', `Handed off to worktree${res.carriedChanges ? ' (changes carried)' : ''}`);
      if (res.thread) {
        dispatch({ type: 'threads/upsert', thread: res.thread });
        await selectThread(res.thread);
      }
      await load();
      bumpRepoRefresh();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Handoff failed');
    }
  };

  const handleApplyToMain = async () => {
    try {
      await repoSource.handoff({ threadId, mode: 'apply-to-main', dryRun });
      onToast('success', dryRun ? 'Dry-run apply succeeded' : 'Applied worktree changes to main repo');
      bumpRepoRefresh();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Apply failed');
    }
  };

  const handleMergeToMain = async () => {
    try {
      await repoSource.handoff({ threadId, mode: 'merge-to-main', squash, deleteAfter });
      onToast('success', 'Merged worktree branch into main repo');
      await refreshLocal();
      await load();
      bumpRepoRefresh();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Merge failed');
    }
  };

  const handleRemove = async (wt: WorktreeInfo) => {
    const force = wt.isDirty;
    if (force && !window.confirm(`Worktree "${wt.name}" has uncommitted changes. Force remove?`)) return;
    try {
      await repoSource.removeWorktree({ projectId }, wt.name, { force, deleteBranch: true });
      onToast('info', `Removed worktree ${wt.name}`);
      await load();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Remove failed');
    }
  };

  const handleClean = async () => {
    try {
      const res = await repoSource.cleanWorktrees(projectId, false);
      onToast('info', `Cleaned ${res.removed} clean managed worktree(s)`);
      await load();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Clean failed');
    }
  };

  return (
    <div className="ds-repo-panel">
      <div className="ds-repo-section">
        <div className="ds-card-title">Thread Handoff</div>
        {!isWorktree ? (
          <div className="ds-form-stack">
            <input
              className="ds-input"
              value={wtName}
              onChange={(e) => setWtName(e.target.value)}
              placeholder="Worktree name (optional)"
            />
            <input
              className="ds-input"
              value={baseRef}
              onChange={(e) => setBaseRef(e.target.value)}
              placeholder="Base ref (default HEAD)"
            />
            <label className="ds-check-row">
              <input type="checkbox" checked={carryChanges} onChange={(e) => setCarryChanges(e.target.checked)} />
              <span>Carry uncommitted changes</span>
            </label>
            <div className="ds-btn-row">
              <button type="button" className="ds-btn ds-btn-primary ds-flex-1" onClick={() => void handleHandoffToWt()}>
                Handoff to Worktree
              </button>
              <button type="button" className="ds-btn" onClick={() => void handleCreate()}>
                Create Only
              </button>
            </div>
          </div>
        ) : (
          <div className="ds-form-stack">
            <div className="ds-muted">Active thread is inside a linked worktree.</div>
            <label className="ds-check-row">
              <input type="checkbox" checked={dryRun} onChange={(e) => setDryRun(e.target.checked)} />
              <span>Dry-run apply check</span>
            </label>
            <button type="button" className="ds-btn" onClick={() => void handleApplyToMain()}>
              {dryRun ? 'Check Apply to Main' : 'Apply Changes to Main'}
            </button>
            <label className="ds-check-row">
              <input type="checkbox" checked={squash} onChange={(e) => setSquash(e.target.checked)} />
              <span>Squash merge</span>
            </label>
            <label className="ds-check-row">
              <input type="checkbox" checked={deleteAfter} onChange={(e) => setDeleteAfter(e.target.checked)} />
              <span>Delete worktree after merge</span>
            </label>
            <button type="button" className="ds-btn ds-btn-primary" onClick={() => void handleMergeToMain()}>
              Merge to Main
            </button>
          </div>
        )}
      </div>

      <div className="ds-repo-toolbar">
        <strong>Worktrees ({items.length})</strong>
        <div className="ds-btn-row">
          <button type="button" className="ds-mini-btn" onClick={() => void handleClean()} title="Prune clean managed worktrees">Clean</button>
          <button type="button" className="ds-mini-btn" onClick={() => void load()} title="Refresh">&#x21bb;</button>
        </div>
      </div>

      {error && <div className="ds-error-text">{error}</div>}
      {loading && items.length === 0 && <div className="ds-muted">Loading worktrees...</div>}

      <div className="ds-wt-list">
        {items.map((wt) => {
          const active = wt.path === cwd;
          return (
            <div key={wt.path} className={`ds-wt-card ${active ? 'is-active' : ''}`}>
              <div className="ds-wt-head">
                <span className="ds-wt-name">{wt.name || (wt.isMain ? 'main' : wt.branch)}</span>
                {wt.isMain && <span className="ds-meta-chip">main</span>}
                {wt.isManaged && <span className="ds-meta-chip">managed</span>}
                {active && <span className="ds-meta-chip ds-chip-accent">active</span>}
              </div>
              <div className="ds-wt-sub">
                <span>{wt.branch || (wt.isDetached ? wt.headCommit.slice(0, 8) : 'HEAD')}</span>
                {wt.isDirty && <span className="ds-warn-chip">{wt.dirtyCount} dirty</span>}
                {(wt.aheadCount > 0 || wt.behindCount > 0) && (
                  <span className="ds-muted">↑{wt.aheadCount} ↓{wt.behindCount}</span>
                )}
              </div>
              <div className="ds-btn-row">
                <button
                  type="button"
                  className="ds-mini-btn"
                  onClick={() => void createThreadInProject(projectId, { cwd: wt.path })}
                >
                  New thread
                </button>
                <button
                  type="button"
                  className="ds-mini-btn"
                  onClick={() => void repoSource.openInEditor(wt.path, state.prefs.preferredEditor).catch(() => undefined)}
                >
                  Open
                </button>
                {!wt.isMain && (
                  <button type="button" className="ds-mini-btn ds-text-danger" onClick={() => void handleRemove(wt)}>
                    Remove
                  </button>
                )}
              </div>
            </div>
          );
        })}
      </div>
    </div>
  );
}
