import type { Dispatch, MutableRefObject, SetStateAction } from 'react';
import type { ApprovalRequestData } from '../components/ApprovalCard';
import {
  localAgentRpc,
  respondElicitation,
  type LocalAgentEvent,
  type PlanStep,
  type SubagentListResult,
  type UserInputRequestData,
} from '../localAgent';
import {
  nextKey,
  parsePlanPayload,
  type CodingToolItem,
  type SubagentEventSignal,
  type WorkbenchMsg,
} from '../workbenchTypes';

export interface LocalAgentEventContext {
  activeAsstKeyRef: MutableRefObject<string | null>;
  subagentListTimerRef: MutableRefObject<ReturnType<typeof setTimeout> | null>;
  lastSubagentListAtRef: MutableRefObject<number>;
  setEngineReady: Dispatch<SetStateAction<boolean>>;
  setRunning: Dispatch<SetStateAction<boolean>>;
  setPendingApproval: Dispatch<SetStateAction<ApprovalRequestData | null>>;
  setPlanExplanation: Dispatch<SetStateAction<string>>;
  setPlanSteps: Dispatch<SetStateAction<PlanStep[]>>;
  setContextStats: (stats: {
    context_window?: number;
    context_tokens?: number;
    context_pct?: number;
  }) => void;
  setMessages: Dispatch<SetStateAction<WorkbenchMsg[]>>;
  setSubagentEventSignal: Dispatch<SetStateAction<SubagentEventSignal>>;
  setRunningSubagentCount: Dispatch<SetStateAction<number>>;
  setInputAnswers: Dispatch<SetStateAction<Record<string, string>>>;
  setPendingInput: Dispatch<SetStateAction<UserInputRequestData | null>>;
  setRetryNotice: Dispatch<SetStateAction<string>>;
  setError: Dispatch<SetStateAction<string>>;
  setLastFailedPrompt: Dispatch<SetStateAction<string>>;
  onGitRefresh?: () => void;
}

function scheduleSubagentListRefresh(
  setRunningSubagentCount: Dispatch<SetStateAction<number>>,
  timerRef: MutableRefObject<ReturnType<typeof setTimeout> | null>,
  lastAtRef: MutableRefObject<number>,
) {
  const now = Date.now();
  const run = () => {
    timerRef.current = null;
    lastAtRef.current = Date.now();
    void localAgentRpc<SubagentListResult>('subagent/list')
      .then((res) => {
        setRunningSubagentCount((res.agents || []).filter((a) => a.status === 'running').length);
      })
      .catch(() => undefined);
  };
  if (now - lastAtRef.current >= 300 && !timerRef.current) {
    run();
  } else if (!timerRef.current) {
    timerRef.current = setTimeout(run, Math.max(50, 300 - (now - lastAtRef.current)));
  }
}

export function handleLocalAgentEvent(
  ev: LocalAgentEvent,
  ctx: LocalAgentEventContext,
): void {
  const {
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
    onGitRefresh,
  } = ctx;

  const p = ev.params || {};
  const key = activeAsstKeyRef.current;

  if (ev.method === 'agent/exited') {
    setEngineReady(false);
    setRunning(false);
    setPendingApproval(null);
    setPendingInput(null);
    setRetryNotice('');
    if (key) {
      setMessages((prev) => prev.map((m) => (m.key === key ? { ...m, streaming: false } : m)));
    }
    activeAsstKeyRef.current = null;
    return;
  }

  if (ev.method === 'git/refresh') {
    onGitRefresh?.();
    return;
  }

  if (ev.method === 'mcpServer/elicitation/request') {
    const reqId = String(ev.id ?? p.request_id ?? '');
    if (reqId) {
      void respondElicitation(reqId, 'decline').catch(() => undefined);
    }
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
    scheduleSubagentListRefresh(setRunningSubagentCount, subagentListTimerRef, lastSubagentListAtRef);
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
    const tName = String(p.name || '');
    const chunk = String(p.chunk || '');
    if (chunk) {
      updateAsst((m) => {
        const hasId = Boolean(callId && m.tools.some((t) => t.id === callId));
        return {
          ...m,
          tools: m.tools.map((t, i) =>
            hasId ? (t.id === callId ? { ...t, output: t.output + chunk } : t)
              : (t.status === 'running' && (!tName || t.name === tName) && i === m.tools.findIndex((x) => x.status === 'running' && (!tName || x.name === tName))
                ? { ...t, output: t.output + chunk } : t),
          ),
        };
      });
    }
  } else if (ev.method === 'tool/diff') {
    const callId = String(p.tool_call_id || '');
    const tName = String(p.name || '');
    const diff = String(p.diff || '');
    const path = String(p.path || '');
    updateAsst((m) => {
      const hasId = Boolean(callId && m.tools.some((t) => t.id === callId));
      return {
        ...m,
        tools: m.tools.map((t, i) =>
          hasId ? (t.id === callId ? { ...t, diff, diffPath: path } : t)
            : (t.status === 'running' && (!tName || t.name === tName) && i === m.tools.findIndex((x) => x.status === 'running' && (!tName || x.name === tName))
              ? { ...t, diff, diffPath: path } : t),
        ),
      };
    });
  } else if (ev.method === 'tool/result') {
    const callId = String(p.tool_call_id || '');
    const tName = String(p.name || '');
    const result = String(p.result || '');
    updateAsst((m) => {
      const hasId = Boolean(callId && m.tools.some((t) => t.id === callId));
      return {
        ...m,
        tools: m.tools.map((t, i) =>
          hasId ? (t.id === callId ? { ...t, result, status: 'done' } : t)
            : (t.status === 'running' && (!tName || t.name === tName) && i === m.tools.findIndex((x) => x.status === 'running' && (!tName || x.name === tName))
              ? { ...t, result, status: 'done' } : t),
        ),
      };
    });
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
    setContextStats({
      context_window: typeof p.context_window === 'number' ? p.context_window : undefined,
      context_tokens: typeof p.context_tokens === 'number' ? p.context_tokens : undefined,
      context_pct: typeof p.context_pct === 'number' ? p.context_pct : undefined,
    });
    updateAsst((m) => ({ ...m, streaming: false }));
    activeAsstKeyRef.current = null;
  }
}
