import { useState } from 'react';
import type { ProviderModels } from '../api/types';
import type {
  ApprovalPolicy,
  Personality,
  PlanStep,
  ReasoningEffort,
  SandboxMode,
} from './localAgent';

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
              ← 云端对话
            </button>
          )}
          <span className={`engine-dot ${props.engineReady ? 'online' : 'offline'}`} />
          <strong>本地工作台</strong>
          {props.gitBranch && <span className="wb-badge">git: {props.gitBranch}</span>}
          {props.bwrapOk !== undefined && (
            <span className="wb-badge muted">{props.bwrapOk ? 'bwrap 沙箱' : 'direct'}</span>
          )}
          {props.trustLevel && props.trustLevel !== 'unset' && (
            <span className="wb-badge muted">trust: {props.trustLevel}</span>
          )}
          {props.engineReady && (
            <span
              className={`wb-ctx-badge ${props.contextPct >= 90 ? 'danger' : props.contextPct >= 75 ? 'warn' : ''}`}
              title={`上下文占用 ~${props.contextTokens} / ${props.contextWindow} tokens`}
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
              {props.compacting ? '压缩中…' : 'Compact'}
            </button>
            {compactPopoverOpen && (
              <div className="wb-compact-popover">
                <div className="wb-compact-title">压缩上下文</div>
                <input
                  type="text"
                  value={compactFocus}
                  placeholder="可选 focus（如：保留测试与错误细节）"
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
                    取消
                  </button>
                  <button type="button" className="btn-primary btn-sm" onClick={runCompact}>
                    立即压缩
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
            会话
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={props.onOpenProcesses}>
            进程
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
            策略/MCP
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={props.onOpenDiff}>
            Git Diff
          </button>
          <button
            type="button"
            className="btn-secondary btn-sm"
            onClick={() => {
              setCompactPopoverOpen(false);
              props.onResetSession();
            }}
          >
            清空
          </button>
          <button
            type="button"
            className="btn-secondary btn-sm"
            disabled={props.connecting}
            onClick={props.onRestart}
          >
            {props.connecting ? '启动中…' : '重启引擎'}
          </button>
        </div>
      </header>

      <div className="workbench-controls">
        <div className="wb-path-group">
          <input
            type="text"
            value={props.workspaceInput}
            placeholder="本地代码仓库路径"
            onChange={(e) => props.onWorkspaceInputChange(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === 'Enter') props.onApplyWorkspace({ path: props.workspaceInput });
            }}
          />
          <button type="button" className="btn-secondary btn-sm" onClick={props.onPickDir}>
            选择目录
          </button>
          <button
            type="button"
            className="btn-secondary btn-sm"
            onClick={() => props.onApplyWorkspace({ path: props.workspaceInput })}
          >
            切换
          </button>
        </div>
        <select
          aria-label="沙箱模式"
          value={props.sandbox}
          onChange={(e) => {
            const v = e.target.value as SandboxMode;
            props.onSandboxChange(v);
            props.onApplyWorkspace({ sandbox: v });
          }}
        >
          <option value="read-only">只读沙箱</option>
          <option value="workspace-write">工作区可写</option>
          <option value="danger-full-access">完全权限</option>
        </select>
        <select
          aria-label="审批策略"
          value={props.approval}
          onChange={(e) => {
            const v = e.target.value as ApprovalPolicy;
            props.onApprovalChange(v);
            props.onApplyWorkspace({ approval: v });
          }}
        >
          <option value="untrusted">严格审批 (untrusted)</option>
          <option value="on-request">按需审批 (on-request)</option>
          <option value="on-failure">失败审批 (on-failure)</option>
          <option value="never">自动放行 (never)</option>
        </select>
        <select
          aria-label="推理强度"
          value={props.effort}
          onChange={(e) => {
            const v = e.target.value as ReasoningEffort;
            props.onEffortChange(v);
            props.onUpdateRuntimeConfig({ reasoning_effort: v });
          }}
        >
          <option value="auto">effort: auto</option>
          <option value="low">effort: low</option>
          <option value="medium">effort: medium</option>
          <option value="high">effort: high</option>
        </select>
        <select
          aria-label="风格"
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
          联网搜索
        </label>
        {modelOptions.length > 0 && (
          <select
            aria-label="模型"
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
            <strong>执行计划{props.planExplanation ? ` · ${props.planExplanation}` : ''}</strong>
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
