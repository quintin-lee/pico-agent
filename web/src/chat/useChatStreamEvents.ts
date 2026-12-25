import type { Dispatch, SetStateAction } from 'react';
import type {
  MemoryRefItem,
  Message,
  MessageStats,
  ToolCallRecord,
} from '../api/types';
import type { ApprovalRequestData } from '../coding/components/ApprovalCard';
import { nextLocalKey, parseEventId, parseJsonSafe } from './chatUtils';

export interface ChatStreamFrame {
  event?: string;
  data: string;
}

export interface ChatStreamEventContext {
  targetSessionId: number;
  userKey: string;
  assistantKey: string;
  updateAssistant: (updater: (m: Message) => Message) => void;
  setMessages: Dispatch<SetStateAction<Message[]>>;
  setError: Dispatch<SetStateAction<string>>;
  setPendingApproval: Dispatch<SetStateAction<ApprovalRequestData | null>>;
  onMessagesHydrated: (sessionId: number, lastId: number) => void;
  onSessionUpdated: () => void;
}

export function applyChatStreamFrame(
  frame: ChatStreamFrame,
  ctx: ChatStreamEventContext,
): void {
  const {
    targetSessionId,
    userKey,
    assistantKey,
    updateAssistant,
    setMessages,
    setError,
    setPendingApproval,
    onMessagesHydrated,
    onSessionUpdated,
  } = ctx;

  if (frame.event === 'user_message_id') {
    const realId = parseEventId(frame.data);
    if (realId > 0) {
      onMessagesHydrated(targetSessionId, realId);
      setMessages((prev) =>
        prev.map((m) => (m._clientKey === userKey ? { ...m, id: realId } : m)),
      );
    }
  } else if (frame.event === 'assistant_message_id') {
    const realId = parseEventId(frame.data);
    if (realId > 0) {
      onMessagesHydrated(targetSessionId, realId);
      updateAssistant((m) => ({ ...m, id: realId }));
    }
  } else if (frame.event === 'thinking') {
    const data = parseJsonSafe<{ content?: string }>(frame.data);
    const delta = data?.content ?? '';
    if (delta) {
      updateAssistant((m) => ({
        ...m,
        thinking_content: (m.thinking_content || '') + delta,
      }));
    }
  } else if (frame.event === 'delta') {
    const data = parseJsonSafe<{ content?: string }>(frame.data);
    const delta = data?.content ?? '';
    if (delta) {
      updateAssistant((m) => ({ ...m, content: m.content + delta }));
    }
  } else if (frame.event === 'tool_call') {
    const data = parseJsonSafe<{ id?: string; name?: string; arguments?: string }>(frame.data);
    if (data) {
      const call: ToolCallRecord = {
        id: data.id || nextLocalKey('tc'),
        name: data.name || 'tool',
        arguments:
          typeof data.arguments === 'string'
            ? data.arguments
            : JSON.stringify(data.arguments ?? {}),
        status: 'running',
      };
      updateAssistant((m) => ({
        ...m,
        _toolCalls: [...(m._toolCalls || []), call],
      }));
    }
  } else if (frame.event === 'tool_result') {
    const data = parseJsonSafe<{
      tool_call_id?: string;
      id?: string;
      name?: string;
      result?: unknown;
    }>(frame.data);
    if (data) {
      const matchId = data.tool_call_id || data.id;
      const resultText =
        typeof data.result === 'string'
          ? data.result
          : JSON.stringify(data.result ?? {}, null, 2);
      updateAssistant((m) => {
        const list = [...(m._toolCalls || [])];
        let idx = matchId ? list.findIndex((t) => t.id === matchId) : -1;
        if (idx === -1 && data.name) {
          for (let i = list.length - 1; i >= 0; i -= 1) {
            if (list[i].name === data.name && list[i].status === 'running') {
              idx = i;
              break;
            }
          }
        }
        if (idx >= 0) {
          list[idx] = { ...list[idx], result: resultText, status: 'done' };
        } else {
          list.push({
            id: matchId || nextLocalKey('tr'),
            name: data.name || 'tool',
            arguments: '',
            result: resultText,
            status: 'done',
          });
        }
        return { ...m, _toolCalls: list };
      });
    }
  } else if (frame.event === 'tool_output') {
    const data = parseJsonSafe<{
      tool_call_id?: string;
      chunk?: string;
    }>(frame.data);
    if (data?.chunk) {
      updateAssistant((m) => {
        const list = [...(m._toolCalls || [])];
        let idx = data.tool_call_id
          ? list.findIndex((t) => t.id === data.tool_call_id)
          : -1;
        if (idx === -1 && !data.tool_call_id) {
          for (let i = list.length - 1; i >= 0; i -= 1) {
            if (list[i].status === 'running') {
              idx = i;
              break;
            }
          }
          if (idx === -1) {
            idx = list.length - 1;
          }
        }
        if (idx >= 0) {
          list[idx] = { ...list[idx], output: (list[idx].output || '') + data.chunk };
        }
        return { ...m, _toolCalls: list };
      });
    }
  } else if (frame.event === 'tool_diff') {
    const data = parseJsonSafe<{
      tool_call_id?: string;
      path?: string;
      diff?: string;
    }>(frame.data);
    if (data?.diff) {
      updateAssistant((m) => {
        const list = [...(m._toolCalls || [])];
        const idx = data.tool_call_id
          ? list.findIndex((t) => t.id === data.tool_call_id)
          : list.length - 1;
        if (idx >= 0) {
          list[idx] = { ...list[idx], diff: data.diff, diffPath: data.path };
        }
        return { ...m, _toolCalls: list };
      });
    }
  } else if (frame.event === 'approval_request') {
    const data = parseJsonSafe<ApprovalRequestData>(frame.data);
    if (data?.request_id) {
      setPendingApproval(data);
    }
  } else if (frame.event === 'memory_context') {
    const data = parseJsonSafe<{ items?: MemoryRefItem[] }>(frame.data);
    if (Array.isArray(data?.items) && data.items.length > 0) {
      updateAssistant((m) => ({ ...m, _memoryRefs: data.items }));
    }
  } else if (frame.event === 'done') {
    const stats = parseJsonSafe<MessageStats>(frame.data);
    updateAssistant((m) => ({
      ...m,
      _streaming: false,
      _stats: stats ?? m._stats,
    }));
    setPendingApproval(null);
    onSessionUpdated();
  } else if (frame.event === 'error') {
    const errObj = parseJsonSafe<{ message?: string }>(frame.data);
    setError(errObj?.message || frame.data || 'AI request failed');
    setPendingApproval(null);
    setMessages((prev) =>
      prev.filter(
        (m) =>
          m._clientKey !== assistantKey ||
          Boolean(m.content) ||
          Boolean(m.thinking_content) ||
          Boolean(m._toolCalls?.length),
      ),
    );
  }
}
