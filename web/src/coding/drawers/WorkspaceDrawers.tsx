import { useCallback, useEffect, useState } from 'react';
import { DiffViewer } from '../DiffViewer';
import {
  localAgentRpc,
  type BgProcessInfo,
  type CheckpointInfo,
  type SessionMeta,
} from '../localAgent';
import type { ToastFn } from '../workbenchTypes';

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
        <strong>Git 变更 ({gitBranch || 'HEAD'})</strong>
        <button type="button" className="icon-btn" onClick={onClose}>
          ✕
        </button>
      </div>
      {gitStatusText && <pre className="terminal-output">{gitStatusText}</pre>}
      {gitDiffText ? (
        <DiffViewer diff={gitDiffText} title="Working Tree Diff" defaultOpen />
      ) : (
        <p className="muted" style={{ padding: 12 }}>当前工作区无未提交变更</p>
      )}
    </aside>
  );
}

interface SessionsDrawerProps {
  onContextStats: (stats: {
    context_tokens?: number;
    context_window?: number;
    context_pct?: number;
  }) => void;
  onClose: () => void;
  onToast: ToastFn;
}

export function SessionsDrawer({ onContextStats, onClose, onToast }: SessionsDrawerProps) {
  const [sessions, setSessions] = useState<SessionMeta[]>([]);
  const [sessionQuery, setSessionQuery] = useState('');

  const loadSessions = useCallback(async () => {
    try {
      const res = await localAgentRpc<{ sessions?: SessionMeta[] }>('session/list');
      setSessions(res.sessions || []);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }, [onToast]);

  useEffect(() => {
    void loadSessions();
  }, [loadSessions]);

  async function handleSearchSessions(q: string) {
    setSessionQuery(q);
    try {
      const res = q.trim()
        ? await localAgentRpc<{ sessions?: SessionMeta[] }>('session/search', { query: q.trim() })
        : await localAgentRpc<{ sessions?: SessionMeta[] }>('session/list');
      setSessions(res.sessions || []);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleExportSession(sessionId?: string) {
    try {
      const res = await localAgentRpc<{ ok?: boolean; markdown?: string }>(
        'session/export',
        sessionId ? { session_id: sessionId } : {},
      );
      const md = res.markdown || '';
      if (!md) {
        onToast('info', '当前会话暂无可导出的内容');
        return;
      }
      if (navigator.clipboard?.writeText) {
        await navigator.clipboard.writeText(md);
        onToast('success', `已导出并复制 Markdown（${md.length} 字符）`);
      } else {
        onToast('success', `已生成 Markdown（${md.length} 字符）`);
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
      onToast('success', `已恢复会话 ${res.id}（${res.message_count} 条消息）`);
      onClose();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleForkSession(id: string) {
    try {
      const res = await localAgentRpc<{ id: string }>('session/fork', { session_id: id });
      onToast('success', `已分叉新会话 ${res.id}`);
      await loadSessions();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleDeleteSession(id: string) {
    try {
      await localAgentRpc('session/delete', { session_id: id });
      onToast('success', `已删除会话 ${id}`);
      await loadSessions();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  return (
    <aside className="wb-diff-drawer">
      <div className="wb-diff-drawer-head">
        <strong>历史会话 ({sessions.length})</strong>
        <button type="button" className="icon-btn" onClick={onClose}>
          ✕
        </button>
      </div>
      <div className="wb-drawer-list">
        <div className="wb-drawer-actions" style={{ marginBottom: 8 }}>
          <input
            type="text"
            placeholder="搜索会话标题或消息..."
            value={sessionQuery}
            onChange={(e) => void handleSearchSessions(e.target.value)}
          />
          <button type="button" className="btn-secondary btn-sm" onClick={() => void handleExportSession()}>
            导出当前
          </button>
        </div>
        {sessions.length === 0 && <p className="muted">当前工作区暂无匹配会话</p>}
        {sessions.map((s) => (
          <div key={s.id} className="wb-drawer-item">
            <div className="wb-drawer-item-title">{s.title || s.id}</div>
            <div className="muted-mono">
              {s.message_count} msgs · {s.total_tokens} tok{s.git_branch ? ` · [${s.git_branch}]` : ''}
            </div>
            <div className="wb-drawer-actions">
              <button type="button" className="btn-secondary btn-sm" onClick={() => void handleResumeSession(s.id)}>
                恢复
              </button>
              <button type="button" className="btn-secondary btn-sm" onClick={() => void handleForkSession(s.id)}>
                分叉
              </button>
              <button type="button" className="btn-secondary btn-sm" onClick={() => void handleExportSession(s.id)}>
                导出
              </button>
              <button type="button" className="btn-secondary btn-sm" onClick={() => void handleDeleteSession(s.id)}>
                删除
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
      onToast('success', `已回滚 ${res.restored ?? 0} 个文件: ${res.summary || ''}`);
      await loadCheckpoints();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  return (
    <aside className="wb-diff-drawer">
      <div className="wb-diff-drawer-head">
        <strong>Rewind 检查点 ({checkpoints.length})</strong>
        <button type="button" className="icon-btn" onClick={onClose}>
          ✕
        </button>
      </div>
      <div className="wb-drawer-list">
        {checkpoints.length === 0 && <p className="muted">当前会话暂无可回滚的文件检查点</p>}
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
                回滚至此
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
        <strong>后台进程 ({processes.length})</strong>
        <div className="wb-drawer-actions">
          {processes.length > 0 && (
            <button
              type="button"
              className="btn-secondary btn-sm"
              onClick={() => void handleStopProcess('all')}
            >
              全部停止
            </button>
          )}
          <button type="button" className="icon-btn" onClick={onClose}>
            ✕
          </button>
        </div>
      </div>
      <div className="wb-drawer-list">
        {processes.length === 0 && <p className="muted">当前无后台进程</p>}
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
                  停止
                </button>
              </div>
            )}
          </div>
        ))}
      </div>
    </aside>
  );
}
