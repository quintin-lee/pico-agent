import { useCallback, useEffect, useState } from 'react';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { repoSource } from './repoSource';
import type { CheckpointsResponse } from './repoTypes';

interface Props {
  threadId: string;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function CheckpointsPanel({ threadId, onToast }: Props) {
  const { state, selectThread, bumpRepoRefresh } = useDesktopStore();
  const [info, setInfo] = useState<CheckpointsResponse | null>(null);
  const [loading, setLoading] = useState(false);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);

  const load = useCallback(async () => {
    setLoading(true);
    setError(null);
    try {
      const res = await repoSource.listCheckpoints(threadId);
      setInfo(res);
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setLoading(false);
    }
  }, [threadId]);

  useEffect(() => {
    void load();
  }, [load, state.repoRefreshTick]);

  const reloadActiveThread = async () => {
    const active = state.selectedThreadKey ? state.threads[state.selectedThreadKey] : null;
    if (active && active.ref.threadId === threadId) {
      await selectThread(active);
    }
  };

  const handleUndo = async () => {
    if (!window.confirm('Undo the last file-editing turn and restore affected files?')) return;
    setBusy(true);
    try {
      const res = await repoSource.undoThread(threadId);
      onToast('success', res.summary || `Restored ${res.restored} file(s)`);
      await reloadActiveThread();
      await load();
      bumpRepoRefresh();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Undo failed');
    } finally {
      setBusy(false);
    }
  };

  const handleRewind = async (targetCount: number, label: string) => {
    if (!window.confirm(`Rewind thread and files back before "${label}"?`)) return;
    setBusy(true);
    try {
      const res = await repoSource.rewindThread(threadId, targetCount);
      onToast('success', res.summary || `Rewound (${res.restored} file(s) restored)`);
      await reloadActiveThread();
      await load();
      bumpRepoRefresh();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Rewind failed');
    } finally {
      setBusy(false);
    }
  };

  const checkpoints = info?.checkpoints ?? [];

  return (
    <div className="ds-repo-panel">
      <div className="ds-repo-toolbar">
        <strong>Checkpoints ({info?.total ?? 0})</strong>
        <div className="ds-btn-row">
          <button
            type="button"
            className="ds-btn ds-btn-xs"
            disabled={busy || checkpoints.length === 0}
            onClick={() => void handleUndo()}
          >
            Undo last
          </button>
          <button type="button" className="ds-mini-btn" onClick={() => void load()} title="Refresh">&#x21bb;</button>
        </div>
      </div>

      {error && <div className="ds-error-text">{error}</div>}
      {loading && !info && <div className="ds-muted">Loading checkpoints...</div>}

      {!loading && info && !info.workerActive && (
        <p className="ds-muted">
          No active worker session is loaded for this thread. Checkpoints are recorded for file edits made while the thread worker is active.
        </p>
      )}

      {!loading && info?.workerActive && checkpoints.length === 0 && (
        <p className="ds-muted">No file-edit checkpoints recorded yet in this worker session.</p>
      )}

      <div className="ds-wt-list">
        {checkpoints.map((cp) => (
          <div key={cp.index} className="ds-wt-card">
            <div className="ds-wt-head">
              <span className="ds-wt-name">#{cp.index + 1} {cp.label}</span>
              <span className="ds-meta-chip">{cp.file_count} file{cp.file_count === 1 ? '' : 's'}</span>
            </div>
            <div className="ds-wt-sub">
              <span className="ds-muted">msg len before: {cp.history_len_before}</span>
              <button
                type="button"
                className="ds-mini-btn"
                disabled={busy}
                onClick={() => void handleRewind(cp.index, cp.label)}
              >
                Rewind
              </button>
            </div>
          </div>
        ))}
      </div>
    </div>
  );
}
