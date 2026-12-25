import { useCallback, useEffect, useRef, useState } from 'react';
import { DiffViewer } from '../components/DiffViewer';
import {
  localAgentRpc,
  type BgProcessInfo,
  type CheckpointInfo,
  type SessionMeta,
} from '../localAgent';
import type { ToastFn, WorkbenchMsg } from '../workbenchTypes';

interface GitDiffDrawerProps {
  gitBranch: string;
  onGitBranchChange: (branch: string) => void;
  onClose: () => void;
  onToast: ToastFn;
}

export function GitDiffDrawer({
  gitBranch,
  onGitBranchChange,
  onClose,
  onToast,
}: GitDiffDrawerProps) {
  const [gitStatusText, setGitStatusText] = useState('');
  const [gitDiffText, setGitDiffText] = useState('');

  useEffect(() => {
    let cancelled = false;
    void localAgentRpc<{ branch?: string; status?: string; diff?: string }>('workspace/git_diff')
      .then((res) => {
        if (cancelled) return;
        onGitBranchChange(res.branch || '');
        setGitStatusText(res.status || '');
        setGitDiffText(res.diff || '');
      })
      .catch((err) => {
        if (!cancelled) onToast('error', err instanceof Error ? err.message : String(err));
      });
    return () => {
      cancelled = true;
    };
  }, [onGitBranchChange, onToast]);

  return (
    <aside className="wb-diff-drawer">
      <div className="wb-diff-drawer-head">
        <strong>Git changes ({gitBranch || 'HEAD'})</strong>
        <button type="button" className="icon-btn" onClick={onClose}>
          ✕
        </button>
      </div>
      {gitStatusText && <pre className="terminal-output">{gitStatusText}</pre>}
      {gitDiffText ? (
        <DiffViewer diff={gitDiffText} title="Working Tree Diff" defaultOpen />
      ) : (
        <p className="muted" style={{ padding: 12 }}>No uncommitted changes in the current workspace</p>
      )}
    </aside>
  );
}

interface SessionsDrawerProps {
  running?: boolean;
  onContextStats: (stats: { context_tokens?: number; context_window?: number; context_pct?: number }) => void;
  onMessagesHydrated: (msgs: WorkbenchMsg[]) => void;
  onClose: () => void;
  onToast: ToastFn;
}

