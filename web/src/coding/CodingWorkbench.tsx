import { useCallback, useEffect, useRef, useState } from 'react';
import type { ProviderModels } from '../api/types';
import { Markdown } from '../chat/Markdown';
import {
  ApprovalCard,
  type ApprovalDecision,
  type ApprovalRequestData,
} from './ApprovalCard';
import { DiffViewer } from './DiffViewer';
import {
  listenLocalAgentEvents,
  localAgentRpc,
  localAgentStart,
  localAgentStop,
  pickWorkspaceDir,
  respondLocalApproval,
  respondLocalUserInput,
  steerLocalTurn,
  type ApprovalPolicy,
  type BgProcessInfo,
  type CheckpointInfo,
  type CompactResult,
  type ConfigReadResult,
  type DoctorReport,
  type ExecPolicyCheckResult,
  type ExecPolicyRule,
  type FeatureFlags,
  type McpResourceInfo,
  type McpServerInfo,
  type Personality,
  type PlanStep,
  type PromptMeta,
  type ReasoningEffort,
  type SandboxMode,
  type SessionMeta,
  type SkillMeta,
  type SubagentAutoMode,
  type SubagentDef,
  type SubagentDetailResult,
  type SubagentInfo,
  type SubagentLimits,
  type SubagentListResult,
  type SubagentRouteResult,
  type UserInputRequestData,
} from './localAgent';

interface CodingToolItem {
  id: string;
  name: string;
  arguments: string;
  output: string;
  diff?: string;
  diffPath?: string;
  result?: string;
  status: 'running' | 'done';
}

interface WorkbenchMsg {
  key: string;
  role: 'user' | 'assistant' | 'compact';
  content: string;
  thinking: string;
  tools: CodingToolItem[];
  streaming?: boolean;
  compactMeta?: {
    trigger: string;
    strategy: string;
    messagesCompacted: number;
    tokensBefore: number;
    tokensAfter: number;
  };
}

type SideDrawer = 'none' | 'diff' | 'sessions' | 'processes' | 'checkpoints' | 'policy' | 'subagents';

