import { useCallback, useEffect, useRef, useState } from 'react';
import type { ProviderModels } from '../../api/types';
import type { ApprovalDecision, ApprovalRequestData } from '../components/ApprovalCard';
import {
  listenLocalAgentEvents,
  localAgentRpc,
  localAgentStart,
  localAgentStop,
  pickWorkspaceDir,
  respondLocalApproval,
  respondLocalUserInput,
  type ApprovalPolicy,
  type CompactResult,
  type FeatureFlags,
  type Personality,
  type PlanStep,
  type ReasoningEffort,
  type SandboxMode,
  type SubagentListResult,
  type UserInputRequestData,
} from '../localAgent';
import {
  nextKey,
  parsePlanPayload,
  type CodingToolItem,
  type SubagentEventSignal,
  type ToastFn,
  type WorkbenchMsg,
} from '../workbenchTypes';

export function useLocalAgentSession(onToast: ToastFn) {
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
  const [scrollToBottomSignal, setScrollToBottomSignal] = useState(0);

  const [messages, setMessages] = useState<WorkbenchMsg[]>([]);
  const [planSteps, setPlanSteps] = useState<PlanStep[]>([]);
  const [planExplanation, setPlanExplanation] = useState('');
  const [pendingApproval, setPendingApproval] = useState<ApprovalRequestData | null>(null);
  const [approvalBusy, setApprovalBusy] = useState(false);
  const [pendingInput, setPendingInput] = useState<UserInputRequestData | null>(null);
  const [inputAnswers, setInputAnswers] = useState<Record<string, string>>({});
  const [inputBusy, setInputBusy] = useState(false);
  const [running, setRunning] = useState(false);

  const [features, setFeatures] = useState<FeatureFlags | null>(null);
  const [contextPct, setContextPct] = useState(0);
  const [contextTokens, setContextTokens] = useState(0);
  const [contextWindow, setContextWindow] = useState(128000);
  const [compacting, setCompacting] = useState(false);
  const [runningSubagentCount, setRunningSubagentCount] = useState(0);
  const [subagentEventSignal, setSubagentEventSignal] = useState<SubagentEventSignal>({
    agentId: '',
    seq: 0,
  });

  const activeAsstKeyRef = useRef<string | null>(null);

  const setContextStats = useCallback(
    (stats: { context_window?: number; context_tokens?: number; context_pct?: number }) => {
      if (typeof stats.context_window === 'number' && stats.context_window > 0) {
        setContextWindow(stats.context_window);
      }
      if (typeof stats.context_tokens === 'number') setContextTokens(stats.context_tokens);
      if (typeof stats.context_pct === 'number') setContextPct(stats.context_pct);
    },
    [],
  );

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
        setContextStats(init);
        setBwrapOk(init.bwrap_available);
        setProviders(init.providers || []);
        setProvider((prev) => prev || init.default_provider || init.providers?.[0]?.provider_id || '');
        setModel((prev) => prev || init.default_model || init.providers?.[0]?.models?.[0] || '');
        setEngineReady(true);
        onToast('success', 'Local coding engine is ready');
      } catch (err) {
        const msg = err instanceof Error ? err.message : String(err);
        setError(msg);
        setEngineReady(false);
      } finally {
        setConnecting(false);
      }
    },
    [approval, onToast, sandbox, setContextStats, workspaceInput],
  );

  useEffect(() => {
    void startEngine();
    let disposed = false;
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
        setContextStats({
          context_window: typeof p.context_window === 'number' ? p.context_window : undefined,
          context_tokens: typeof p.context_tokens === 'number' ? p.context_tokens : undefined,
          context_pct: typeof p.context_pct === 'number' ? p.context_pct : undefined,
        });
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
        const agentId = String(p.agent_id || '');
        setSubagentEventSignal((prev) => ({ agentId, seq: prev.seq + 1 }));
        void localAgentRpc<SubagentListResult>('subagent/list')
          .then((res) => {
            setRunningSubagentCount((res.agents || []).filter((a) => a.status === 'running').length);
          })
          .catch(() => undefined);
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

      if (ev.method === 'turn/segment') {
        const seg = Number(p.segment || 0);
        const maxSegs = Number(p.max_segments || 0);
        const text = `Segment ${seg}/${maxSegs} completed — continuing...`;
        const sysMsg: WorkbenchMsg = {
          key: nextKey('seg'),
          role: 'system',
          content: text,
          thinking: '',
          tools: [],
        };
        if (key) {
          const nextAsstKey = nextKey('asst');
          activeAsstKeyRef.current = nextAsstKey;
          setMessages((prev) => [
            ...prev.map((m) => (m.key === key ? { ...m, streaming: false } : m)),
            sysMsg,
            {
              key: nextAsstKey,
              role: 'assistant',
              content: '',
              thinking: '',
              tools: [],
              streaming: true,
            },
          ]);
        } else {
          setMessages((prev) => [...prev, sysMsg]);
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
          `Model call failed (${reason}), retrying (${attempt}/${maxRetries}, waiting ${(delayMs / 1000).toFixed(1)}s)...`,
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
        setError(String(p.message || 'Execution failed'));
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
        const _segmentsUsed = typeof p.segments_used === 'number' ? p.segments_used : undefined;
        const _maxSegments = typeof p.max_segments === 'number' ? p.max_segments : undefined;
        const _budgetReason = typeof p.budget_reason === 'string' ? p.budget_reason : undefined;
        void _segmentsUsed;
        void _maxSegments;
        void _budgetReason;
        setContextStats({
          context_window: typeof p.context_window === 'number' ? p.context_window : undefined,
          context_tokens: typeof p.context_tokens === 'number' ? p.context_tokens : undefined,
          context_pct: typeof p.context_pct === 'number' ? p.context_pct : undefined,
        });
        updateAsst((m) => ({ ...m, streaming: false }));
        activeAsstKeyRef.current = null;
      }
    }).then((fn) => {
      if (disposed) {
        fn();
      } else {
        unlisten = fn;
      }
    });

    return () => {
      disposed = true;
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
      onToast('success', 'Workspace settings updated');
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

  async function handleUndo() {
    if (!engineReady || running) return;
    try {
      const res = await localAgentRpc<{ restored?: number; summary?: string }>('session/undo');
      if ((res.restored || 0) > 0) {
        onToast('success', `Rolled back ${res.restored} files: ${res.summary || ''}`);
      } else {
        onToast('info', 'No checkpoint available to roll back to');
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleCompact(focusText: string): Promise<boolean> {
    if (!engineReady || running || compacting) return false;
    setCompacting(true);
    try {
      const trimmed = focusText.trim();
      const res = await localAgentRpc<CompactResult>('session/compact', {
        use_llm: true,
        ...(trimmed ? { focus: trimmed } : {}),
      });
      setContextStats({
        context_window: res.context_window,
        context_pct: res.context_pct,
        context_tokens: res.tokens_after,
      });
      if (res.blocked_by_hook) {
        onToast('error', `Compaction blocked by PreCompact hook: ${res.block_reason || 'exit 2'}`);
        return false;
      }
      if (res.compacted) {
        onToast(
          'success',
          `Compacted ${res.messages_compacted ?? 0} messages (${res.strategy ?? 'heuristic'}, ~${res.tokens_before ?? 0} → ~${res.tokens_after ?? 0} tok)`,
        );
        return true;
      }
      onToast('info', `No compaction needed currently (${res.message_count ?? 0} messages total)`);
      return false;
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
      return false;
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

  async function sendPrompt(promptText: string): Promise<boolean> {
    const prompt = promptText.trim();
    if (!prompt || running || !engineReady) return false;
    setError('');
    setRetryNotice('');
    setLastFailedPrompt(prompt);
    setRunning(true);
    setScrollToBottomSignal((n) => n + 1);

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
      return true;
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      setError(msg);
      setRetryNotice('');
      setRunning(false);
      activeAsstKeyRef.current = null;
      setMessages((prev) =>
        prev.map((m) => (m.key === asstKey ? { ...m, streaming: false } : m)),
      );
      return false;
    }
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

  function handleSubmitUserInput(cancelled: boolean) {
    const req = pendingInput;
    if (!req) return;
    setInputBusy(true);
    void respondLocalUserInput(req.request_id, cancelled ? {} : inputAnswers, cancelled)
      .then(() => setPendingInput(null))
      .catch((e) => onToast('error', e instanceof Error ? e.message : String(e)))
      .finally(() => setInputBusy(false));
  }

  async function handleResetSession() {
    setMessages([]);
    setPlanSteps([]);
    setPlanExplanation('');
    setPendingApproval(null);
    setContextPct(0);
    setContextTokens(0);
    setError('');
    if (engineReady) {
      await localAgentRpc('session/reset').catch(() => undefined);
    }
  }

  async function handleRestart() {
    await localAgentStop().catch(() => undefined);
    await startEngine();
  }

  return {
    workspaceInput,
    setWorkspaceInput,
    workspaceRoot,
    gitBranch,
    setGitBranch,
    trustLevel,
    setTrustLevel,
    sandbox,
    setSandbox,
    approval,
    setApproval,
    effort,
    setEffort,
    personality,
    setPersonality,
    webSearch,
    setWebSearch,
    bwrapOk,
    providers,
    provider,
    setProvider,
    model,
    setModel,
    engineReady,
    connecting,
    error,
    retryNotice,
    lastFailedPrompt,
    scrollToBottomSignal,
    messages,
    planSteps,
    setPlanSteps,
    planExplanation,
    pendingApproval,
    approvalBusy,
    pendingInput,
    inputAnswers,
    setInputAnswers,
    inputBusy,
    running,
    features,
    setFeatures,
    contextPct,
    contextTokens,
    contextWindow,
    compacting,
    runningSubagentCount,
    setRunningSubagentCount,
    subagentEventSignal,
    setContextStats,
    applyWorkspaceSettings,
    updateRuntimeConfig,
    handlePickDir,
    handleUndo,
    handleCompact,
    handleReview,
    sendPrompt,
    handleCancel,
    handleApproval,
    handleSubmitUserInput,
    handleResetSession,
    handleRestart,
  };
}