export function SessionsDrawer({ running = false, onContextStats, onMessagesHydrated, onClose, onToast }: SessionsDrawerProps) {
  const [sessions, setSessions] = useState<SessionMeta[]>([]);
  const [sessionQuery, setSessionQuery] = useState('');
  const searchTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);
  const searchSeqRef = useRef(0);
  useEffect(() => () => { if (searchTimerRef.current) clearTimeout(searchTimerRef.current); }, []);

  const loadSessions = useCallback(async () => {
    const seq = ++searchSeqRef.current;
    try {
      const res = await localAgentRpc<{ sessions?: SessionMeta[] }>('session/list');
      if (seq === searchSeqRef.current) setSessions(res.sessions || []);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }, [onToast]);

  useEffect(() => { void loadSessions(); }, [loadSessions]);

  function handleSearchSessions(q: string) {
    setSessionQuery(q);
    if (searchTimerRef.current) clearTimeout(searchTimerRef.current);
    const seq = ++searchSeqRef.current;
    searchTimerRef.current = setTimeout(() => {
      const call = q.trim()
        ? localAgentRpc<{ sessions?: SessionMeta[] }>('session/search', { query: q.trim() })
        : localAgentRpc<{ sessions?: SessionMeta[] }>('session/list');
      void call
        .then((res) => { if (seq === searchSeqRef.current) setSessions(res.sessions || []); })
        .catch((err) => onToast('error', err instanceof Error ? err.message : String(err)));
    }, 150);
  }

  async function handleExportSession(sessionId?: string) {
    try {
      const res = await localAgentRpc<{ ok?: boolean; markdown?: string }>(
        'session/export',
        sessionId ? { session_id: sessionId } : {},
      );
      const md = res.markdown || '';
      if (!md) {
        onToast('info', 'No exportable content in the current session');
        return;
      }
      if (navigator.clipboard?.writeText) {
        await navigator.clipboard.writeText(md);
        onToast('success', `Exported and copied Markdown (${md.length} characters)`);
      } else {
        onToast('success', `Generated Markdown (${md.length} characters)`);
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleResumeSession(id: string) {
    try {
      const res = await localAgentRpc<{
        id: string;
        message_count: number;
        context_tokens?: number;
        context_window?: number;
        context_pct?: number;
      }>('session/resume', { session_id: id });
      onContextStats(res);
      const hydrated: WorkbenchMsg[] = [];
      try {
        const readRes = await localAgentRpc<{
          thread?: { turns?: Array<{ role?: string; content?: unknown }> };
        }>('thread/read', { threadId: res.id, includeTurns: true });
        const turns = readRes.thread?.turns || [];
        for (let i = 0; i < turns.length; i++) {
          const t = turns[i];
          if (t.role !== 'user' && t.role !== 'assistant') continue;
          const text = typeof t.content === 'string' ? t.content : '';
          if (!text) continue;
          hydrated.push({
            key: `resumed-${res.id}-${i}`,
            role: t.role,
            content: text,
            thinking: '',
            tools: [],
          });
        }
      } catch {
        // Fallback to empty hydrated view when thread/read is unavailable.
      }
      onMessagesHydrated(hydrated);
      onToast('success', `Restored session ${res.id} (${res.message_count} messages)`);
      onClose();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleForkSession(id: string) {
    try {
      const res = await localAgentRpc<{ id: string }>('session/fork', { session_id: id });
      onToast('success', `Forked new session ${res.id}`);
      await loadSessions();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleDeleteSession(id: string) {
    try {
      await localAgentRpc('session/delete', { session_id: id });
      onToast('success', `Deleted session ${id}`);
      await loadSessions();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  return (
    <aside className="wb-diff-drawer">
      <div className="wb-diff-drawer-head">
        <strong>Session history ({sessions.length})</strong>
        <button type="button" className="icon-btn" onClick={onClose}>
          ✕
        </button>
      </div>
      <div className="wb-drawer-list">
        <div className="wb-drawer-actions" style={{ marginBottom: 8 }}>
          <input
            type="text"
            placeholder="Search session titles or messages..."
            value={sessionQuery}
            onChange={(e) => void handleSearchSessions(e.target.value)}
          />
          <button type="button" className="btn-secondary btn-sm" onClick={() => void handleExportSession()}>
             Export current
          </button>
        </div>
        {sessions.length === 0 && <p className="muted">No matching sessions in the current workspace</p>}
        {sessions.map((s) => (
          <div key={s.id} className="wb-drawer-item">
            <div className="wb-drawer-item-title">{s.title || s.id}</div>
            <div className="muted-mono">
              {s.message_count} msgs · {s.total_tokens} tok{s.git_branch ? ` · [${s.git_branch}]` : ''}
            </div>
            <div className="wb-drawer-actions">
              <button type="button" className="btn-secondary btn-sm" disabled={running} onClick={() => void handleResumeSession(s.id)}>
                 Restore
              </button>
              <button type="button" className="btn-secondary btn-sm" onClick={() => void handleForkSession(s.id)}>
                 Fork
              </button>
              <button type="button" className="btn-secondary btn-sm" onClick={() => void handleExportSession(s.id)}>
                 Export
              </button>
              <button type="button" className="btn-secondary btn-sm" onClick={() => void handleDeleteSession(s.id)}>
                 Delete
              </button>
            </div>
          </div>
        ))}
      </div>
    </aside>
  );
}

interface CheckpointsDrawerProps {
  engineReady: boolean;
  running: boolean;
  onClose: () => void;
  onToast: ToastFn;
}

export function CheckpointsDrawer({
  engineReady,
  running,
  onClose,
  onToast,
}: CheckpointsDrawerProps) {
  const [checkpoints, setCheckpoints] = useState<CheckpointInfo[]>([]);

  const loadCheckpoints = useCallback(async () => {
    try {
      const res = await localAgentRpc<{ checkpoints?: CheckpointInfo[] }>('session/checkpoints');
      setCheckpoints(res.checkpoints || []);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }, [onToast]);

  useEffect(() => {
    void loadCheckpoints();
  }, [loadCheckpoints]);

  async function handleRewindTo(targetCount: number) {
    if (!engineReady || running) return;
    try {
      const res = await localAgentRpc<{ restored?: number; summary?: string }>('session/rewind', {
        target_count: targetCount,
      });
      onToast('success', `Rolled back ${res.restored ?? 0} files: ${res.summary || ''}`);
      await loadCheckpoints();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  return (
    <aside className="wb-diff-drawer">
      <div className="wb-diff-drawer-head">
        <strong>Rewind checkpoints ({checkpoints.length})</strong>
        <button type="button" className="icon-btn" onClick={onClose}>
          ✕
        </button>
      </div>
      <div className="wb-drawer-list">
        {checkpoints.length === 0 && <p className="muted">No file checkpoints available to roll back to in this session</p>}
        {checkpoints.map((cp) => (
          <div key={cp.index} className="wb-drawer-item">
            <div className="wb-drawer-item-title">#{cp.index + 1} {cp.label}</div>
            <div className="muted-mono">{cp.file_count} file(s) · msg@{cp.history_len_before}</div>
            <div className="wb-drawer-actions">
              <button
                type="button"
                className="btn-secondary btn-sm"
                onClick={() => void handleRewindTo(cp.index)}
              >
                 Roll back here
              </button>
            </div>
          </div>
        ))}
      </div>
    </aside>
  );
}

interface ProcessesDrawerProps {
  onClose: () => void;
  onToast: ToastFn;
}

export function ProcessesDrawer({ onClose, onToast }: ProcessesDrawerProps) {
  const [processes, setProcesses] = useState<BgProcessInfo[]>([]);

  const loadProcesses = useCallback(async () => {
    try {
      const res = await localAgentRpc<{ processes?: BgProcessInfo[] }>('process/list');
      setProcesses(res.processes || []);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }, [onToast]);

  useEffect(() => {
    void loadProcesses();
  }, [loadProcesses]);

  async function handleStopProcess(procId: string) {
    try {
      await localAgentRpc('process/stop', { proc_id: procId });
      await loadProcesses();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  return (
    <aside className="wb-diff-drawer">
      <div className="wb-diff-drawer-head">
        <strong>Background processes ({processes.length})</strong>
        <div className="wb-drawer-actions">
          {processes.length > 0 && (
            <button
              type="button"
              className="btn-secondary btn-sm"
              onClick={() => void handleStopProcess('all')}
            >
               Stop all
            </button>
          )}
          <button type="button" className="icon-btn" onClick={onClose}>
            ✕
          </button>
        </div>
      </div>
      <div className="wb-drawer-list">
        {processes.length === 0 && <p className="muted">No background processes</p>}
        {processes.map((proc) => (
          <div key={proc.proc_id} className="wb-drawer-item">
            <div className="wb-drawer-item-title">{proc.command}</div>
            <div className="muted-mono">
              {proc.proc_id} · pid={proc.pid} · {proc.running ? 'running' : `exit ${proc.exit_code}`}
            </div>
            {proc.running && (
              <div className="wb-drawer-actions">
                <button
                  type="button"
                  className="btn-secondary btn-sm"
                  onClick={() => void handleStopProcess(proc.proc_id)}
                >
                   Stop
                </button>
              </div>
            )}
          </div>
        ))}
      </div>
    </aside>
  );
}