interface Props {
  onBackToCloud?: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

let seq = 1;
const nextKey = (p: string) => `${p}-${seq++}`;

const TOOL_SUMMARY_KEYS = ['path', 'file_path', 'command', 'pattern', 'query', 'task', 'url', 'role'];

function summarizeToolArgs(raw: string): string {
  const trimmed = (raw || '').trim();
  if (!trimmed || trimmed === '{}') return '';
  try {
    const obj = JSON.parse(trimmed) as Record<string, unknown>;
    if (!obj || typeof obj !== 'object') return '';
    for (const k of TOOL_SUMMARY_KEYS) {
      const v = obj[k];
      if (typeof v === 'string' && v.trim()) {
        const line = v.trim().replace(/\s+/g, ' ');
        return line.length > 64 ? `${line.slice(0, 61)}…` : line;
      }
    }
  } catch {
    return '';
  }
  return '';
}

function isToolError(t: CodingToolItem): boolean {
  if (!t.result) return false;
  try {
    const obj = JSON.parse(t.result) as Record<string, unknown>;
    if (!obj || typeof obj !== 'object') return false;
    if (obj.ok === false || obj.is_error === true) return true;
    if (obj.error !== undefined && obj.error !== null && obj.error !== '') return true;
    if (typeof obj.exit_code === 'number' && obj.exit_code !== 0) return true;
  } catch {
    return false;
  }
  return false;
}

function parsePlanPayload(raw: unknown): { explanation: string; steps: PlanStep[] } {
  let obj: Record<string, unknown> | null = null;
  if (typeof raw === 'string') {
    try {
      const parsed = JSON.parse(raw);
      if (parsed && typeof parsed === 'object') obj = parsed as Record<string, unknown>;
    } catch {
      return { explanation: '', steps: [] };
    }
  } else if (raw && typeof raw === 'object') {
    obj = raw as Record<string, unknown>;
  }
  if (!obj) return { explanation: '', steps: [] };
  const explanation = typeof obj.explanation === 'string' ? obj.explanation : '';
  const list = Array.isArray(obj.plan) ? obj.plan : [];
  const steps: PlanStep[] = [];
  for (const it of list) {
    if (it && typeof it === 'object') {
      const r = it as Record<string, unknown>;
      const step = typeof r.step === 'string' ? r.step : '';
      const status =
        r.status === 'completed' || r.status === 'in_progress' || r.status === 'pending'
          ? r.status
          : 'pending';
      if (step) steps.push({ step, status });
    }
  }
  return { explanation, steps };
}

export function CodingWorkbench({ onBackToCloud, onToast }: Props) {
  const [workspaceInput, setWorkspaceInput] = useState('.');
  const [workspaceRoot, setWorkspaceRoot] = useState('');
  const [gitBranch, setGitBranch] = useState('');
  const [trustLevel, setTrustLevel] = useState('');
  const [sandbox, setSandbox] = useState<SandboxMode>('workspace-write');
  const [approval, setApproval] = useState<ApprovalPolicy>('on-request');
  const [effort, setEffort] = useState<ReasoningEffort>('auto');
  const [personality, setPersonality] = useState<Personality>('pragmatic');
  const [webSearch, setWebSearch] = useState(false);
  const [bwrapOk, setBwrapOk] = useState<boolean | undefined>(undefined);
  const [providers, setProviders] = useState<ProviderModels[]>([]);
  const [provider, setProvider] = useState('');
  const [model, setModel] = useState('');

  const [engineReady, setEngineReady] = useState(false);
  const [connecting, setConnecting] = useState(false);
  const [error, setError] = useState('');
  const [retryNotice, setRetryNotice] = useState('');
  const [lastFailedPrompt, setLastFailedPrompt] = useState('');
  const [showScrollBottom, setShowScrollBottom] = useState(false);

  const [messages, setMessages] = useState<WorkbenchMsg[]>([]);
  const [planSteps, setPlanSteps] = useState<PlanStep[]>([]);
  const [planExplanation, setPlanExplanation] = useState('');
  const [pendingApproval, setPendingApproval] = useState<ApprovalRequestData | null>(null);
  const [approvalBusy, setApprovalBusy] = useState(false);
  const [pendingInput, setPendingInput] = useState<UserInputRequestData | null>(null);
  const [inputAnswers, setInputAnswers] = useState<Record<string, string>>({});
  const [inputBusy, setInputBusy] = useState(false);
  const [atFiles, setAtFiles] = useState<string[]>([]);
  const [mcpResources, setMcpResources] = useState<McpResourceInfo[]>([]);
  const [input, setInput] = useState('');
  const [running, setRunning] = useState(false);

  const [drawer, setDrawer] = useState<SideDrawer>('none');
  const [gitStatusText, setGitStatusText] = useState('');
  const [gitDiffText, setGitDiffText] = useState('');
  const [sessions, setSessions] = useState<SessionMeta[]>([]);
  const [sessionQuery, setSessionQuery] = useState('');
  const [doctorReport, setDoctorReport] = useState<DoctorReport | null>(null);
  const [verbosity, setVerbosity] = useState('default');
  const [sandboxNet, setSandboxNet] = useState(false);
  const [processes, setProcesses] = useState<BgProcessInfo[]>([]);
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
  const [checkpoints, setCheckpoints] = useState<CheckpointInfo[]>([]);
  const [mcpServers, setMcpServers] = useState<McpServerInfo[]>([]);
  const [features, setFeatures] = useState<FeatureFlags | null>(null);
  const [policyRules, setPolicyRules] = useState<ExecPolicyRule[]>([]);
  const [newRulePrefix, setNewRulePrefix] = useState('');
  const [newRuleAction, setNewRuleAction] = useState<'allow' | 'prompt' | 'forbid'>('allow');
  const [checkCmd, setCheckCmd] = useState('');
  const [checkResult, setCheckResult] = useState<ExecPolicyCheckResult | null>(null);

  const [quickOpen, setQuickOpen] = useState(false);
  const [prompts, setPrompts] = useState<PromptMeta[]>([]);
  const [skills, setSkills] = useState<SkillMeta[]>([]);
  const [contextPct, setContextPct] = useState(0);
  const [contextTokens, setContextTokens] = useState(0);
  const [contextWindow, setContextWindow] = useState(128000);
  const [compacting, setCompacting] = useState(false);
  const [compactPopoverOpen, setCompactPopoverOpen] = useState(false);
  const [compactFocus, setCompactFocus] = useState('');

  const activeAsstKeyRef = useRef<string | null>(null);
  const inspectedAgentIdRef = useRef<string | null>(null);
  const scrollRef = useRef<HTMLDivElement>(null);
  const stickToBottomRef = useRef(true);

  const scrollToEnd = useCallback((force = false) => {
    const el = scrollRef.current;
    if (!el) return;
    if (force || stickToBottomRef.current) {
      el.scrollTop = el.scrollHeight;
      if (force) {
        stickToBottomRef.current = true;
        setShowScrollBottom(false);
      }
    }
  }, []);

  const handleTimelineScroll = useCallback(() => {
    const el = scrollRef.current;
    if (!el) return;
    const distance = el.scrollHeight - el.scrollTop - el.clientHeight;
    const atBottom = distance < 48;
    stickToBottomRef.current = atBottom;
    setShowScrollBottom(!atBottom);
  }, []);

  useEffect(() => {
    scrollToEnd(false);
  }, [messages, pendingApproval, scrollToEnd]);

  const startEngine = useCallback(
    async (opts?: { cwd?: string; sandbox?: SandboxMode; approval?: ApprovalPolicy }) => {
      setConnecting(true);
      setError('');
      try {
        const init = await localAgentStart({
          cwd: opts?.cwd ?? workspaceInput,
          sandbox: opts?.sandbox ?? sandbox,
          approval: opts?.approval ?? approval,
        });
        setWorkspaceRoot(init.workspace_root);
        setWorkspaceInput(init.workspace_root);
        setGitBranch(init.git_branch || '');
        setTrustLevel(init.trust_level || '');
        setSandbox(init.sandbox_mode || 'workspace-write');
        setApproval(init.approval_policy || 'on-request');
        if (init.reasoning_effort) setEffort(init.reasoning_effort);
        if (init.personality) setPersonality(init.personality);
        if (typeof init.web_search === 'boolean') setWebSearch(init.web_search);
        if (init.features) setFeatures(init.features);
        if (typeof init.context_window === 'number' && init.context_window > 0) setContextWindow(init.context_window);
        if (typeof init.context_tokens === 'number') setContextTokens(init.context_tokens);
        if (typeof init.context_pct === 'number') setContextPct(init.context_pct);
        setBwrapOk(init.bwrap_available);
        setProviders(init.providers || []);
        setProvider((prev) => prev || init.default_provider || init.providers?.[0]?.provider_id || '');
        setModel((prev) => prev || init.default_model || init.providers?.[0]?.models?.[0] || '');
        setEngineReady(true);
        onToast('success', '本地 Coding 引擎已就绪');
      } catch (err) {
        const msg = err instanceof Error ? err.message : String(err);
        setError(msg);
        setEngineReady(false);
      } finally {
        setConnecting(false);
      }
    },
    [approval, onToast, sandbox, workspaceInput],
  );

  useEffect(() => {
    void startEngine();
    let unlisten: (() => void) | undefined;
    void listenLocalAgentEvents((ev) => {
      const p = ev.params || {};
      const key = activeAsstKeyRef.current;

      if (ev.method === 'agent/exited') {
        setEngineReady(false);
        setRunning(false);
        setPendingApproval(null);
        return;
      }

      if (ev.method === 'plan/updated') {
        const parsed = parsePlanPayload(p.plan);
        setPlanExplanation(parsed.explanation);
        setPlanSteps(parsed.steps);
        return;
      }

      if (ev.method === 'session/compacted') {
        const trig = String(p.trigger || 'manual');
        const strat = String(p.strategy || 'heuristic');
        const mc = Number(p.messages_compacted || 0);
        const tb = Number(p.tokens_before || 0);
        const ta = Number(p.tokens_after || 0);
        const sum = p.summary ? String(p.summary) : '';
        if (typeof p.context_window === 'number' && p.context_window > 0) setContextWindow(p.context_window);
        if (typeof p.context_tokens === 'number') setContextTokens(p.context_tokens);
        if (typeof p.context_pct === 'number') setContextPct(p.context_pct);
        setMessages((prev) => [
          ...prev,
          {
            key: nextKey('cmp'),
            role: 'compact',
            content: sum,
            thinking: '',
            tools: [],
            compactMeta: {
              trigger: trig,
              strategy: strat,
              messagesCompacted: mc,
              tokensBefore: tb,
              tokensAfter: ta,
            },
          },
        ]);
        return;
      }

      if (ev.method === 'subagent/event') {
        void localAgentRpc<SubagentListResult>('subagent/list')
          .then((res) => {
            setSubagents(res.agents || []);
            if (res.defs) setSubagentDefs(res.defs);
            if (res.limits) setSubagentLimits(res.limits);
            const am = res.auto_mode || res.limits?.auto_mode;
            if (am) setSubagentAutoMode(am);
          })
          .catch(() => undefined);
        const curInspect = inspectedAgentIdRef.current;
        if (curInspect && String(p.agent_id || '') === curInspect) {
          void localAgentRpc<SubagentDetailResult>('subagent/get', { agent_id: curInspect })
            .then((det) => setInspectedAgent(det))
            .catch(() => undefined);
        }
        return;
      }

      if (ev.method === 'approval/request') {
        setPendingApproval({
          request_id: String(p.request_id || ''),
          tool_name: String(p.tool_name || ''),
          summary: String(p.summary || ''),
          command: p.command ? String(p.command) : undefined,
          path: p.path ? String(p.path) : undefined,
          reason: p.reason ? String(p.reason) : undefined,
          diff_preview: p.diff_preview ? String(p.diff_preview) : undefined,
        });
        return;
      }

      if (ev.method === 'input/request') {
        const qs = Array.isArray(p.questions) ? (p.questions as UserInputRequestData['questions']) : [];
        const initAns: Record<string, string> = {};
        for (const q of qs) {
          initAns[q.id] = q.options && q.options.length > 0 ? q.options[0].label : '';
        }
        setInputAnswers(initAns);
        setPendingInput({
          request_id: String(p.request_id || ''),
          questions: qs,
        });
        return;
      }

      if (ev.method === 'turn/steered') {
        const smsg = String(p.message || '');
        if (smsg) {
          setMessages((prev) => [
            ...prev,
            { key: nextKey('steer'), role: 'user', content: `[Steer] ${smsg}`, thinking: '', tools: [] },
          ]);
        }
        return;
      }

      if (!key) return;
      const updateAsst = (fn: (m: WorkbenchMsg) => WorkbenchMsg) => {
        setMessages((prev) => prev.map((m) => (m.key === key ? fn(m) : m)));
      };

      if (ev.method === 'turn/retry') {
        const attempt = Number(p.attempt || 1);
        const maxRetries = Number(p.max_retries || 3);
        const delayMs = Number(p.delay_ms || 0);
        const reason = String(p.reason || 'transient error');
        setRetryNotice(
          `模型调用失败（${reason}），正在重试 (${attempt}/${maxRetries}，等待 ${(delayMs / 1000).toFixed(1)}s)...`,
        );
        return;
      }

      if (ev.method === 'turn/delta') {
        const delta = String(p.content || '');
        if (delta) {
          setRetryNotice('');
          updateAsst((m) => ({ ...m, content: m.content + delta }));
        }
      } else if (ev.method === 'turn/thinking') {
        const delta = String(p.content || '');
        if (delta) updateAsst((m) => ({ ...m, thinking: m.thinking + delta }));
      } else if (ev.method === 'tool/call') {
        const item: CodingToolItem = {
          id: String(p.id || nextKey('tc')),
          name: String(p.name || 'tool'),
          arguments: String(p.arguments || '{}'),
          output: '',
          status: 'running',
        };
        updateAsst((m) => ({ ...m, tools: [...m.tools, item] }));
      } else if (ev.method === 'tool/output') {
        const callId = String(p.tool_call_id || '');
        const chunk = String(p.chunk || '');
        if (chunk) {
          updateAsst((m) => ({
            ...m,
            tools: m.tools.map((t) =>
              t.id === callId ? { ...t, output: t.output + chunk } : t,
            ),
          }));
        }
      } else if (ev.method === 'tool/diff') {
        const callId = String(p.tool_call_id || '');
        const diff = String(p.diff || '');
        const path = String(p.path || '');
        updateAsst((m) => ({
          ...m,
          tools: m.tools.map((t) =>
            t.id === callId ? { ...t, diff, diffPath: path } : t,
          ),
        }));
      } else if (ev.method === 'tool/result') {
        const callId = String(p.tool_call_id || '');
        const result = String(p.result || '');
        updateAsst((m) => ({
          ...m,
          tools: m.tools.map((t) =>
            t.id === callId ? { ...t, result, status: 'done' } : t,
          ),
        }));
      } else if (ev.method === 'turn/error') {
        setRetryNotice('');
        setError(String(p.message || '执行失败'));
        setRunning(false);
        setPendingApproval(null);
        setPendingInput(null);
        updateAsst((m) => ({ ...m, streaming: false }));
        activeAsstKeyRef.current = null;
      } else if (ev.method === 'turn/done') {
        setRetryNotice('');
        setLastFailedPrompt('');
        setRunning(false);
        setPendingApproval(null);
        setPendingInput(null);
        if (typeof p.context_window === 'number' && p.context_window > 0) setContextWindow(p.context_window);
        if (typeof p.context_tokens === 'number') setContextTokens(p.context_tokens);
        if (typeof p.context_pct === 'number') setContextPct(p.context_pct);
        updateAsst((m) => ({ ...m, streaming: false }));
        activeAsstKeyRef.current = null;
      }
    }).then((fn) => {
      unlisten = fn;
    });

    return () => {
      unlisten?.();
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  async function applyWorkspaceSettings(next?: {
    path?: string;
    sandbox?: SandboxMode;
    approval?: ApprovalPolicy;
  }) {
    const targetPath = next?.path ?? workspaceInput;
    const targetSb = next?.sandbox ?? sandbox;
    const targetAp = next?.approval ?? approval;
    if (!engineReady) {
      await startEngine({ cwd: targetPath, sandbox: targetSb, approval: targetAp });
      return;
    }
    try {
      const res = await localAgentRpc<{
        workspace_root: string;
        sandbox_mode: SandboxMode;
        approval_policy: ApprovalPolicy;
        git_branch?: string;
      }>('workspace/set', {
        path: targetPath,
        sandbox_mode: targetSb,
        approval_policy: targetAp,
      });
      setWorkspaceRoot(res.workspace_root);
      setWorkspaceInput(res.workspace_root);
      setSandbox(res.sandbox_mode);
      setApproval(res.approval_policy);
      setGitBranch(res.git_branch || '');
      onToast('success', '工作区设置已更新');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function updateRuntimeConfig(patch: {
    reasoning_effort?: ReasoningEffort;
    personality?: Personality;
    web_search?: boolean;
  }) {
    if (!engineReady) return;
    try {
      await localAgentRpc('config/update', patch);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handlePickDir() {
    const dir = await pickWorkspaceDir();
    if (dir) {
      setWorkspaceInput(dir);
      await applyWorkspaceSettings({ path: dir });
    }
  }

  async function refreshDiff() {
    setDrawer('diff');
    try {
      const res = await localAgentRpc<{ branch?: string; status?: string; diff?: string }>(
        'workspace/git_diff',
      );
      setGitBranch(res.branch || '');
      setGitStatusText(res.status || '');
      setGitDiffText(res.diff || '');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function openSessionsDrawer() {
    setDrawer('sessions');
    try {
      const res = await localAgentRpc<{ sessions?: SessionMeta[] }>('session/list');
      setSessions(res.sessions || []);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function openProcessesDrawer() {
    setDrawer('processes');
    try {
      const res = await localAgentRpc<{ processes?: BgProcessInfo[] }>('process/list');
      setProcesses(res.processes || []);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function refreshSubagents() {
    try {
      const res = await localAgentRpc<SubagentListResult>('subagent/list');
      setSubagents(res.agents || []);
      setSubagentDefs(res.defs || []);
      setSubagentLimits(res.limits || null);
      const am = res.auto_mode || res.limits?.auto_mode;
      if (am) setSubagentAutoMode(am);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleChangeSubagentAutoMode(mode: SubagentAutoMode) {
    try {
      const res = await localAgentRpc<{ ok: boolean; auto_mode: SubagentAutoMode }>('subagent/auto_mode', { mode });
      setSubagentAutoMode(res.auto_mode || mode);
      setRoutePreview(null);
      await refreshSubagents();
      onToast('success', `自动委派策略已设为 ${res.auto_mode || mode}`);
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

  async function openSubagentsDrawer() {
    setDrawer('subagents');
    await refreshSubagents();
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
      onToast('success', 'Subagent 已启动');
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
      onToast('info', `已发送消息给 ${agentId}`);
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

  async function openCheckpointsDrawer() {
    setDrawer('checkpoints');
    try {
      const res = await localAgentRpc<{ checkpoints?: CheckpointInfo[] }>('session/checkpoints');
      setCheckpoints(res.checkpoints || []);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleRewindTo(targetCount: number) {
    if (!engineReady || running) return;
    try {
      const res = await localAgentRpc<{ restored?: number; summary?: string }>('session/rewind', {
        target_count: targetCount,
      });
      onToast('success', `已回滚 ${res.restored ?? 0} 个文件: ${res.summary || ''}`);
      await openCheckpointsDrawer();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function openPolicyDrawer() {
    setDrawer('policy');
    try {
      const [mc, ft, rl, cfg] = await Promise.all([
        localAgentRpc<{ servers?: McpServerInfo[] }>('mcp/list'),
        localAgentRpc<{ features?: FeatureFlags }>('features/list'),
        localAgentRpc<{ rules?: ExecPolicyRule[] }>('exec_policy/list'),
        localAgentRpc<ConfigReadResult>('config/read'),
      ]);
      setMcpServers(mc.servers || []);
      if (ft.features) setFeatures(ft.features);
      setPolicyRules(rl.rules || []);
      if (cfg.trust_level) setTrustLevel(cfg.trust_level);
      if (cfg.model_verbosity) setVerbosity(cfg.model_verbosity);
      if (typeof cfg.sandbox_network_access === 'boolean') setSandboxNet(cfg.sandbox_network_access);
      if (cfg.subagent_auto_mode) setSubagentAutoMode(cfg.subagent_auto_mode);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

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

  async function handleSetTrust(trusted: boolean) {
    try {
      const res = await localAgentRpc<{ trust_level?: string }>('config/trust', { trusted });
      setTrustLevel(res.trust_level || (trusted ? 'trusted' : 'untrusted'));
      onToast('success', `工作区已设为 ${trusted ? 'trusted' : 'untrusted'}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleRunDoctor() {
    try {
      const res = await localAgentRpc<DoctorReport>('doctor/run');
      setDoctorReport(res);
      onToast(res.ok ? 'success' : 'info', res.ok ? 'Doctor 检查正常' : `Doctor 提示: ${res.provider_warning || '请检查配置'}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleRemoveMcp(name: string) {
    try {
      const res = await localAgentRpc<{ servers?: McpServerInfo[] }>('mcp/remove', { name });
      setMcpServers(res.servers || []);
      onToast('success', `已移除 MCP ${name}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleUpdateVerbosity(v: string) {
    setVerbosity(v);
    try {
      await localAgentRpc('config/update', { model_verbosity: v });
      onToast('success', `Verbosity 已设为 ${v}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleToggleSandboxNet(enabled: boolean) {
    setSandboxNet(enabled);
    try {
      await localAgentRpc('config/update', { sandbox_network_access: enabled });
      onToast('success', `沙箱默认联网已${enabled ? '启用' : '关闭'}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleToggleMcp(srv: McpServerInfo) {
    try {
      const res = await localAgentRpc<{ servers?: McpServerInfo[] }>('mcp/toggle', {
        name: srv.name,
        enabled: !srv.enabled,
      });
      setMcpServers(res.servers || []);
      onToast('success', `MCP ${srv.name} 已${!srv.enabled ? '启用' : '禁用'}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleTestMcp(name: string) {
    try {
      const res = await localAgentRpc<{ ok: boolean; tool_count: number; error: string }>('mcp/test', { name });
      if (res.ok) {
        onToast('success', `MCP ${name} 连接正常（${res.tool_count} 个工具）`);
      } else {
        onToast('error', `MCP ${name} 测试失败: ${res.error}`);
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleToggleFeature(key: keyof FeatureFlags, enabled: boolean) {
    try {
      const res = await localAgentRpc<{ features?: FeatureFlags }>('features/update', {
        name: key,
        enabled,
      });
      if (res.features) {
        setFeatures(res.features);
        setWebSearch(res.features.web_search);
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleAddRule() {
    if (!newRulePrefix.trim()) return;
    try {
      const res = await localAgentRpc<{ rules?: ExecPolicyRule[] }>('exec_policy/add', {
        prefix: newRulePrefix.trim(),
        action: newRuleAction,
      });
      setPolicyRules(res.rules || []);
      setNewRulePrefix('');
      onToast('success', '已保存规则');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleRemoveRule(prefix: string) {
    try {
      const res = await localAgentRpc<{ rules?: ExecPolicyRule[] }>('exec_policy/remove', { prefix });
      setPolicyRules(res.rules || []);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleCheckCommand() {
    if (!checkCmd.trim()) return;
    try {
      const res = await localAgentRpc<ExecPolicyCheckResult>('exec_policy/check', {
        command: checkCmd.trim(),
      });
      setCheckResult(res);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function toggleQuickMenu() {
    const next = !quickOpen;
    setQuickOpen(next);
    if (next && engineReady) {
      try {
        const [pr, sk] = await Promise.all([
          localAgentRpc<{ prompts?: PromptMeta[] }>('prompts/list').catch(() => ({ prompts: [] })),
          localAgentRpc<{ skills?: SkillMeta[] }>('skills/list').catch(() => ({ skills: [] })),
        ]);
        setPrompts(pr.prompts || []);
        setSkills(sk.skills || []);
      } catch {
        // Ignore list errors.
      }
    }
  }

  async function handleUndo() {
    if (!engineReady || running) return;
    try {
      const res = await localAgentRpc<{ restored?: number; summary?: string }>('session/undo');
      if ((res.restored || 0) > 0) {
        onToast('success', `已回滚 ${res.restored} 个文件: ${res.summary || ''}`);
      } else {
        onToast('info', '没有可回滚的检查点');
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleCompact(focusOverride?: string) {
    if (!engineReady || running || compacting) return;
    const focusText = (focusOverride ?? compactFocus).trim();
    setCompactPopoverOpen(false);
    setCompacting(true);
    try {
      const res = await localAgentRpc<CompactResult>('session/compact', {
        use_llm: true,
        ...(focusText ? { focus: focusText } : {}),
      });
      if (typeof res.context_window === 'number' && res.context_window > 0) setContextWindow(res.context_window);
      if (typeof res.context_pct === 'number') setContextPct(res.context_pct);
      if (typeof res.tokens_after === 'number') setContextTokens(res.tokens_after);
      if (res.blocked_by_hook) {
        onToast('error', `压缩被 PreCompact hook 阻止：${res.block_reason || 'exit 2'}`);
      } else if (res.compacted) {
        setCompactFocus('');
        onToast(
          'success',
          `已压缩 ${res.messages_compacted ?? 0} 条消息（${res.strategy ?? 'heuristic'}，~${res.tokens_before ?? 0} → ~${res.tokens_after ?? 0} tok）`,
        );
      } else {
        onToast('info', `当前无需压缩（共 ${res.message_count ?? 0} 条消息）`);
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    } finally {
      setCompacting(false);
    }
  }

  async function handleReview() {
    if (!engineReady || running) return;
    setError('');
    setRunning(true);
    const asstKey = nextKey('a');
    activeAsstKeyRef.current = asstKey;
    setMessages((prev) => [
      ...prev,
      { key: nextKey('u'), role: 'user', content: '/review --uncommitted', thinking: '', tools: [] },
      { key: asstKey, role: 'assistant', content: '', thinking: '', tools: [], streaming: true },
    ]);
    try {
      await localAgentRpc('review/start', { mode: 'uncommitted' });
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
      setRunning(false);
      activeAsstKeyRef.current = null;
    }
  }

  async function sendPrompt(promptText: string) {
    const prompt = promptText.trim();
    if (!prompt || running || !engineReady) return;
    setInput('');
    setQuickOpen(false);
    setError('');
    setRetryNotice('');
    setLastFailedPrompt(prompt);
    setRunning(true);
    stickToBottomRef.current = true;
    setShowScrollBottom(false);

    const userMsg: WorkbenchMsg = {
      key: nextKey('u'),
      role: 'user',
      content: prompt,
      thinking: '',
      tools: [],
    };
    const asstKey = nextKey('a');
    activeAsstKeyRef.current = asstKey;
    const asstMsg: WorkbenchMsg = {
      key: asstKey,
      role: 'assistant',
      content: '',
      thinking: '',
      tools: [],
      streaming: true,
    };
    setMessages((prev) => [...prev, userMsg, asstMsg]);

    try {
      await localAgentRpc('turn/start', {
        session_id: 'local',
        prompt,
        provider: provider || undefined,
        model: model || undefined,
        reasoning_effort: effort !== 'auto' ? effort : undefined,
      });
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      setError(msg);
      setRetryNotice('');
      setRunning(false);
      activeAsstKeyRef.current = null;
      setMessages((prev) =>
        prev.map((m) => (m.key === asstKey ? { ...m, streaming: false } : m)),
      );
    }
  }

  async function handleSend() {
    await sendPrompt(input);
  }

  async function handleCancel() {
    try {
      await localAgentRpc('turn/cancel');
      setPendingApproval(null);
    } catch {
      // Ignore cancel errors.
    }
  }

  async function handleApproval(decision: ApprovalDecision, feedback: string) {
    if (!pendingApproval) return;
    setApprovalBusy(true);
    try {
      await respondLocalApproval(pendingApproval.request_id, decision, feedback);
      setPendingApproval(null);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    } finally {
      setApprovalBusy(false);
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
      }>('session/resume', {
        session_id: id,
      });
      if (typeof res.context_window === 'number' && res.context_window > 0) setContextWindow(res.context_window);
      if (typeof res.context_tokens === 'number') setContextTokens(res.context_tokens);
      if (typeof res.context_pct === 'number') setContextPct(res.context_pct);
      onToast('success', `已恢复会话 ${res.id}（${res.message_count} 条消息）`);
      setDrawer('none');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleForkSession(id: string) {
    try {
      const res = await localAgentRpc<{ id: string }>('session/fork', { session_id: id });
      onToast('success', `已分叉新会话 ${res.id}`);
      await openSessionsDrawer();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleDeleteSession(id: string) {
    try {
      await localAgentRpc('session/delete', { session_id: id });
      onToast('success', `已删除会话 ${id}`);
      await openSessionsDrawer();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleStopProcess(procId: string) {
    try {
      await localAgentRpc('process/stop', { proc_id: procId });
      await openProcessesDrawer();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleResetSession() {
    setMessages([]);
    setPlanSteps([]);
    setPlanExplanation('');
    setPendingApproval(null);
    setContextPct(0);
    setContextTokens(0);
    setCompactPopoverOpen(false);
    setError('');
    if (engineReady) {
      await localAgentRpc('session/reset').catch(() => undefined);
    }
  }

  async function handleRestart() {
    await localAgentStop().catch(() => undefined);
    await startEngine();
  }

  const modelOptions: { provider: string; model: string; label: string }[] = [];
  for (const p of providers) {
    for (const m of p.models || []) {
      modelOptions.push({ provider: p.provider_id, model: m, label: `${p.provider_name} / ${m}` });
    }
  }

  return (
    <div className="workbench">
      <header className="workspace-bar">
        <div className="workspace-bar-left">
          {onBackToCloud && (
            <button type="button" className="btn-secondary btn-sm" onClick={onBackToCloud}>
              ← 云端对话
            </button>
          )}
          <span className={`engine-dot ${engineReady ? 'online' : 'offline'}`} />
          <strong>本地工作台</strong>
          {gitBranch && <span className="wb-badge">git: {gitBranch}</span>}
          {bwrapOk !== undefined && (
            <span className="wb-badge muted">{bwrapOk ? 'bwrap 沙箱' : 'direct'}</span>
          )}
          {trustLevel && trustLevel !== 'unset' && (
            <span className="wb-badge muted">trust: {trustLevel}</span>
          )}
          {engineReady && (
            <span
              className={`wb-ctx-badge ${contextPct >= 90 ? 'danger' : contextPct >= 75 ? 'warn' : ''}`}
              title={`上下文占用 ~${contextTokens} / ${contextWindow} tokens`}
            >
              ctx {contextPct}%
            </span>
          )}
        </div>
        <div className="workspace-bar-right">
          <button type="button" className="btn-secondary btn-sm" disabled={!engineReady || running} onClick={() => void handleUndo()}>
            Undo
          </button>
          <button type="button" className="btn-secondary btn-sm" disabled={!engineReady || running} onClick={() => void openCheckpointsDrawer()}>
            Rewind
          </button>
          <div className="wb-compact-wrap">
            <button
              type="button"
              className="btn-secondary btn-sm"
              disabled={!engineReady || running || compacting}
              onClick={() => setCompactPopoverOpen((v) => !v)}
            >
              {compacting ? '压缩中…' : 'Compact'}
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
                      void handleCompact();
                    } else if (e.key === 'Escape') {
                      setCompactPopoverOpen(false);
                    }
                  }}
                />
                <div className="wb-compact-actions">
                  <button type="button" className="btn-secondary btn-sm" onClick={() => setCompactPopoverOpen(false)}>
                    取消
                  </button>
                  <button type="button" className="btn-primary btn-sm" onClick={() => void handleCompact()}>
                    立即压缩
                  </button>
                </div>
              </div>
            )}
          </div>
          <button type="button" className="btn-secondary btn-sm" disabled={!engineReady || running} onClick={() => void handleReview()}>
            Review
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={() => void openSessionsDrawer()}>
            会话
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={() => void openProcessesDrawer()}>
            进程
          </button>
          <button type="button" className="btn-secondary btn-sm" disabled={!engineReady} onClick={() => void openSubagentsDrawer()}>
            Agents{subagents.filter((a) => a.status === 'running').length > 0 ? ` (${subagents.filter((a) => a.status === 'running').length})` : ''}
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={() => void openPolicyDrawer()}>
            策略/MCP
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={() => void refreshDiff()}>
            Git Diff
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={() => void handleResetSession()}>
            清空
          </button>
          <button type="button" className="btn-secondary btn-sm" disabled={connecting} onClick={() => void handleRestart()}>
            {connecting ? '启动中…' : '重启引擎'}
          </button>
        </div>
      </header>

      <div className="workbench-controls">
        <div className="wb-path-group">
          <input
            type="text"
            value={workspaceInput}
            placeholder="本地代码仓库路径"
            onChange={(e) => setWorkspaceInput(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === 'Enter') void applyWorkspaceSettings({ path: workspaceInput });
            }}
          />
          <button type="button" className="btn-secondary btn-sm" onClick={() => void handlePickDir()}>
            选择目录
          </button>
          <button
            type="button"
            className="btn-secondary btn-sm"
            onClick={() => void applyWorkspaceSettings({ path: workspaceInput })}
          >
            切换
          </button>
        </div>
        <select
          aria-label="沙箱模式"
          value={sandbox}
          onChange={(e) => {
            const v = e.target.value as SandboxMode;
            setSandbox(v);
            void applyWorkspaceSettings({ sandbox: v });
          }}
        >
          <option value="read-only">只读沙箱</option>
          <option value="workspace-write">工作区可写</option>
          <option value="danger-full-access">完全权限</option>
        </select>
        <select
          aria-label="审批策略"
          value={approval}
          onChange={(e) => {
            const v = e.target.value as ApprovalPolicy;
            setApproval(v);
            void applyWorkspaceSettings({ approval: v });
          }}
        >
          <option value="untrusted">严格审批 (untrusted)</option>
          <option value="on-request">按需审批 (on-request)</option>
          <option value="on-failure">失败审批 (on-failure)</option>
          <option value="never">自动放行 (never)</option>
        </select>
        <select
          aria-label="推理强度"
          value={effort}
          onChange={(e) => {
            const v = e.target.value as ReasoningEffort;
            setEffort(v);
            void updateRuntimeConfig({ reasoning_effort: v });
          }}
        >
          <option value="auto">effort: auto</option>
          <option value="low">effort: low</option>
          <option value="medium">effort: medium</option>
          <option value="high">effort: high</option>
        </select>
        <select
          aria-label="风格"
          value={personality}
          onChange={(e) => {
            const v = e.target.value as Personality;
            setPersonality(v);
            void updateRuntimeConfig({ personality: v });
          }}
        >
          <option value="pragmatic">style: pragmatic</option>
          <option value="friendly">style: friendly</option>
          <option value="terse">style: terse</option>
        </select>
        <label className="wb-toggle">
          <input
            type="checkbox"
            checked={webSearch}
            onChange={(e) => {
              const v = e.target.checked;
              setWebSearch(v);
              void updateRuntimeConfig({ web_search: v });
            }}
          />
          联网搜索
        </label>
        {modelOptions.length > 0 && (
          <select
            aria-label="模型"
            value={`${provider}::${model}`}
            onChange={(e) => {
              const [p, m] = e.target.value.split('::');
              setProvider(p || '');
              setModel(m || '');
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

      {planSteps.length > 0 && (
        <div className="wb-plan-bar">
          <div className="wb-plan-head">
            <strong>执行计划{planExplanation ? ` · ${planExplanation}` : ''}</strong>
            <button type="button" className="icon-btn" onClick={() => setPlanSteps([])}>
              ✕
            </button>
          </div>
          <ul className="wb-plan-list">
            {planSteps.map((st, idx) => (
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

      <div className="workbench-body">
        <div className="workbench-timeline" ref={scrollRef} onScroll={handleTimelineScroll}>
          {messages.length === 0 && (
            <div className="wb-empty">
              <h3>pico-agent 本地代码工作台</h3>
              <p className="muted">
                当前目录：<code>{workspaceRoot || workspaceInput}</code>
              </p>
              <p className="muted">
                内置工具：<code>read_file</code> · <code>find_files</code> ·{' '}
                <code>search_files</code> · <code>apply_patch</code> · <code>shell_exec</code> ·{' '}
                <code>shell_start</code> · <code>delegate_task</code> · <code>update_plan</code>
              </p>
            </div>
          )}

          {messages.map((m) =>
            m.role === 'compact' ? (
              <div key={m.key} className="wb-msg-compact">
                <div className="wb-compact-divider">
                  <span>
                    ✦ 上下文已压缩
                    {m.compactMeta
                      ? ` · ${m.compactMeta.trigger}/${m.compactMeta.strategy} · ${m.compactMeta.messagesCompacted} ${m.compactMeta.strategy === 'micro' ? '工具输出' : '条消息'} · ~${m.compactMeta.tokensBefore} → ~${m.compactMeta.tokensAfter} tok`
                      : ''}
                  </span>
                </div>
                {m.content.trim().length > 0 && (
                  <details className="wb-compact-details">
                    <summary>查看压缩摘要</summary>
                    <Markdown content={m.content} />
                  </details>
                )}
              </div>
            ) : (
              <div key={m.key} className={`wb-msg wb-msg-${m.role}`}>
                <div className="wb-msg-role">{m.role === 'user' ? '你' : 'Agent'}</div>
                {m.thinking.trim().length > 0 && (
                  <details className="wb-thinking">
                    <summary>思考过程</summary>
                    <pre>{m.thinking}</pre>
                  </details>
                )}
                {m.tools.map((t) => {
                  const hasErr = isToolError(t);
                  const argSummary = summarizeToolArgs(t.arguments);
                  const showArgs = Boolean(t.arguments && t.arguments.trim() !== '{}' && !t.diff);
                  const showResult = Boolean(t.result && !t.diff);
                  return (
                    <details
                      key={t.id}
                      className={`wb-tool wb-tool-${t.status}${hasErr ? ' wb-tool-err' : ''}`}
                      open={t.status === 'running' || hasErr}
                    >
                      <summary className="wb-tool-head">
                        <span className={`tool-state ${t.status === 'running' ? 'running' : hasErr ? 'err' : 'done'}`}>
                          {t.status === 'running' ? '⟳' : hasErr ? '✗' : '✓'}
                        </span>
                        <span className="wb-tool-name">{t.name}</span>
                        {t.status === 'running' ? (
                          <span className="muted-mono">执行中…</span>
                        ) : argSummary ? (
                          <span className="wb-tool-summary">{argSummary}</span>
                        ) : null}
                      </summary>
                      <div className="wb-tool-body">
                        {t.diff && <DiffViewer diff={t.diff} title={t.diffPath || 'Patch Diff'} />}
                        {t.output && <pre className="terminal-output">{t.output}</pre>}
                        {showArgs && <pre className="wb-tool-args">{t.arguments}</pre>}
                        {showResult && <pre className="wb-tool-result">{t.result!.slice(0, 4000)}</pre>}
                      </div>
                    </details>
                  );
                })}
                {m.content && <Markdown content={m.content} />}
                {m.streaming && !m.content && m.tools.length === 0 && (
                  <div className="muted">正在思考…</div>
                )}
              </div>
            ),
          )}

          {pendingApproval && (
            <ApprovalCard
              request={pendingApproval}
              busy={approvalBusy}
              onRespond={(d, f) => void handleApproval(d, f)}
            />
          )}

          {pendingInput && (
            <div className="wb-approval-card" style={{ border: '1px solid var(--border)', borderRadius: 10, padding: 12, margin: '8px 0' }}>
              <div style={{ fontWeight: 600, marginBottom: 8 }}>需要确认以下问题</div>
              {pendingInput.questions.map((q) => (
                <div key={q.id} style={{ marginBottom: 10 }}>
                  <div style={{ fontSize: 13, fontWeight: 500 }}>
                    {q.header ? `${q.header}: ` : ''}{q.question}
                  </div>
                  {q.options && q.options.length > 0 && (
                    <div style={{ display: 'flex', flexWrap: 'wrap', gap: 6, marginTop: 6 }}>
                      {q.options.map((opt) => (
                        <button
                          key={opt.label}
                          type="button"
                          className={inputAnswers[q.id] === opt.label ? 'btn-primary btn-sm' : 'btn-secondary btn-sm'}
                          disabled={inputBusy}
                          title={opt.description || ''}
                          onClick={() => setInputAnswers((prev) => ({ ...prev, [q.id]: opt.label }))}
                        >
                          {opt.label}
                        </button>
                      ))}
                    </div>
                  )}
                  <input
                    type="text"
                    placeholder="或输入自定义回答…"
                    value={inputAnswers[q.id] || ''}
                    disabled={inputBusy}
                    style={{ marginTop: 6, width: '100%' }}
                    onChange={(e) => setInputAnswers((prev) => ({ ...prev, [q.id]: e.target.value }))}
                  />
                </div>
              ))}
              <div style={{ display: 'flex', gap: 8 }}>
                <button
                  type="button"
                  className="btn-primary btn-sm"
                  disabled={inputBusy}
                  onClick={() => {
                    const req = pendingInput;
                    if (!req) return;
                    setInputBusy(true);
                    void respondLocalUserInput(req.request_id, inputAnswers, false)
                      .then(() => setPendingInput(null))
                      .catch((e) => onToast('error', e instanceof Error ? e.message : String(e)))
                      .finally(() => setInputBusy(false));
                  }}
                >
                  提交回答
                </button>
                <button
                  type="button"
                  className="btn-secondary btn-sm"
                  disabled={inputBusy}
                  onClick={() => {
                    const req = pendingInput;
                    if (!req) return;
                    setInputBusy(true);
                    void respondLocalUserInput(req.request_id, {}, true)
                      .then(() => setPendingInput(null))
                      .catch((e) => onToast('error', e instanceof Error ? e.message : String(e)))
                      .finally(() => setInputBusy(false));
                  }}
                >
                  取消
                </button>
              </div>
            </div>
          )}

          {retryNotice && <div className="wb-error">{retryNotice}</div>}
          {error && (
            <div className="wb-error" style={{ display: 'flex', alignItems: 'center', justifyContent: 'space-between', gap: 12 }}>
              <span>{error}</span>
              {lastFailedPrompt && !running && engineReady && (
                <button
                  type="button"
                  className="btn-secondary btn-sm"
                  onClick={() => void sendPrompt(lastFailedPrompt)}
                >
                  重试
                </button>
              )}
            </div>
          )}
          {showScrollBottom && (
            <button
              type="button"
              className="btn-secondary btn-sm"
              style={{ position: 'sticky', bottom: 8, alignSelf: 'flex-end', zIndex: 10 }}
              onClick={() => scrollToEnd(true)}
            >
              回到底部
            </button>
          )}
        </div>

        {drawer === 'diff' && (
          <aside className="wb-diff-drawer">
            <div className="wb-diff-drawer-head">
              <strong>Git 变更 ({gitBranch || 'HEAD'})</strong>
              <button type="button" className="icon-btn" onClick={() => setDrawer('none')}>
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
        )}

        {drawer === 'sessions' && (
          <aside className="wb-diff-drawer">
            <div className="wb-diff-drawer-head">
              <strong>历史会话 ({sessions.length})</strong>
              <button type="button" className="icon-btn" onClick={() => setDrawer('none')}>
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
        )}

        {drawer === 'checkpoints' && (
          <aside className="wb-diff-drawer">
            <div className="wb-diff-drawer-head">
              <strong>Rewind 检查点 ({checkpoints.length})</strong>
              <button type="button" className="icon-btn" onClick={() => setDrawer('none')}>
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
                    <button type="button" className="btn-secondary btn-sm" onClick={() => void handleRewindTo(cp.index)}>
                      回滚至此
                    </button>
                  </div>
                </div>
              ))}
            </div>
          </aside>
        )}

        {drawer === 'policy' && (
          <aside className="wb-diff-drawer">
            <div className="wb-diff-drawer-head">
              <strong>策略、特性与 MCP</strong>
              <button type="button" className="icon-btn" onClick={() => setDrawer('none')}>
                ✕
              </button>
            </div>
            <div className="wb-drawer-list">
              <div className="wb-drawer-item">
                <div className="wb-drawer-item-title">工作区信任与诊断 ({trustLevel || 'unset'})</div>
                <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
                  <button type="button" className="btn-secondary btn-sm" onClick={() => void handleSetTrust(true)}>
                    信任
                  </button>
                  <button type="button" className="btn-secondary btn-sm" onClick={() => void handleSetTrust(false)}>
                    受限
                  </button>
                  <button type="button" className="btn-secondary btn-sm" onClick={() => void handleRunDoctor()}>
                    运行 Doctor
                  </button>
                </div>
                {doctorReport && (
                  <div className="muted-mono" style={{ marginTop: 6 }}>
                    backend={doctorReport.sandbox_backend || (doctorReport.bwrap_available ? 'bwrap' : 'direct')} · landlock={doctorReport.landlock_available ? `abi${doctorReport.landlock_abi ?? 1}` : 'off'} · docs={doctorReport.instruction_files} · skills={doctorReport.skills} · prompts={doctorReport.prompts} · rules={doctorReport.exec_policy_rules} · mcp={doctorReport.mcp_servers}
                  </div>
                )}
              </div>

              <div className="wb-drawer-item">
                <div className="wb-drawer-item-title">特性开关</div>
                {features && (
                  <div style={{ display: 'flex', flexDirection: 'column', gap: 4, marginTop: 6 }}>
                    {(Object.keys(features) as (keyof FeatureFlags)[]).map((fk) => (
                      <label key={fk} className="wb-toggle">
                        <input
                          type="checkbox"
                          checked={features[fk]}
                          onChange={(e) => void handleToggleFeature(fk, e.target.checked)}
                        />
                        {fk}
                      </label>
                    ))}
                  </div>
                )}
                <div style={{ display: 'flex', flexDirection: 'column', gap: 6, marginTop: 8 }}>
                  <label className="wb-toggle">
                    <input
                      type="checkbox"
                      checked={sandboxNet}
                      onChange={(e) => void handleToggleSandboxNet(e.target.checked)}
                    />
                    sandbox_network_access
                  </label>
                  <div className="wb-drawer-actions">
                    <span className="muted-mono">verbosity:</span>
                    <select value={verbosity} onChange={(e) => void handleUpdateVerbosity(e.target.value)}>
                      <option value="default">default</option>
                      <option value="low">low</option>
                      <option value="medium">medium</option>
                      <option value="high">high</option>
                    </select>
                  </div>
                </div>
              </div>

              <div className="wb-drawer-item">
                <div className="wb-drawer-item-title">本地 MCP ({mcpServers.length})</div>
                {mcpServers.length === 0 && <div className="muted">未配置本地 MCP 服务</div>}
                {mcpServers.map((s) => (
                  <div key={s.name} style={{ marginTop: 6 }}>
                    <div className="muted-mono">
                      {s.enabled ? '[ON]' : '[OFF]'} {s.name} ({s.transport})
                    </div>
                    <div className="wb-drawer-actions">
                      <button type="button" className="btn-secondary btn-sm" onClick={() => void handleToggleMcp(s)}>
                        {s.enabled ? '禁用' : '启用'}
                      </button>
                      <button type="button" className="btn-secondary btn-sm" onClick={() => void handleTestMcp(s.name)}>
                        测试
                      </button>
                      <button type="button" className="btn-secondary btn-sm" onClick={() => void handleRemoveMcp(s.name)}>
                        删除
                      </button>
                    </div>
                  </div>
                ))}
                <div className="wb-drawer-actions" style={{ marginTop: 8 }}>
                  <button
                    type="button"
                    className="btn-secondary btn-sm"
                    onClick={() => {
                      void localAgentRpc<{ resources?: McpResourceInfo[] }>('mcp/resources')
                        .then((r) => {
                          setMcpResources(Array.isArray(r.resources) ? r.resources : []);
                          onToast('success', `已加载 ${(r.resources || []).length} 个 MCP 资源`);
                        })
                        .catch((e) => onToast('error', e instanceof Error ? e.message : String(e)));
                    }}
                  >
                    加载 MCP Resources
                  </button>
                </div>
                {mcpResources.map((res) => (
                  <div key={`${res.server}-${res.uri}`} className="muted-mono" style={{ marginTop: 4 }}>
                    {res.server} · {res.uri}{res.name ? ` (${res.name})` : ''}
                  </div>
                ))}
              </div>

              <div className="wb-drawer-item">
                <div className="wb-drawer-item-title">ExecPolicy 检查</div>
                <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
                  <input
                    type="text"
                    placeholder="输入命令测试策略"
                    value={checkCmd}
                    onChange={(e) => setCheckCmd(e.target.value)}
                    onKeyDown={(e) => {
                      if (e.key === 'Enter') void handleCheckCommand();
                    }}
                  />
                  <button type="button" className="btn-secondary btn-sm" onClick={() => void handleCheckCommand()}>
                    检查
                  </button>
                </div>
                {checkResult && (
                  <div className="muted-mono" style={{ marginTop: 4 }}>
                    {checkResult.decision.toUpperCase()} ({checkResult.justification || checkResult.reason || checkResult.matched_rule})
                  </div>
                )}
              </div>

              <div className="wb-drawer-item">
                <div className="wb-drawer-item-title">持久化规则 ({policyRules.length})</div>
                <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
                  <select value={newRuleAction} onChange={(e) => setNewRuleAction(e.target.value as 'allow' | 'prompt' | 'forbid')}>
                    <option value="allow">allow</option>
                    <option value="prompt">prompt</option>
                    <option value="forbid">forbid</option>
                  </select>
                  <input
                    type="text"
                    placeholder="命令前缀"
                    value={newRulePrefix}
                    onChange={(e) => setNewRulePrefix(e.target.value)}
                  />
                  <button type="button" className="btn-secondary btn-sm" onClick={() => void handleAddRule()}>
                    添加
                  </button>
                </div>
                {policyRules.map((r) => (
                  <div key={r.prefix} className="wb-drawer-actions" style={{ marginTop: 4, justifyContent: 'space-between' }}>
                    <span className="muted-mono" title={r.justification || ''}>
                      [{r.action}] {r.prefix}{r.justification ? ` — ${r.justification}` : ''}
                    </span>
                    <button type="button" className="btn-secondary btn-sm" onClick={() => void handleRemoveRule(r.prefix)}>
                      删除
                    </button>
                  </div>
                ))}
              </div>
            </div>
          </aside>
        )}

        {drawer === 'processes' && (
          <aside className="wb-diff-drawer">
            <div className="wb-diff-drawer-head">
              <strong>后台进程 ({processes.length})</strong>
              <div className="wb-drawer-actions">
                {processes.length > 0 && (
                  <button type="button" className="btn-secondary btn-sm" onClick={() => void handleStopProcess('all')}>
                    全部停止
                  </button>
                )}
                <button type="button" className="icon-btn" onClick={() => setDrawer('none')}>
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
                      <button type="button" className="btn-secondary btn-sm" onClick={() => void handleStopProcess(proc.proc_id)}>
                        停止
                      </button>
                    </div>
                  )}
                </div>
              ))}
            </div>
          </aside>
        )}

        {drawer === 'subagents' && (
          <aside className="wb-diff-drawer">
            <div className="wb-diff-drawer-head">
              <strong>
                Subagents ({subagents.length})
                {subagentLimits ? ` · max ${subagentLimits.max_concurrent} / depth ${subagentLimits.max_depth}` : ''}
              </strong>
              <div className="wb-drawer-actions">
                {subagents.length > 0 && (
                  <button type="button" className="btn-secondary btn-sm" onClick={() => void handleCloseSubagent('all')}>
                    全部关闭
                  </button>
                )}
                <button type="button" className="icon-btn" onClick={() => setDrawer('none')}>
                  ✕
                </button>
              </div>
            </div>
            <div className="wb-drawer-list">
              <div className="wb-drawer-item">
                <div className="wb-drawer-item-title">自动调用策略</div>
                <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
                  <select
                    value={subagentAutoMode}
                    onChange={(e) => void handleChangeSubagentAutoMode(e.target.value as SubagentAutoMode)}
                    style={{ flex: 1 }}
                  >
                    <option value="off">off（仅手动调用）</option>
                    <option value="auto">auto（智能自动委派）</option>
                    <option value="aggressive">aggressive（积极委派）</option>
                  </select>
                </div>
                <div className="muted" style={{ marginTop: 4 }}>
                  根据任务复杂度、探索/审查/并行特征与自定义 triggers 自动注入委派建议并推断角色。
                </div>
              </div>

              <div className="wb-drawer-item">
                <div className="wb-drawer-item-title">启动 Subagent</div>
                <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
                  <select value={spawnRole} onChange={(e) => setSpawnRole(e.target.value)}>
                    <option value="auto">auto (智能匹配)</option>
                    {(subagentDefs.length > 0 ? subagentDefs : [{ name: 'default' }, { name: 'explorer' }, { name: 'reviewer' }, { name: 'worker' }]).map((d) => (
                      <option key={d.name} value={d.name}>{d.name}</option>
                    ))}
                  </select>
                  <select value={spawnMode} onChange={(e) => setSpawnMode(e.target.value as 'default' | 'read-only' | 'workspace-write')}>
                    <option value="default">default mode</option>
                    <option value="read-only">read-only</option>
                    <option value="workspace-write">workspace-write</option>
                  </select>
                </div>
                <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
                  <input
                    type="text"
                    placeholder="输入子任务提示..."
                    value={spawnTask}
                    onChange={(e) => { setSpawnTask(e.target.value); if (routePreview) setRoutePreview(null); }}
                    onKeyDown={(e) => { if (e.key === 'Enter') void handleSpawnSubagent(); }}
                    style={{ flex: 1 }}
                  />
                  <button
                    type="button"
                    className="btn-secondary btn-sm"
                    disabled={!spawnTask.trim()}
                    onClick={() => void handlePreviewSubagentRoute()}
                  >
                    路由预览
                  </button>
                  <button type="button" className="btn-secondary btn-sm" onClick={() => void handleSpawnSubagent()}>
                    Spawn
                  </button>
                </div>
                {routePreview && (
                  <div className="muted-mono" style={{ marginTop: 6, fontSize: 12 }}>
                    <div>
                      {routePreview.should_delegate ? '建议委派' : '直接执行'} · {routePreview.strategy} · role={routePreview.recommended_role}
                      {routePreview.secondary_role ? ` + ${routePreview.secondary_role}` : ''} · {routePreview.confidence}%
                    </div>
                    {routePreview.matched_signals && <div>signals: {routePreview.matched_signals}</div>}
                    <div>{routePreview.reason}</div>
                  </div>
                )}
              </div>

              {subagents.length === 0 && <p className="muted">当前无活跃或历史 Subagent</p>}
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
                  {sa.error && <div style={{ color: 'var(--danger, #e5484d)', fontSize: 12, marginTop: 4 }}>{sa.error}</div>}
                  <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
                    <button type="button" className="btn-secondary btn-sm" onClick={() => void handleInspectSubagent(sa.agent_id)}>
                      {inspectedAgent?.agent.agent_id === sa.agent_id ? '收起' : '详情'}
                    </button>
                    {sa.status === 'running' && (
                      <button type="button" className="btn-secondary btn-sm" onClick={() => void handleCancelSubagent(sa.agent_id)}>
                        取消
                      </button>
                    )}
                    <button type="button" className="btn-secondary btn-sm" onClick={() => void handleCloseSubagent(sa.agent_id)}>
                      关闭
                    </button>
                  </div>
                  <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
                    <input
                      type="text"
                      placeholder={sa.status === 'running' ? '中途 steer 指令...' : '追问/下一轮指令...'}
                      value={followUpText[sa.agent_id] || ''}
                      onChange={(e) => setFollowUpText((prev) => ({ ...prev, [sa.agent_id]: e.target.value }))}
                      onKeyDown={(e) => { if (e.key === 'Enter') void handleSendSubagent(sa.agent_id); }}
                      style={{ flex: 1 }}
                    />
                    <button type="button" className="btn-secondary btn-sm" onClick={() => void handleSendSubagent(sa.agent_id)}>
                      发送
                    </button>
                  </div>
                  {inspectedAgent?.agent.agent_id === sa.agent_id && (
                    <div style={{ marginTop: 8 }}>
                      {inspectedAgent.summary && (
                        <pre className="wb-diff-pre" style={{ maxHeight: 160, overflow: 'auto' }}>{inspectedAgent.summary}</pre>
                      )}
                      {inspectedAgent.log && (
                        <pre className="wb-diff-pre" style={{ maxHeight: 140, overflow: 'auto', marginTop: 6 }}>{inspectedAgent.log}</pre>
                      )}
                    </div>
                  )}
                </div>
              ))}

              <div className="wb-drawer-item">
                <div className="wb-drawer-item-title">可用角色定义 ({subagentDefs.length})</div>
                {subagentDefs.map((d) => (
                  <div key={d.name} style={{ marginTop: 6 }}>
                    <div className="muted-mono">
                      {d.name} [{d.source}, {d.mode}, max {d.max_turns}, {d.auto_invoke === false ? 'manual only' : 'auto'}]
                    </div>
                    <div className="muted">{d.description}</div>
                    {d.when_to_use && <div className="muted" style={{ fontSize: 12 }}>适用: {d.when_to_use}</div>}
                    {d.triggers && d.source !== 'builtin' && <div className="muted-mono" style={{ fontSize: 11 }}>triggers: {d.triggers}</div>}
                  </div>
                ))}
              </div>
            </div>
          </aside>
        )}
      </div>

      <div className="wb-composer-wrap">
        {quickOpen && (
          <div className="wb-quick-menu">
            <div className="wb-quick-section">Prompts</div>
            {prompts.length === 0 && <div className="muted" style={{ padding: '4px 6px' }}>无自定义模板</div>}
            {prompts.map((pr) => (
              <button
                key={`p-${pr.name}`}
                type="button"
                className="wb-quick-item"
                onClick={() => {
                  setInput((prev) => `${prev ? prev + ' ' : ''}/prompts:${pr.name} `);
                  setQuickOpen(false);
                }}
              >
                <strong>/prompts:{pr.name}</strong>
                {pr.description && <span className="muted">{pr.description}</span>}
              </button>
            ))}
            <div className="wb-quick-section">Skills</div>
            {skills.length === 0 && <div className="muted" style={{ padding: '4px 6px' }}>无本地 SKILL.md</div>}
            {skills.map((sk) => (
              <button
                key={`s-${sk.name}`}
                type="button"
                className="wb-quick-item"
                onClick={() => {
                  setInput((prev) => `${prev ? prev + ' ' : ''}$${sk.name} `);
                  setQuickOpen(false);
                }}
              >
                <strong>${sk.name}</strong>
                {sk.description && <span className="muted">{sk.description}</span>}
              </button>
            ))}
          </div>
        )}
        {atFiles.length > 0 && (
          <div className="wb-quick-menu">
            <div className="wb-quick-section">@file 建议</div>
            {atFiles.map((f) => (
              <button
                key={f}
                type="button"
                className="wb-quick-item"
                onClick={() => {
                  setInput((prev) => prev.replace(/@[^\s]*$/, `@${f} `));
                  setAtFiles([]);
                }}
              >
                <strong>@{f}</strong>
              </button>
            ))}
          </div>
        )}
        <div className="wb-composer">
          <button
            type="button"
            className="btn-secondary btn-sm"
            disabled={!engineReady}
            title="插入 Prompt 模板或 Skill"
            onClick={() => void toggleQuickMenu()}
          >
            / 模板
          </button>
          <textarea
            rows={2}
            placeholder={running ? '运行中：输入引导指令并点击「引导」在下一工具边界注入…' : '输入编程任务（支持 /prompts:<name>、$skill、@file）…'}
            value={input}
            disabled={!engineReady}
            onChange={(e) => {
              const val = e.target.value;
              setInput(val);
              const m = val.match(/(?:^|\s)@([^\s]{1,64})$/);
              if (m && engineReady) {
                void localAgentRpc<{ files?: string[] }>('workspace/files', { query: m[1], limit: 8 })
                  .then((r) => setAtFiles(Array.isArray(r.files) ? r.files : []))
                  .catch(() => setAtFiles([]));
              } else {
                setAtFiles([]);
              }
            }}
            onKeyDown={(e) => {
              if (e.key === 'Enter' && (e.ctrlKey || e.metaKey || !e.shiftKey)) {
                e.preventDefault();
                if (running) {
                  const text = input.trim();
                  if (text) {
                    void steerLocalTurn(text)
                      .then(() => {
                        setInput('');
                        onToast('info', '已发送轮中引导');
                      })
                      .catch((err) => onToast('error', err instanceof Error ? err.message : String(err)));
                  }
                } else {
                  void handleSend();
                }
              }
            }}
          />
          {running ? (
            <div style={{ display: 'flex', gap: 6 }}>
              <button
                type="button"
                className="btn-primary"
                disabled={!input.trim()}
                onClick={() => {
                  const text = input.trim();
                  if (!text) return;
                  void steerLocalTurn(text)
                    .then(() => {
                      setInput('');
                      onToast('info', '已发送轮中引导');
                    })
                    .catch((err) => onToast('error', err instanceof Error ? err.message : String(err)));
                }}
              >
                引导
              </button>
              <button type="button" className="btn-danger" onClick={() => void handleCancel()}>
                停止
              </button>
            </div>
          ) : (
            <button
              type="button"
              className="btn-primary"
              disabled={!engineReady || !input.trim()}
              onClick={() => void handleSend()}
            >
              发送
            </button>
          )}
        </div>
      </div>
    </div>
  );
}
