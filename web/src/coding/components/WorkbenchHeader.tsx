import { useState } from 'react';
import type { ProviderModels } from '../../api/types';
import type {
  ApprovalPolicy,
  Personality,
  PlanStep,
  ReasoningEffort,
  SandboxMode,
} from '../localAgent';

interface WorkbenchHeaderProps {
  onBackToCloud?: () => void;
  engineReady: boolean;
  connecting: boolean;
  running: boolean;
  compacting: boolean;
  gitBranch: string;
  bwrapOk?: boolean;
  trustLevel: string;
  contextPct: number;
  contextTokens: number;
  contextWindow: number;
  runningSubagentCount: number;
  workspaceInput: string;
  onWorkspaceInputChange: (v: string) => void;
  onApplyWorkspace: (next?: { path?: string; sandbox?: SandboxMode; approval?: ApprovalPolicy }) => void;
  onPickDir: () => void;
  sandbox: SandboxMode;
  onSandboxChange: (v: SandboxMode) => void;
  approval: ApprovalPolicy;
  onApprovalChange: (v: ApprovalPolicy) => void;
  effort: ReasoningEffort;
  onEffortChange: (v: ReasoningEffort) => void;
  personality: Personality;
  onPersonalityChange: (v: Personality) => void;
  webSearch: boolean;
  onWebSearchChange: (v: boolean) => void;
  onUpdateRuntimeConfig: (patch: {
    reasoning_effort?: ReasoningEffort;
    personality?: Personality;
    web_search?: boolean;
  }) => void;
  providers: ProviderModels[];
  provider: string;
  model: string;
  onModelChange: (provider: string, model: string) => void;
  planSteps: PlanStep[];
  planExplanation: string;
  onClearPlan: () => void;
  onUndo: () => void;
  onOpenCheckpoints: () => void;
  onCompact: (focus: string) => Promise<boolean>;
  onReview: () => void;
  onOpenSessions: () => void;
  onOpenProcesses: () => void;
  onOpenSubagents: () => void;
  onOpenPolicy: () => void;
  onOpenDiff: () => void;
  onResetSession: () => void;
  onRestart: () => void;
}

