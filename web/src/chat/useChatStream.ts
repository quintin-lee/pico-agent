import { useEffect, useRef, useState, type RefObject } from 'react';
import { api, chatStream } from '../api/client';
import type {
  MemoryRefItem,
  Message,
  MessageStats,
  Paginated,
  Session,
  ToolCallRecord,
} from '../api/types';
import type { ApprovalRequestData } from '../coding/components/ApprovalCard';
import {
  hydrateMessage,
  nextLocalKey,
  parseEventId,
  parseJsonSafe,
} from './chatUtils';

interface UseChatStreamOptions {
  sessionId: number | null;
  externalMessages: Message[];
  selectedModel: string;
  selectedProvider: string;
  selectedRunnerId: string;
  enableThinking: boolean;
  messagesWrapRef: RefObject<HTMLDivElement | null>;
  stickToBottomRef: RefObject<boolean>;
  onSessionCreated: (session: Session) => void;
  onSessionUpdated: () => void;
  onMessagesHydrated: (sessionId: number, lastId: number) => void;
  onSessionReset: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function useChatStream({
  sessionId,
  externalMessages,
  selectedModel,
  selectedProvider,
  selectedRunnerId,
  enableThinking,
  messagesWrapRef,
  stickToBottomRef,
  onSessionCreated,
  onSessionUpdated,
  onMessagesHydrated,
  onSessionReset,
  onToast,
}: UseChatStreamOptions) {
  const [messages, setMessages] = useState<Message[]>([]);
  const [loadingHistory, setLoadingHistory] = useState(false);
  const [loadingMore, setLoadingMore] = useState(false);
  const [page, setPage] = useState(1);
  const [total, setTotal] = useState(0);
  const [error, setError] = useState('');
  const [streaming, setStreaming] = useState(false);
  const [pendingApproval, setPendingApproval] = useState<ApprovalRequestData | null>(null);

  const abortRef = useRef<AbortController | null>(null);
  const activeSessionRef = useRef<number | null>(sessionId);
  const skipHydrateIdRef = useRef<number | null>(null);

  useEffect(() => {
    activeSessionRef.current = sessionId;
  }, [sessionId]);

  // Load history when session changes (and abort any in-flight stream).
  useEffect(() => {
    abortRef.current?.abort();
    abortRef.current = null;
    setStreaming(false);
    setError('');
    setPendingApproval(null);
    onSessionReset();

    if (!sessionId) {
      setMessages([]);
      setPage(1);
      setTotal(0);
      setLoadingHistory(false);
      return;
    }

    // If this session was just created locally by send(), avoid wiping optimistic stream state.
    if (skipHydrateIdRef.current === sessionId) {
      skipHydrateIdRef.current = null;
      return;
    }

    let alive = true;
    setMessages([]);
    setPage(1);
    setTotal(0);
    setLoadingHistory(true);
    stickToBottomRef.current = true;

    api<Paginated<Message>>(`/api/ai/sessions/${sessionId}/messages?page=1&page_size=100`)
      .then((res) => {
        if (!alive) return;
        const list = Array.isArray(res?.list) ? res.list.map(hydrateMessage) : [];
        setMessages(list);
        setTotal(typeof res?.total === 'number' ? res.total : list.length);
        setPage(1);
        const maxId = list.reduce((acc, m) => (m.id > acc ? m.id : acc), 0);
        if (maxId > 0) {
          onMessagesHydrated(sessionId, maxId);
        }
      })
      .catch((err) => {
        if (!alive) return;
        setError(err instanceof Error ? err.message : String(err));
      })
      .finally(() => {
        if (alive) setLoadingHistory(false);
      });

    return () => {
      alive = false;
    };
  }, [sessionId]);

  // Cleanup on unmount.
  useEffect(() => {
    return () => {
      abortRef.current?.abort();
    };
  }, []);

  // Merge polled messages from another client, deduping by real DB id.
  useEffect(() => {
    if (!sessionId || externalMessages.length === 0) return;
    setMessages((prev) => {
      const known = new Set(prev.filter((m) => m.id > 0).map((m) => m.id));
      const additions = externalMessages
        .filter((m) => m.session_id === sessionId && m.id > 0 && !known.has(m.id))
        .map(hydrateMessage);
      if (additions.length === 0) return prev;
      const merged = [...prev, ...additions];
      return merged.sort((a, b) => {
        const aPending = a.id <= 0;
        const bPending = b.id <= 0;
        if (aPending && bPending) return 0;
        if (aPending) return 1;
        if (bPending) return -1;
        return a.id - b.id;
      });
    });
  }, [externalMessages, sessionId]);

  async function loadOlderMessages() {
    if (!sessionId || loadingMore || messages.length >= total) return;
    const el = messagesWrapRef.current;
    const prevHeight = el?.scrollHeight ?? 0;
    const nextPage = page + 1;
    setLoadingMore(true);
    try {
      const res = await api<Paginated<Message>>(
        `/api/ai/sessions/${sessionId}/messages?page=${nextPage}&page_size=100`,
      );
      const older = Array.isArray(res?.list) ? res.list.map(hydrateMessage) : [];
      setPage(nextPage);
      setTotal(typeof res?.total === 'number' ? res.total : total);
      setMessages((prev) => {
        const known = new Set(prev.filter((m) => m.id > 0).map((m) => m.id));
        const filtered = older.filter((m) => m.id <= 0 || !known.has(m.id));
        return filtered.length > 0 ? [...filtered, ...prev] : prev;
      });
      requestAnimationFrame(() => {
        if (el) {
          el.scrollTop = el.scrollHeight - prevHeight;
        }
      });
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to load history messages');
    } finally {
      setLoadingMore(false);
    }
  }

  function stopStreaming() {
    abortRef.current?.abort();
  }

  async function runStream(opts: {
    content: string;
    images?: string[];
    regenerate?: boolean;
    truncateFromId?: number;
  }) {
    const content = opts.content.trim();
    if (!content && !(opts.images && opts.images.length > 0)) return;
    if (streaming) return;

    setError('');
    setStreaming(true);
    stickToBottomRef.current = true;

    let targetSessionId = activeSessionRef.current;

    // Lazily create a session when sending from the empty welcome view.
    if (!targetSessionId) {
      try {
        const title = (content || 'Image analysis').slice(0, 30);
        const created = await api<{ id: number }>('/api/ai/sessions', {
          method: 'POST',
          body: JSON.stringify({
            title,
            model: selectedModel || undefined,
            provider: selectedProvider || undefined,
          }),
        });
        if (activeSessionRef.current !== null) {
          setStreaming(false);
          return;
        }
        targetSessionId = created.id;
        skipHydrateIdRef.current = created.id;
        activeSessionRef.current = created.id;
        onSessionCreated({
          id: created.id,
          user_id: 0,
          title,
          model: selectedModel,
          provider: selectedProvider,
          created_at: new Date().toISOString().replace('T', ' ').slice(0, 19),
          updated_at: new Date().toISOString().replace('T', ' ').slice(0, 19),
        });
      } catch (err) {
        setError(err instanceof Error ? err.message : String(err));
        setStreaming(false);
        return;
      }
    }

    const userKey = nextLocalKey('local-u');
    const assistantKey = nextLocalKey('local-a');
    const tempUserId = -Date.now();
    const tempAssistantId = -(Date.now() + 1);

    setMessages((prev) => {
      let base = prev;
      if (opts.regenerate) {
        const last = base[base.length - 1];
        if (last && last.role === 'assistant') {
          base = base.slice(0, -1);
        }
      } else if (opts.truncateFromId && opts.truncateFromId > 0) {
        const idx = base.findIndex((m) => m.id === opts.truncateFromId);
        if (idx >= 0) base = base.slice(0, idx);
      }

      const additions: Message[] = [];
      if (!opts.regenerate) {
        additions.push({
          id: tempUserId,
          session_id: targetSessionId!,
          role: 'user',
          content: content || 'Please analyze the content of this image and provide a description.',
          created_at: '',
          _clientKey: userKey,
        });
      }
      additions.push({
        id: tempAssistantId,
        session_id: targetSessionId!,
        role: 'assistant',
        content: '',
        thinking_content: '',
        model: selectedModel || undefined,
        created_at: '',
        _clientKey: assistantKey,
        _toolCalls: [],
        _memoryRefs: undefined,
        _streaming: true,
      });
      return [...base, ...additions];
    });

    const controller = new AbortController();
    abortRef.current = controller;

    const payload: Record<string, unknown> = {
      session_id: targetSessionId,
      content: content || 'Please analyze the content of this image and provide a description.',
      enable_thinking: enableThinking,
    };
    if (selectedModel) payload.model = selectedModel;
    if (selectedProvider) payload.provider = selectedProvider;
    if (selectedRunnerId) payload.runner_id = selectedRunnerId;
    if (opts.images && opts.images.length > 0) payload.images = opts.images;
    if (opts.regenerate) payload.regenerate = true;
    if (opts.truncateFromId && opts.truncateFromId > 0) {
      payload.truncate_from_id = opts.truncateFromId;
    }

    const updateAssistant = (updater: (m: Message) => Message) => {
      setMessages((prev) =>
        prev.map((m) => (m._clientKey === assistantKey ? updater(m) : m)),
      );
    };

    try {
      for await (const frame of chatStream(payload, controller.signal)) {
        if (activeSessionRef.current !== targetSessionId) break;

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
          setMessages((prev) =>
            prev.filter(
              (m) =>
                m._clientKey !== assistantKey ||
                Boolean(m.content) ||
                Boolean(m.thinking_content),
            ),
          );
        }
      }
      updateAssistant((m) => ({ ...m, _streaming: false }));
    } catch (err) {
      if (err instanceof DOMException && err.name === 'AbortError') {
        updateAssistant((m) => ({ ...m, _streaming: false }));
      } else {
        setError(err instanceof Error ? err.message : String(err));
        setMessages((prev) =>
          prev.filter(
            (m) =>
              m._clientKey !== assistantKey ||
              Boolean(m.content) ||
              Boolean(m.thinking_content),
          ),
        );
      }
    } finally {
      if (abortRef.current === controller) {
        abortRef.current = null;
      }
      setStreaming(false);
    }
  }

  return {
    messages,
    loadingHistory,
    loadingMore,
    total,
    error,
    setError,
    streaming,
    pendingApproval,
    setPendingApproval,
    loadOlderMessages,
    stopStreaming,
    runStream,
  };
}
