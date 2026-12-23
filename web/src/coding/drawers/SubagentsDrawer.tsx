import { useCallback, useEffect, useRef, useState } from 'react';
import {
  localAgentRpc,
  type SubagentAutoMode,
  type SubagentDef,
  type SubagentDetailResult,
  type SubagentInfo,
  type SubagentLimits,
  type SubagentListResult,
  type SubagentRouteResult,
} from '../localAgent';
import type { SubagentEventSignal, ToastFn } from '../workbenchTypes';

interface SubagentsDrawerProps {
  eventSignal: SubagentEventSignal;
  onRunningCountChange: (count: number) => void;
  onClose: () => void;
  onToast: ToastFn;
}

export function SubagentsDrawer({
  eventSignal,
  onRunningCountChange,
  onClose,
  onToast,
}: SubagentsDrawerProps) {
  const [subagents, setSubagents] = useState<SubagentInfo[]>([]);
  const [subagentDefs, setSubagentDefs] = useState<SubagentDef[]>([]);
  const [subagentLimits, setSubagentLimits] = useState<SubagentLimits | null>(null);
  const [subagentAutoMode, setSubagentAutoMode] = useState<SubagentAutoMode>('auto');
  const [routePreview, setRoutePreview] = useState<SubagentRouteResult | null>(null);
  const [spawnRole, setSpawnRole] = useState('auto');
  const [spawnMode, setSpawnMode] = useState<'default' | 'read-only' | 'workspace-write'>('default');
  const [spawnTask, setSpawnTask] = useState('');
  const [inspectedAgent, setInspectedAgent] = useState<SubagentDetailResult | null>(null);
  const [followUpText, setFollowUpText] = useState<Record<string, string>>({});

  const inspectedAgentIdRef = useRef<string | null>(null);

  const refreshSubagents = useCallback(async () => {
    try {
      const res = await localAgentRpc<SubagentListResult>('subagent/list');
      const agents = res.agents || [];
      setSubagents(agents);
      onRunningCountChange(agents.filter((a) => a.status === 'running').length);
      setSubagentDefs(res.defs || []);
      setSubagentLimits(res.limits || null);
      const am = res.auto_mode || res.limits?.auto_mode;
      if (am) setSubagentAutoMode(am);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }, [onRunningCountChange, onToast]);

  useEffect(() => {
    void refreshSubagents();
  }, [refreshSubagents]);

  useEffect(() => {
    if (eventSignal.seq === 0) return;
    void refreshSubagents();
    const curInspect = inspectedAgentIdRef.current;
    if (curInspect && eventSignal.agentId === curInspect) {
      void localAgentRpc<SubagentDetailResult>('subagent/get', { agent_id: curInspect })
        .then((det) => setInspectedAgent(det))
        .catch(() => undefined);
    }
  }, [eventSignal, refreshSubagents]);

  async function handleChangeSubagentAutoMode(mode: SubagentAutoMode) {
    try {
      const res = await localAgentRpc<{ ok: boolean; auto_mode: SubagentAutoMode }>(
        'subagent/auto_mode',
        { mode },
      );
      setSubagentAutoMode(res.auto_mode || mode);
      setRoutePreview(null);
      await refreshSubagents();
      onToast('success', `Auto-delegation policy set to ${res.auto_mode || mode}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handlePreviewSubagentRoute() {
    const task = spawnTask.trim();
    if (!task) return;
    try {
      const res = await localAgentRpc<SubagentRouteResult>('subagent/route', { task });
      setRoutePreview(res);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleSpawnSubagent() {
    const task = spawnTask.trim();
    if (!task) return;
    try {
      await localAgentRpc('subagent/spawn', {
        task,
        role: spawnRole || 'auto',
        mode: spawnMode === 'default' ? undefined : spawnMode,
        background: true,
      });
      setSpawnTask('');
      setRoutePreview(null);
      await refreshSubagents();
      onToast('success', 'Subagent started');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleInspectSubagent(agentId: string) {
    if (inspectedAgent?.agent.agent_id === agentId) {
      inspectedAgentIdRef.current = null;
      setInspectedAgent(null);
      return;
    }
    try {
      const det = await localAgentRpc<SubagentDetailResult>('subagent/get', { agent_id: agentId });
      inspectedAgentIdRef.current = agentId;
      setInspectedAgent(det);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleSendSubagent(agentId: string) {
    const msg = (followUpText[agentId] || '').trim();
    if (!msg) return;
    try {
      await localAgentRpc('subagent/send', { agent_id: agentId, message: msg, wait: false });
      setFollowUpText((prev) => ({ ...prev, [agentId]: '' }));
      await refreshSubagents();
      onToast('info', `Message sent to ${agentId}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleCancelSubagent(agentId: string) {
    try {
      await localAgentRpc('subagent/cancel', { agent_id: agentId });
      await refreshSubagents();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleCloseSubagent(agentId: string) {
    try {
      await localAgentRpc('subagent/close', { agent_id: agentId });
      if (agentId === 'all' || inspectedAgentIdRef.current === agentId) {
        inspectedAgentIdRef.current = null;
        setInspectedAgent(null);
      }
      await refreshSubagents();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  return (
    <aside className="wb-diff-drawer">
      <div className="wb-diff-drawer-head">
        <strong>
          Subagents ({subagents.length})
          {subagentLimits
            ? ` · max ${subagentLimits.max_concurrent} / depth ${subagentLimits.max_depth}`
            : ''}
        </strong>
        <div className="wb-drawer-actions">
          {subagents.length > 0 && (
            <button
              type="button"
              className="btn-secondary btn-sm"
              onClick={() => void handleCloseSubagent('all')}
            >
               Close all
            </button>
          )}
          <button type="button" className="icon-btn" onClick={onClose}>
            ✕
          </button>
        </div>
      </div>
      <div className="wb-drawer-list">
        <div className="wb-drawer-item">
          <div className="wb-drawer-item-title">Auto-invocation policy</div>
          <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
            <select
              value={subagentAutoMode}
              onChange={(e) => void handleChangeSubagentAutoMode(e.target.value as SubagentAutoMode)}
              style={{ flex: 1 }}
            >
              <option value="off">off (manual only)</option>
              <option value="auto">auto (smart auto-delegation)</option>
              <option value="aggressive">aggressive (proactive delegation)</option>
            </select>
          </div>
          <div className="muted" style={{ marginTop: 4 }}>
            Automatically inject delegation suggestions and infer roles based on task complexity, exploration/review/parallel characteristics and custom triggers.
          </div>
        </div>

        <div className="wb-drawer-item">
          <div className="wb-drawer-item-title">Start Subagent</div>
          <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
            <select value={spawnRole} onChange={(e) => setSpawnRole(e.target.value)}>
              <option value="auto">auto (smart match)</option>
              {(subagentDefs.length > 0
                ? subagentDefs
                : [{ name: 'default' }, { name: 'explorer' }, { name: 'reviewer' }, { name: 'worker' }]
              ).map((d) => (
                <option key={d.name} value={d.name}>{d.name}</option>
              ))}
            </select>
            <select
              value={spawnMode}
              onChange={(e) => setSpawnMode(e.target.value as 'default' | 'read-only' | 'workspace-write')}
            >
              <option value="default">default mode</option>
              <option value="read-only">read-only</option>
              <option value="workspace-write">workspace-write</option>
            </select>
          </div>
          <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
            <input
              type="text"
              placeholder="Enter a subtask prompt..."
              value={spawnTask}
              onChange={(e) => {
                setSpawnTask(e.target.value);
                if (routePreview) setRoutePreview(null);
              }}
              onKeyDown={(e) => {
                if (e.key === 'Enter') void handleSpawnSubagent();
              }}
              style={{ flex: 1 }}
            />
            <button
              type="button"
              className="btn-secondary btn-sm"
              disabled={!spawnTask.trim()}
              onClick={() => void handlePreviewSubagentRoute()}
            >
               Routing preview
            </button>
            <button type="button" className="btn-secondary btn-sm" onClick={() => void handleSpawnSubagent()}>
              Spawn
            </button>
          </div>
          {routePreview && (
            <div className="muted-mono" style={{ marginTop: 6, fontSize: 12 }}>
              <div>
                {routePreview.should_delegate ? 'Suggest delegation' : 'Execute directly'} · {routePreview.strategy} · role={routePreview.recommended_role}
                {routePreview.secondary_role ? ` + ${routePreview.secondary_role}` : ''} · {routePreview.confidence}%
              </div>
              {routePreview.matched_signals && <div>signals: {routePreview.matched_signals}</div>}
              <div>{routePreview.reason}</div>
            </div>
          )}
        </div>

        {subagents.length === 0 && <p className="muted">No active or historical Subagents</p>}
        {subagents.map((sa) => (
          <div key={sa.agent_id} className="wb-drawer-item">
            <div className="wb-drawer-item-title">
              {sa.agent_id} · {sa.role}{sa.auto_routed_role ? ' [auto]' : ''} ({sa.status})
            </div>
            <div className="muted-mono">
              {sa.mode} · {sa.turns_completed}T/{sa.iterations}I/{sa.tool_calls} tools/{sa.total_tokens} tok
              {sa.current_tool ? ` · -> ${sa.current_tool}` : ''}
            </div>
            <div className="muted" style={{ marginTop: 4 }}>{sa.task_preview}</div>
            {sa.error && (
              <div style={{ color: 'var(--danger, #e5484d)', fontSize: 12, marginTop: 4 }}>{sa.error}</div>
            )}
            <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
              <button
                type="button"
                className="btn-secondary btn-sm"
                onClick={() => void handleInspectSubagent(sa.agent_id)}
              >
                {inspectedAgent?.agent.agent_id === sa.agent_id ? 'Collapse' : 'Details'}
              </button>
              {sa.status === 'running' && (
                <button
                  type="button"
                  className="btn-secondary btn-sm"
                  onClick={() => void handleCancelSubagent(sa.agent_id)}
                >
                   Cancel
                </button>
              )}
              <button
                type="button"
                className="btn-secondary btn-sm"
                onClick={() => void handleCloseSubagent(sa.agent_id)}
              >
                 Close
              </button>
            </div>
            <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
              <input
                type="text"
                placeholder={sa.status === 'running' ? 'Mid-turn steer instruction...' : 'Follow-up / next-turn instruction...'}
                value={followUpText[sa.agent_id] || ''}
                onChange={(e) => setFollowUpText((prev) => ({ ...prev, [sa.agent_id]: e.target.value }))}
                onKeyDown={(e) => {
                  if (e.key === 'Enter') void handleSendSubagent(sa.agent_id);
                }}
                style={{ flex: 1 }}
              />
              <button
                type="button"
                className="btn-secondary btn-sm"
                onClick={() => void handleSendSubagent(sa.agent_id)}
              >
                 Send
              </button>
            </div>
            {inspectedAgent?.agent.agent_id === sa.agent_id && (
              <div style={{ marginTop: 8 }}>
                {inspectedAgent.summary && (
                  <pre className="wb-diff-pre" style={{ maxHeight: 160, overflow: 'auto' }}>
                    {inspectedAgent.summary}
                  </pre>
                )}
                {inspectedAgent.log && (
                  <pre className="wb-diff-pre" style={{ maxHeight: 140, overflow: 'auto', marginTop: 6 }}>
                    {inspectedAgent.log}
                  </pre>
                )}
              </div>
            )}
          </div>
        ))}

        <div className="wb-drawer-item">
          <div className="wb-drawer-item-title">Available role definitions ({subagentDefs.length})</div>
          {subagentDefs.map((d) => (
            <div key={d.name} style={{ marginTop: 6 }}>
              <div className="muted-mono">
                {d.name} [{d.source}, {d.mode}, max {d.max_turns}, {d.auto_invoke === false ? 'manual only' : 'auto'}]
              </div>
              <div className="muted">{d.description}</div>
              {d.when_to_use && <div className="muted" style={{ fontSize: 12 }}>Use when: {d.when_to_use}</div>}
              {d.triggers && d.source !== 'builtin' && (
                <div className="muted-mono" style={{ fontSize: 11 }}>triggers: {d.triggers}</div>
              )}
            </div>
          ))}
        </div>
      </div>
    </aside>
  );
}
