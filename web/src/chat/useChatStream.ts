import { useEffect, useRef, useState, type RefObject } from 'react';
import { api, chatStream } from '../api/client';
import type { Message, Paginated, Session } from '../api/types';
import type { ApprovalRequestData } from '../coding/components/ApprovalCard';
import { hydrateMessage, nextLocalKey } from './chatUtils';
import { applyChatStreamFrame } from './useChatStreamEvents';

interface UseChatStreamOptions {
  sessionId: number | null;
  externalMessages: Message[];
  onExternalConsumed?: () => void;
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
  onExternalConsumed,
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
  const streamingRef = useRef(false);
  const messagesRef = useRef<Message[]>([]);

  useEffect(() => {
    messagesRef.current = messages;
  }, [messages]);

  useEffect(() => {
    activeSessionRef.current = sessionId;
  }, [sessionId]);

  // Load history when session changes (and abort any in-flight stream).
  useEffect(() => {
    // If this session was just created locally by send(), avoid aborting/wiping optimistic stream state.
    if (sessionId && skipHydrateIdRef.current === sessionId) {
      skipHydrateIdRef.current = null;
      return;
    }

    abortRef.current?.abort();
    abortRef.current = null;
    streamingRef.current = false;
    setStreaming(false);
    /* An in-flight loadOlderMessages from the previous session becomes invalid:
     * its finally block skips setLoadingMore when the session switched, so
     * reset it here or "load more" stays permanently disabled in the new one. */
    setLoadingMore(false);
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
        onMessagesHydrated(sessionId, maxId);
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

  // Merge polled messages from another client, deduping by real DB id, then clear the batch.
  useEffect(() => {
    if (!sessionId || externalMessages.length === 0) return;
    const known = new Set(messagesRef.current.filter((m) => m.id > 0).map((m) => m.id));
    const additions = externalMessages
      .filter((m) => m.session_id === sessionId && m.id > 0 && !known.has(m.id))
      .map(hydrateMessage);
    if (additions.length > 0) {
      /* Track the actually-merged count inside the updater so `total` stays
       * consistent when messagesRef lags behind prev (multiple external
       * batches in one tick would otherwise double-count). */
      let mergedCount = 0;
      setMessages((prev) => {
        const curKnown = new Set(prev.filter((m) => m.id > 0).map((m) => m.id));
        const fresh = additions.filter((m) => !curKnown.has(m.id));
        if (fresh.length === 0) return prev;
        mergedCount = fresh.length;
        return [...prev, ...fresh].sort((a, b) => {
          const aPending = a.id <= 0;
          const bPending = b.id <= 0;
          if (aPending && bPending) return 0;
          if (aPending) return 1;
          if (bPending) return -1;
          return a.id - b.id;
        });
      });
      setTotal((t) => t + mergedCount);
    }
    onExternalConsumed?.();
  }, [externalMessages, sessionId, onExternalConsumed]);

  async function loadOlderMessages() {
    if (!sessionId || loadingMore || messages.length >= total) return;
    const reqSessionId = sessionId;
    const el = messagesWrapRef.current;
    const prevHeight = el?.scrollHeight ?? 0;
    const nextPage = page + 1;
    setLoadingMore(true);
    try {
      const res = await api<Paginated<Message>>(
        `/api/ai/sessions/${reqSessionId}/messages?page=${nextPage}&page_size=100`,
      );
      if (activeSessionRef.current !== reqSessionId) return;
      const older = Array.isArray(res?.list) ? res.list.map(hydrateMessage) : [];
      setPage(nextPage);
      setTotal(typeof res?.total === 'number' ? res.total : total);
      setMessages((prev) => {
        const known = new Set(prev.filter((m) => m.id > 0).map((m) => m.id));
        const filtered = older.filter((m) => m.id <= 0 || !known.has(m.id));
        return filtered.length > 0 ? [...filtered, ...prev] : prev;
      });
      requestAnimationFrame(() => {
        if (el && activeSessionRef.current === reqSessionId) {
          el.scrollTop = el.scrollHeight - prevHeight;
        }
      });
    } catch (err) {
      if (activeSessionRef.current === reqSessionId) {
        onToast('error', err instanceof Error ? err.message : 'Failed to load history messages');
      }
    } finally {
      if (activeSessionRef.current === reqSessionId) {
        setLoadingMore(false);
      }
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
    onStreamStarted?: () => void;
  }) {
    const content = opts.content.trim();
    if (!content && !(opts.images && opts.images.length > 0)) return;
    if (streamingRef.current) return;

    streamingRef.current = true;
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
          streamingRef.current = false;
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
        streamingRef.current = false;
        setStreaming(false);
        return;
      }
    }

    const userKey = nextLocalKey('local-u');
    const assistantKey = nextLocalKey('local-a');
    const tempUserId = -Date.now();
    const tempAssistantId = -(Date.now() + 1);

    if (opts.regenerate || (opts.truncateFromId && opts.truncateFromId > 0)) {
      onExternalConsumed?.();
    }
    const addedCount = opts.regenerate ? 1 : 2;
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
    if (!opts.truncateFromId) {
      setTotal((t) => t + (opts.regenerate ? 0 : addedCount));
    }
    opts.onStreamStarted?.();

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
        applyChatStreamFrame(frame, {
          targetSessionId,
          userKey,
          assistantKey,
          updateAssistant,
          setMessages,
          setError,
          setPendingApproval,
          onMessagesHydrated,
          onSessionUpdated,
        });
      }
      updateAssistant((m) => ({ ...m, _streaming: false }));
    } catch (err) {
      if (activeSessionRef.current === targetSessionId) {
        if (err instanceof DOMException && err.name === 'AbortError') {
          updateAssistant((m) => ({ ...m, _streaming: false }));
        } else {
          setError(err instanceof Error ? err.message : String(err));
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
    } finally {
      if (abortRef.current === controller) {
        abortRef.current = null;
        streamingRef.current = false;
        setPendingApproval(null);
        setStreaming(false);
      }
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
