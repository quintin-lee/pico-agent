import type { Dispatch, MutableRefObject, SetStateAction } from 'react';
import type { ApprovalDecision, ApprovalRequestData } from '../components/ApprovalCard';
import {
  localAgentRpc,
  localAgentStop,
  pickWorkspaceDir,
  respondLocalApproval,
  respondLocalUserInput,
  type ApprovalPolicy,
  type CompactResult,
  type Personality,
  type PlanStep,
  type ReasoningEffort,
  type SandboxMode,
  type UserInputRequestData,
} from '../localAgent';
import { mapTurnsToWorkbenchMsgs, nextKey, type ToastFn, type WorkbenchMsg } from '../workbenchTypes';

export interface LocalAgentSessionOpsParams {
  onToast: ToastFn;
  workspaceInput: string;
  setWorkspaceInput: Dispatch<SetStateAction<string>>;
  setWorkspaceRoot: Dispatch<SetStateAction<string>>;
  setGitBranch: Dispatch<SetStateAction<string>>;
  sandbox: SandboxMode;
  setSandbox: Dispatch<SetStateAction<SandboxMode>>;
  approval: ApprovalPolicy;
  setApproval: Dispatch<SetStateAction<ApprovalPolicy>>;
  effort: ReasoningEffort;
  setEffort: Dispatch<SetStateAction<ReasoningEffort>>;
  personality: Personality;
  setPersonality: Dispatch<SetStateAction<Personality>>;
  setWebSearch: Dispatch<SetStateAction<boolean>>;
  provider: string;
  model: string;
  engineReady: boolean;
  running: boolean;
  setRunning: Dispatch<SetStateAction<boolean>>;
  compacting: boolean;
  setCompacting: Dispatch<SetStateAction<boolean>>;
  pendingApproval: ApprovalRequestData | null;
  setPendingApproval: Dispatch<SetStateAction<ApprovalRequestData | null>>;
  setApprovalBusy: Dispatch<SetStateAction<boolean>>;
  pendingInput: UserInputRequestData | null;
  setPendingInput: Dispatch<SetStateAction<UserInputRequestData | null>>;
  inputAnswers: Record<string, string>;
  setInputBusy: Dispatch<SetStateAction<boolean>>;
  setError: Dispatch<SetStateAction<string>>;
  setRetryNotice: Dispatch<SetStateAction<string>>;
  setLastFailedPrompt: Dispatch<SetStateAction<string>>;
  setScrollToBottomSignal: Dispatch<SetStateAction<number>>;
  setMessages: Dispatch<SetStateAction<WorkbenchMsg[]>>;
  setPlanSteps: Dispatch<SetStateAction<PlanStep[]>>;
  setPlanExplanation: Dispatch<SetStateAction<string>>;
  setContextPct: Dispatch<SetStateAction<number>>;
  setContextTokens: Dispatch<SetStateAction<number>>;
  activeAsstKeyRef: MutableRefObject<string | null>;
  setContextStats: (stats: {
    context_window?: number;
    context_tokens?: number;
    context_pct?: number;
  }) => void;
  startEngine: (opts?: {
    cwd?: string;
    sandbox?: SandboxMode;
    approval?: ApprovalPolicy;
  }) => Promise<void>;
}

export function useLocalAgentSessionOps(params: LocalAgentSessionOpsParams) {
  const {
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
  } = params;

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
    provider?: string;
    model?: string;
    reasoning_effort?: ReasoningEffort;
    personality?: Personality;
    web_search?: boolean;
  }) {
    if (!engineReady) return;
    try {
      const res = await localAgentRpc<{
        reasoning_effort?: ReasoningEffort;
        personality?: Personality;
        web_search?: boolean;
      }>('config/update', patch);
      if (res.reasoning_effort) params.setEffort(res.reasoning_effort);
      if (res.personality) params.setPersonality(res.personality);
      if (typeof res.web_search === 'boolean') params.setWebSearch(res.web_search);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  function applyResumedSession(hydrated: WorkbenchMsg[]) {
    setMessages(hydrated);
    setPlanSteps([]);
    setPlanExplanation('');
    setPendingApproval(null);
    setPendingInput(null);
    setError('');
    setLastFailedPrompt('');
  }

  async function syncThreadFromServer(threadId?: string) {
    const readRes = await localAgentRpc<{
      thread?: { id?: string; turns?: Array<{ role?: string; content?: unknown }> };
    }>('thread/read', { ...(threadId ? { threadId } : {}), includeTurns: true }).catch(() => null);
    if (!readRes) return;
    const prefix = `sync-${readRes.thread?.id || 'cur'}`;
    applyResumedSession(mapTurnsToWorkbenchMsgs(prefix, readRes.thread?.turns || []));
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
        await syncThreadFromServer();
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
      setMessages((prev) => prev.map((m) => (m.key === asstKey ? { ...m, streaming: false } : m)));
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
      setPendingInput(null);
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
    if (running) {
      onToast('error', 'Cannot clear session while a turn is running');
      return;
    }
    if (engineReady) {
      try {
        await localAgentRpc('session/reset');
      } catch (err) {
        onToast('error', err instanceof Error ? err.message : String(err));
        return;
      }
    }
    setMessages([]);
    setPlanSteps([]);
    setPlanExplanation('');
    setPendingApproval(null);
    setPendingInput(null);
    setRetryNotice('');
    setLastFailedPrompt('');
    activeAsstKeyRef.current = null;
    setContextPct(0);
    setContextTokens(0);
    setError('');
  }

  async function handleRestart() {
    await localAgentStop().catch(() => undefined);
    await startEngine();
  }

  return {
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
    applyResumedSession,
    syncThreadFromServer,
  };
}
