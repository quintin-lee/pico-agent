import { useCallback, useEffect, useRef, useState } from 'react';
import type { ProviderModels } from '../../api/types';
import type { ApprovalRequestData } from '../components/ApprovalCard';
import {
  listenLocalAgentEvents,
  localAgentRpc,
  localAgentStart,
  localAgentStatus,
  type ApprovalPolicy,
  type FeatureFlags,
  type Personality,
  type PlanStep,
  type ReasoningEffort,
  type SandboxMode,
  type UserInputRequestData,
} from '../localAgent';
import {
  mapTurnsToWorkbenchMsgs,
  nextKey,
  type SubagentEventSignal,
  type ToastFn,
  type WorkbenchMsg,
} from '../workbenchTypes';
import { handleLocalAgentEvent } from './useLocalAgentSessionEvents';
import { useLocalAgentSessionOps } from './useLocalAgentSessionOps';

export function useLocalAgentSession(onToast: ToastFn) {
  const [workspaceInput, setWorkspaceInput] = useState('.');
  const [workspaceRoot, setWorkspaceRoot] = useState('');
  const [gitBranch, setGitBranch] = useState('');
  const [gitRefreshSeq, setGitRefreshSeq] = useState(0);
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
  const mountedRef = useRef(true);
  const startSeqRef = useRef(0);
  const subagentListTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);
  const lastSubagentListAtRef = useRef(0);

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
      const seq = ++startSeqRef.current;
      setConnecting(true);
      setError('');
      try {
        const init = await localAgentStart({
          cwd: opts?.cwd ?? workspaceInput,
          sandbox: opts?.sandbox ?? sandbox,
          approval: opts?.approval ?? approval,
        });
        if (!mountedRef.current || seq !== startSeqRef.current) return;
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
        if (init.session_id) {
          const readRes = await localAgentRpc<{
            thread?: { turns?: Array<{ role?: string; content?: unknown }> };
          }>('thread/read', { threadId: init.session_id, includeTurns: true }).catch(() => null);
          if (!mountedRef.current || seq !== startSeqRef.current) return;
          const hydrated = mapTurnsToWorkbenchMsgs(
            `init-${init.session_id}`,
            readRes?.thread?.turns || [],
          );
          if (init.turn_running) {
            const asstKey = nextKey('a');
            activeAsstKeyRef.current = asstKey;
            hydrated.push({
              key: asstKey,
              role: 'assistant',
              content: '',
              thinking: '',
              tools: [],
              streaming: true,
            });
            setRunning(true);
          } else {
            activeAsstKeyRef.current = null;
            setRunning(false);
          }
          setMessages(hydrated);
        }
        onToast('success', 'Local coding engine is ready');
      } catch (err) {
        if (!mountedRef.current || seq !== startSeqRef.current) return;
        const msg = err instanceof Error ? err.message : String(err);
        setError(msg);
        setEngineReady(false);
      } finally {
        if (mountedRef.current && seq === startSeqRef.current) {
          setConnecting(false);
        }
      }
    },
    [approval, onToast, sandbox, setContextStats, workspaceInput],
  );

  useEffect(() => {
    mountedRef.current = true;
    let disposed = false;
    void (async () => {
      const st = await localAgentStatus();
      if (disposed) return;
      if (st?.running && st.cwd) {
        await startEngine({
          cwd: st.cwd,
          sandbox: st.sandbox_mode as SandboxMode,
          approval: st.approval_policy as ApprovalPolicy,
        });
      } else {
        await startEngine();
      }
    })();
    let unlisten: (() => void) | undefined;
    void listenLocalAgentEvents((ev) => {
      handleLocalAgentEvent(ev, {
        activeAsstKeyRef,
        subagentListTimerRef,
        lastSubagentListAtRef,
        setEngineReady,
        setRunning,
        setPendingApproval,
        setPlanExplanation,
        setPlanSteps,
        setContextStats,
        setMessages,
        setSubagentEventSignal,
        setRunningSubagentCount,
        setInputAnswers,
        setPendingInput,
        setRetryNotice,
        setError,
        setLastFailedPrompt,
        onGitRefresh: () => setGitRefreshSeq((seq) => seq + 1),
      });
    }).then((fn) => {
      if (disposed) {
        fn();
      } else {
        unlisten = fn;
      }
    });

    return () => {
      disposed = true;
      mountedRef.current = false;
      if (subagentListTimerRef.current) {
        clearTimeout(subagentListTimerRef.current);
        subagentListTimerRef.current = null;
      }
      unlisten?.();
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  const ops = useLocalAgentSessionOps({
    onToast,
    workspaceInput,
    setWorkspaceInput,
    setWorkspaceRoot,
    setGitBranch,
    sandbox,
    setSandbox,
    approval,
    setApproval,
    effort,
    setEffort,
    personality,
    setPersonality,
    setWebSearch,
    provider,
    model,
    engineReady,
    running,
    setRunning,
    compacting,
    setCompacting,
    pendingApproval,
    setPendingApproval,
    setApprovalBusy,
    pendingInput,
    setPendingInput,
    inputAnswers,
    setInputBusy,
    setError,
    setRetryNotice,
    setLastFailedPrompt,
    setScrollToBottomSignal,
    setMessages,
    setPlanSteps,
    setPlanExplanation,
    setContextPct,
    setContextTokens,
    activeAsstKeyRef,
    setContextStats,
    startEngine,
  });

  return {
    workspaceInput,
    setWorkspaceInput,
    workspaceRoot,
    gitBranch,
    setGitBranch,
    gitRefreshSeq,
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
    setMessages,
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
    ...ops,
  };
}