export function WorkbenchHeader(props: WorkbenchHeaderProps) {
  const [compactPopoverOpen, setCompactPopoverOpen] = useState(false);
  const [compactFocus, setCompactFocus] = useState('');

  const modelOptions: { provider: string; model: string; label: string }[] = [];
  for (const p of props.providers) {
    for (const m of p.models || []) {
      modelOptions.push({ provider: p.provider_id, model: m, label: `${p.provider_name} / ${m}` });
    }
  }

  const runCompact = () => {
    setCompactPopoverOpen(false);
    void props.onCompact(compactFocus).then((ok) => {
      if (ok) setCompactFocus('');
    });
  };

  return (
    <>
      <header className="workspace-bar">
        <div className="workspace-bar-left">
          {props.onBackToCloud && (
            <button type="button" className="btn-secondary btn-sm" onClick={props.onBackToCloud}>
               ← Cloud chat
            </button>
          )}
          <span className={`engine-dot ${props.engineReady ? 'online' : 'offline'}`} />
          <strong>Local workspace</strong>
          {props.gitBranch && <span className="wb-badge">git: {props.gitBranch}</span>}
          {props.bwrapOk !== undefined && (
            <span className="wb-badge muted">{props.bwrapOk ? 'bwrap sandbox' : 'direct'}</span>
          )}
          {props.trustLevel && props.trustLevel !== 'unset' && (
            <span className="wb-badge muted">trust: {props.trustLevel}</span>
          )}
          {props.engineReady && (
            <span
              className={`wb-ctx-badge ${props.contextPct >= 90 ? 'danger' : props.contextPct >= 75 ? 'warn' : ''}`}
              title={`Context usage ~${props.contextTokens} / ${props.contextWindow} tokens`}
            >
              ctx {props.contextPct}%
            </span>
          )}
        </div>
        <div className="workspace-bar-right">
          <button
            type="button"
            className="btn-secondary btn-sm"
            disabled={!props.engineReady || props.running}
            onClick={props.onUndo}
          >
            Undo
          </button>
          <button
            type="button"
            className="btn-secondary btn-sm"
            disabled={!props.engineReady || props.running}
            onClick={props.onOpenCheckpoints}
          >
            Rewind
          </button>
          <div className="wb-compact-wrap">
            <button
              type="button"
              className="btn-secondary btn-sm"
              disabled={!props.engineReady || props.running || props.compacting}
              onClick={() => setCompactPopoverOpen((v) => !v)}
            >
              {props.compacting ? 'Compacting…' : 'Compact'}
            </button>
            {compactPopoverOpen && (
              <div className="wb-compact-popover">
                <div className="wb-compact-title">Compact context</div>
                <input
                  type="text"
                  value={compactFocus}
                  placeholder="Optional focus (e.g. preserve test and error details)"
                  autoFocus
                  onChange={(e) => setCompactFocus(e.target.value)}
                  onKeyDown={(e) => {
                    if (e.key === 'Enter') {
                      e.preventDefault();
                      runCompact();
                    } else if (e.key === 'Escape') {
                      setCompactPopoverOpen(false);
                    }
                  }}
                />
                <div className="wb-compact-actions">
                  <button
                    type="button"
                    className="btn-secondary btn-sm"
                    onClick={() => setCompactPopoverOpen(false)}
                  >
                     Cancel
                  </button>
                  <button type="button" className="btn-primary btn-sm" onClick={runCompact}>
                     Compact now
                  </button>
                </div>
              </div>
            )}
          </div>
          <button
            type="button"
            className="btn-secondary btn-sm"
            disabled={!props.engineReady || props.running}
            onClick={props.onReview}
          >
            Review
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={props.onOpenSessions}>
             Sessions
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={props.onOpenProcesses}>
             Processes
          </button>
          <button
            type="button"
            className="btn-secondary btn-sm"
            disabled={!props.engineReady}
            onClick={props.onOpenSubagents}
          >
            Agents{props.runningSubagentCount > 0 ? ` (${props.runningSubagentCount})` : ''}
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={props.onOpenPolicy}>
             Policy/MCP
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={props.onOpenDiff}>
            Git Diff
          </button>
          <button
            type="button"
            className="btn-secondary btn-sm"
            disabled={props.running}
            onClick={() => {
              setCompactPopoverOpen(false);
              props.onResetSession();
            }}
          >
             Clear
          </button>
          <button
            type="button"
            className="btn-secondary btn-sm"
            disabled={props.connecting}
            onClick={props.onRestart}
          >
            {props.connecting ? 'Starting…' : 'Restart engine'}
          </button>
        </div>
      </header>

      <div className="workbench-controls">
        <div className="wb-path-group">
          <input
            type="text"
            value={props.workspaceInput}
            placeholder="Local code repository path"
            onChange={(e) => props.onWorkspaceInputChange(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === 'Enter') props.onApplyWorkspace({ path: props.workspaceInput });
            }}
          />
          <button type="button" className="btn-secondary btn-sm" onClick={props.onPickDir}>
             Select directory
          </button>
          <button
            type="button"
            className="btn-secondary btn-sm"
            onClick={() => props.onApplyWorkspace({ path: props.workspaceInput })}
          >
             Switch
          </button>
        </div>
        <select
          aria-label="Sandbox mode"
          value={props.sandbox}
          onChange={(e) => {
            const v = e.target.value as SandboxMode;
            props.onSandboxChange(v);
            props.onApplyWorkspace({ sandbox: v });
          }}
        >
          <option value="read-only">Read-only sandbox</option>
          <option value="workspace-write">Workspace writable</option>
          <option value="danger-full-access">Full access</option>
        </select>
        <select
          aria-label="Approval policy"
          value={props.approval}
          onChange={(e) => {
            const v = e.target.value as ApprovalPolicy;
            props.onApprovalChange(v);
            props.onApplyWorkspace({ approval: v });
          }}
        >
          <option value="untrusted">Strict approval (untrusted)</option>
          <option value="on-request">Approval on request (on-request)</option>
          <option value="on-failure">Approval on failure (on-failure)</option>
          <option value="never">Auto allow (never)</option>
        </select>
        <select
          aria-label="Reasoning effort"
          value={props.effort}
          onChange={(e) => {
            const v = e.target.value as ReasoningEffort;
            props.onEffortChange(v);
            props.onUpdateRuntimeConfig({ reasoning_effort: v });
          }}
        >
          <option value="auto">effort: auto</option>
          <option value="minimal">effort: minimal</option>
          <option value="low">effort: low</option>
          <option value="medium">effort: medium</option>
          <option value="high">effort: high</option>
          <option value="xhigh">effort: xhigh</option>
        </select>
        <select
          aria-label="style"
          value={props.personality}
          onChange={(e) => {
            const v = e.target.value as Personality;
            props.onPersonalityChange(v);
            props.onUpdateRuntimeConfig({ personality: v });
          }}
        >
          <option value="pragmatic">style: pragmatic</option>
          <option value="friendly">style: friendly</option>
          <option value="terse">style: terse</option>
        </select>
        <label className="wb-toggle">
          <input
            type="checkbox"
            checked={props.webSearch}
            onChange={(e) => {
              const v = e.target.checked;
              props.onWebSearchChange(v);
              props.onUpdateRuntimeConfig({ web_search: v });
            }}
          />
           Web search
        </label>
        {modelOptions.length > 0 && (
          <select
            aria-label="Model"
            value={`${props.provider}::${props.model}`}
            onChange={(e) => {
              const [p, m] = e.target.value.split('::');
              props.onModelChange(p || '', m || '');
            }}
          >
            {modelOptions.map((o) => (
              <option key={`${o.provider}::${o.model}`} value={`${o.provider}::${o.model}`}>
                {o.label}
              </option>
            ))}
          </select>
        )}
      </div>

      {props.planSteps.length > 0 && (
        <div className="wb-plan-bar">
          <div className="wb-plan-head">
            <strong>Execution plan{props.planExplanation ? ` · ${props.planExplanation}` : ''}</strong>
            <button type="button" className="icon-btn" onClick={props.onClearPlan}>
              ✕
            </button>
          </div>
          <ul className="wb-plan-list">
            {props.planSteps.map((st, idx) => (
              <li key={`${idx}-${st.step}`} className={`wb-plan-item ${st.status}`}>
                <span>
                  {st.status === 'completed' ? '✔' : st.status === 'in_progress' ? '▶' : '○'}
                </span>{' '}
                {st.step}
              </li>
            ))}
          </ul>
        </div>
      )}
    </>
  );
}
