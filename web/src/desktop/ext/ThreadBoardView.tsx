import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import type { SubagentInfo } from '../../coding/localAgentTypes';
import { listenLocalAgentEvents, localAgentRpc } from '../../coding/localAgent';
import { LOCAL_CONNECTION_ID, threadKey } from '../model/normalize';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import {
  buildBoard, buildSubagentBoard, boardSummary, filterBoardRows,
  RUNTIME_LABEL, type BoardFilter, type SubagentBoardEntry,
} from './threadBoard';

interface Props {
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

const FILTERS: { id: BoardFilter; label: string }[] = [
  { id: 'active', label: 'Running' },
  { id: 'attention', label: 'Needs attention' },
  { id: 'all', label: 'All active' },
];

/** Poll cadence fallback while subagents run but no events arrived (ms). */
const SUBAGENT_POLL_MS = 3_000;
/** Debounce window for event-driven refreshes (ms). */
const SUBAGENT_REFRESH_DEBOUNCE_MS = 250;

export function ThreadBoardView({ onToast }: Props) {
  const { state, localSource, selectThread } = useDesktopStore();
  const [filter, setFilter] = useState<BoardFilter>('active');
  const [subagents, setSubagents] = useState<SubagentBoardEntry[]>([]);

  /* Threads/runtime are already patched into the store by the host event
   * pipeline (thread/started, thread/updated, turn/*), so the board is a
   * pure derivation of store state — no extra subscription needed. */
  const board = useMemo(
    () => buildBoard(state.threads, state.projects),
    [state.threads, state.projects],
  );
  const visible = useMemo(() => filterBoardRows(board, filter), [board, filter]);
  const summary = useMemo(() => boardSummary(board, subagents), [board, subagents]);

  const refreshSubagents = useCallback(async (quiet = true) => {
    try {
      const res = await localAgentRpc<{ agents?: SubagentInfo[] }>('subagent/list');
      setSubagents(buildSubagentBoard(res.agents || []));
    } catch (e) {
      setSubagents([]);
      if (!quiet) {
        onToast('error', e instanceof Error ? e.message : 'Subagent list failed');
      }
    }
  }, [onToast]);

  useEffect(() => {
    void refreshSubagents();
  }, [refreshSubagents]);

  /* Safety net: if subagents are in flight but no `subagent/event` arrived
   * recently (dropped events, engine not emitting), keep a slow poll going. */
  useEffect(() => {
    if (!subagents.some((s) => s.running)) return;
    const timer = window.setInterval(() => void refreshSubagents(), SUBAGENT_POLL_MS);
    return () => window.clearInterval(timer);
  }, [subagents, refreshSubagents]);

  /* Primary freshness path: the app-server pushes `subagent/event` through the
   * local-agent channel on every spawn/status change; debounce-burst those
   * into a single list refresh. The timer below is only a safety net for
   * dropped events (same 3s cadence, but it stops when nothing is running). */
  const refreshTimerRef = useRef<number | undefined>(undefined);
  useEffect(() => {
    let unsub: (() => void) | undefined;
    let disposed = false;
    void listenLocalAgentEvents((ev) => {
      if (ev.method !== 'subagent/event') return;
      if (refreshTimerRef.current !== undefined) {
        window.clearTimeout(refreshTimerRef.current);
      }
      refreshTimerRef.current = window.setTimeout(() => {
        refreshTimerRef.current = undefined;
        void refreshSubagents();
      }, SUBAGENT_REFRESH_DEBOUNCE_MS);
    }).then((fn) => {
      if (disposed) fn();
      else unsub = fn;
    });
    return () => {
      disposed = true;
      unsub?.();
      if (refreshTimerRef.current !== undefined) {
        window.clearTimeout(refreshTimerRef.current);
        refreshTimerRef.current = undefined;
      }
    };
  }, [refreshSubagents]);

  const openThread = (threadId: string) => {
    const key = threadKey({ connectionId: LOCAL_CONNECTION_ID, threadId });
    const known = state.threads[key];
    if (known) void selectThread(known);
  };

  const cancelTurn = async (threadId: string) => {
    try {
      await localSource.cancelTurn(threadId);
      onToast('info', 'Turn cancelled');
    } catch (e) {
      onToast('error', e instanceof Error ? e.message : 'Cancel failed');
    }
  };

  const cancelSubagent = async (agentId: string) => {
    try {
      await localAgentRpc('subagent/cancel', { agent_id: agentId });
      await refreshSubagents();
    } catch (e) {
      onToast('error', e instanceof Error ? e.message : 'Cancel failed');
    }
  };

  return (
    <main className="ds-main ds-ext-page">
      <header className="ds-ext-head">
        <div>
          <h2>Parallel board</h2>
          <p className="ds-muted">
            Concurrent threads and subagents across the workspace.
            <span className="ds-badge">{summary.activeThreads} running</span>
            <span className="ds-badge">{summary.waitingThreads} waiting</span>
            {summary.errorThreads > 0 && <span className="ds-badge">{summary.errorThreads} error</span>}
            <span className="ds-badge">{summary.runningSubagents} subagents</span>
          </p>
        </div>
        <div className="ds-ext-head-actions">
          <button
            type="button"
            className="ds-btn"
            onClick={() => void refreshSubagents(false)}
          >
            Refresh
          </button>
        </div>
      </header>

      <div className="ds-badge-row">
        {FILTERS.map((f) => (
          <button
            key={f.id}
            type="button"
            className={`ds-mini-btn ${filter === f.id ? 'is-active' : ''}`}
            onClick={() => setFilter(f.id)}
          >
            {f.label}
          </button>
        ))}
      </div>

      <section className="ds-list-stack">
        <h3>Threads ({visible.length})</h3>
        {visible.length === 0 && <p className="ds-muted ds-small">No threads in this view.</p>}
        {visible.map(({ thread, projectName, projectPath, needsAttention }) => (
          <div key={threadKey(thread.ref)} className="ds-mem-item">
            <div className="ds-badge-row">
              <strong>{thread.title}</strong>
              <span className={`ds-badge ${needsAttention ? 'ds-error-text' : ''}`}>
                {RUNTIME_LABEL[thread.runtime]}
              </span>
              <span className="ds-badge">{projectName}</span>
              {thread.worktreePath && <span className="ds-badge">[wt]</span>}
            </div>
            {projectPath && <div className="ds-muted ds-small">{projectPath}</div>}
            <div className="ds-card-actions">
              <button type="button" className="ds-mini-btn" onClick={() => openThread(thread.ref.threadId)}>
                Open
              </button>
              {(thread.runtime === 'running' || needsAttention) && (
                <button type="button" className="ds-mini-btn" onClick={() => void cancelTurn(thread.ref.threadId)}>
                  Cancel
                </button>
              )}
            </div>
          </div>
        ))}
      </section>

      <section className="ds-list-stack">
        <h3>Subagents ({subagents.length})</h3>
        {subagents.length === 0 && (
          <p className="ds-muted ds-small">
            No subagents reported by the local coding engine.
          </p>
        )}
        {subagents.map(({ agent, running }) => (
          <div key={agent.agent_id} className="ds-mem-item">
            <div className="ds-badge-row">
              <strong>{agent.agent_id}</strong>
              <span className={`ds-badge ${agent.status === 'failed' ? 'ds-error-text' : ''}`}>
                {agent.status}
              </span>
              <span className="ds-badge">{agent.role}</span>
              {agent.depth > 0 && <span className="ds-badge">depth {agent.depth}</span>}
              <span className="ds-muted ds-small">
                {agent.turns_completed}/{agent.max_turns} turns · {agent.total_tokens} tokens
              </span>
            </div>
            {agent.current_tool && (
              <div className="ds-muted ds-small">tool: {agent.current_tool}</div>
            )}
            {agent.task_preview && <div className="ds-mem-content">{agent.task_preview}</div>}
            {agent.error && <div className="ds-error-text ds-small">{agent.error}</div>}
            <div className="ds-card-actions">
              {running && (
                <button type="button" className="ds-mini-btn" onClick={() => void cancelSubagent(agent.agent_id)}>
                  Cancel
                </button>
              )}
            </div>
          </div>
        ))}
      </section>
    </main>
  );
}