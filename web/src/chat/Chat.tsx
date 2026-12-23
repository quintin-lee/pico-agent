import {
  useEffect,
  useRef,
  useState,
  type ClipboardEvent,
  type DragEvent,
} from 'react';
import { api, chatStream, listRunners, respondApproval } from '../api/client';
import type {
  MemoryRefItem,
  Message,
  MessageStats,
  Paginated,
  ProviderModels,
  RunnerInfo,
  Session,
  ToolCallRecord,
} from '../api/types';
import {
  ApprovalCard,
  type ApprovalDecision,
  type ApprovalRequestData,
} from '../coding/ApprovalCard';
import { DiffViewer } from '../coding/DiffViewer';
import { copyText } from '../platform';
import { Markdown } from './Markdown';

interface Props {
  session: Session | null;
  externalMessages: Message[];
  providers: ProviderModels[];
  defaultProvider: string;
  defaultModel: string;
  onSessionCreated: (session: Session) => void;
  onSessionUpdated: () => void;
  onMessagesHydrated: (sessionId: number, lastId: number) => void;
  onToggleSidebar: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

const MAX_IMAGES = 3;
const MAX_IMAGE_BYTES = 10 * 1024 * 1024;
const ALLOWED_IMAGE_TYPES = new Set(['image/png', 'image/jpeg', 'image/webp', 'image/gif']);

let localKeySeq = 1;

function nextLocalKey(prefix: string): string {
  return `${prefix}-${localKeySeq++}`;
}

function parseJsonSafe<T>(raw?: string): T | undefined {
  if (!raw || !raw.trim()) return undefined;
  try {
    return JSON.parse(raw) as T;
  } catch {
    return undefined;
  }
}

function parseEventId(data: string): number {
  const parsed = parseJsonSafe<{ id?: string | number }>(data);
  if (parsed && parsed.id !== undefined) {
    const n = Number(parsed.id);
    if (Number.isFinite(n) && n > 0) return n;
  }
  const direct = Number(data.trim());
  return Number.isFinite(direct) && direct > 0 ? direct : 0;
}

function formatPrettyJson(raw?: string): string {
  if (!raw) return '';
  const trimmed = raw.trim();
  if (!trimmed) return '';
  try {
    return JSON.stringify(JSON.parse(trimmed), null, 2);
  } catch {
    return raw;
  }
}

const TOOL_SUMMARY_KEYS = ['path', 'file_path', 'command', 'pattern', 'query', 'task', 'url', 'role'];

function summarizeToolArgs(raw?: string): string {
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

function hydrateMessage(m: Message): Message {
  const rawTools =
    m._toolCalls ?? parseJsonSafe<ToolCallRecord[]>(m.tool_calls);
  const toolCalls = Array.isArray(rawTools)
    ? rawTools.map((tc, idx) => ({
        id: tc.id || `tool-${m.id}-${idx}`,
        name: tc.name || 'tool',
        arguments:
          typeof tc.arguments === 'string'
            ? tc.arguments
            : JSON.stringify(tc.arguments ?? {}),
        result:
          tc.result === undefined
            ? undefined
            : typeof tc.result === 'string'
              ? tc.result
              : JSON.stringify(tc.result),
        status: tc.status ?? 'done',
      }))
    : undefined;

  const rawMem = m._memoryRefs ?? parseJsonSafe<MemoryRefItem[]>(m.memory_refs);
  const memoryRefs = Array.isArray(rawMem) && rawMem.length > 0 ? rawMem : undefined;

  return {
    ...m,
    _clientKey: m._clientKey || (m.id > 0 ? `db-${m.id}` : nextLocalKey('msg')),
    _toolCalls: toolCalls && toolCalls.length > 0 ? toolCalls : undefined,
    _memoryRefs: memoryRefs,
  };
}

function readImageAsDataUrl(file: File): Promise<string> {
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => {
      if (typeof reader.result === 'string') resolve(reader.result);
      else reject(new Error('读取图片失败'));
    };
    reader.onerror = () => reject(new Error('读取图片失败'));
    reader.readAsDataURL(file);
  });
}

function encodeModelChoice(provider: string, model: string): string {
  return `${provider}::${model}`;
}

function decodeModelChoice(val: string): { provider: string; model: string } {
  const idx = val.indexOf('::');
  if (idx === -1) return { provider: '', model: val };
  return { provider: val.slice(0, idx), model: val.slice(idx + 2) };
}

function exportSessionMarkdown(title: string, messages: Message[]) {
  const lines: string[] = [`# ${title || '新对话'}`, ''];
  for (const m of messages) {
    lines.push(m.role === 'user' ? '## 我' : `## 助手${m.model ? ` (${m.model})` : ''}`);
    lines.push('');
    if (m.thinking_content) {
      lines.push('<details><summary>思考过程</summary>', '', m.thinking_content, '', '</details>', '');
    }
    lines.push(m.content || '', '');
  }
  const blob = new Blob([lines.join('\n')], { type: 'text/markdown;charset=utf-8' });
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  const safeName = (title || 'pico-agent-chat').replace(/[\\/:*?"<>|]/g, '_').slice(0, 60);
  a.href = url;
  a.download = `${safeName}.md`;
  document.body.appendChild(a);
  a.click();
  document.body.removeChild(a);
  URL.revokeObjectURL(url);
}

export function Chat({
  session,
  externalMessages,
  providers,
  defaultProvider,
  defaultModel,
  onSessionCreated,
  onSessionUpdated,
  onMessagesHydrated,
  onToggleSidebar,
  onToast,
}: Props) {
  const sessionId = session?.id ?? null;

  const [messages, setMessages] = useState<Message[]>([]);
  const [loadingHistory, setLoadingHistory] = useState(false);
  const [loadingMore, setLoadingMore] = useState(false);
  const [page, setPage] = useState(1);
  const [total, setTotal] = useState(0);

  const [input, setInput] = useState('');
  const [images, setImages] = useState<string[]>([]);
  const [enableThinking, setEnableThinking] = useState(false);
  const [selectedProvider, setSelectedProvider] = useState(defaultProvider);
  const [selectedModel, setSelectedModel] = useState(defaultModel);
  const [error, setError] = useState('');
  const [streaming, setStreaming] = useState(false);
  const [dragOver, setDragOver] = useState(false);
  const [showScrollBtn, setShowScrollBtn] = useState(false);
  const [editingMsgId, setEditingMsgId] = useState<number | null>(null);
  const [editingContent, setEditingContent] = useState('');
  const [copiedKey, setCopiedKey] = useState<string | null>(null);
  const [runners, setRunners] = useState<RunnerInfo[]>([]);
  const [selectedRunnerId, setSelectedRunnerId] = useState('');
  const [pendingApproval, setPendingApproval] = useState<ApprovalRequestData | null>(null);
  const [approvalBusy, setApprovalBusy] = useState(false);

  const refreshRunners = async () => {
    try {
      const list = await listRunners();
      const online = Array.isArray(list) ? list.filter((r) => r.online) : [];
      setRunners(online);
      setSelectedRunnerId((prev) =>
        prev && online.some((r) => r.runner_id === prev) ? prev : '',
      );
    } catch {
      // Ignore transient runner fetch errors.
    }
  };

  useEffect(() => {
    void refreshRunners();
  }, []);

  const abortRef = useRef<AbortController | null>(null);
  const activeSessionRef = useRef<number | null>(sessionId);
  const skipHydrateIdRef = useRef<number | null>(null);
  const messagesWrapRef = useRef<HTMLDivElement>(null);
  const textareaRef = useRef<HTMLTextAreaElement>(null);
  const fileInputRef = useRef<HTMLInputElement>(null);
  const stickToBottomRef = useRef(true);

  useEffect(() => {
    activeSessionRef.current = sessionId;
  }, [sessionId]);

  // Sync selected model with session or global defaults.
  useEffect(() => {
    if (session?.model) {
      setSelectedModel(session.model);
      setSelectedProvider(session.provider || defaultProvider);
    } else {
      setSelectedModel(defaultModel);
      setSelectedProvider(defaultProvider);
    }
  }, [session?.id, session?.model, session?.provider, defaultModel, defaultProvider]);

  // Load history when session changes (and abort any in-flight stream).
  useEffect(() => {
    abortRef.current?.abort();
    abortRef.current = null;
    setStreaming(false);
    setError('');
    setEditingMsgId(null);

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

  // Smart auto-scroll to bottom when sticky.
  useEffect(() => {
    if (stickToBottomRef.current && messagesWrapRef.current) {
      const el = messagesWrapRef.current;
      el.scrollTop = el.scrollHeight;
    }
  }, [messages]);

  // Auto-resize composer textarea.
  useEffect(() => {
    const el = textareaRef.current;
    if (!el) return;
    el.style.height = 'auto';
    el.style.height = `${Math.min(el.scrollHeight, 180)}px`;
  }, [input]);

  function handleMessagesScroll() {
    const el = messagesWrapRef.current;
    if (!el) return;
    const distance = el.scrollHeight - el.scrollTop - el.clientHeight;
    const sticky = distance < 120;
    stickToBottomRef.current = sticky;
    setShowScrollBtn(!sticky);
  }

  function scrollToBottom() {
    const el = messagesWrapRef.current;
    if (!el) return;
    stickToBottomRef.current = true;
    el.scrollTo({ top: el.scrollHeight, behavior: 'smooth' });
    setShowScrollBtn(false);
  }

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
      onToast('error', err instanceof Error ? err.message : '加载历史消息失败');
    } finally {
      setLoadingMore(false);
    }
  }

  async function handleModelChange(val: string) {
    const { provider, model } = decodeModelChoice(val);
    setSelectedProvider(provider);
    setSelectedModel(model);
    if (sessionId && model) {
      try {
        await api(`/api/ai/sessions/${sessionId}`, {
          method: 'PUT',
          body: JSON.stringify({ model }),
        });
        onSessionUpdated();
      } catch (err) {
        onToast('error', err instanceof Error ? err.message : '切换模型失败');
      }
    }
  }

  async function attachFiles(files: FileList | File[]) {
    const list = Array.from(files);
    const remaining = MAX_IMAGES - images.length;
    if (remaining <= 0) {
      onToast('error', `单次最多附加 ${MAX_IMAGES} 张图片`);
      return;
    }
    const next: string[] = [];
    for (const file of list.slice(0, remaining)) {
      if (!ALLOWED_IMAGE_TYPES.has(file.type)) {
        onToast('error', `不支持的图片格式：${file.name || file.type}`);
        continue;
      }
      if (file.size > MAX_IMAGE_BYTES) {
        onToast('error', `图片超过 10MB 限制：${file.name}`);
        continue;
      }
      try {
        const dataUrl = await readImageAsDataUrl(file);
        next.push(dataUrl);
      } catch {
        onToast('error', `读取图片失败：${file.name}`);
      }
    }
    if (next.length > 0) {
      setImages((prev) => [...prev, ...next].slice(0, MAX_IMAGES));
    }
  }

  function handlePaste(e: ClipboardEvent<HTMLTextAreaElement>) {
    const files: File[] = [];
    for (const item of Array.from(e.clipboardData.items)) {
      if (item.kind === 'file' && item.type.startsWith('image/')) {
        const f = item.getAsFile();
        if (f) files.push(f);
      }
    }
    if (files.length > 0) {
      void attachFiles(files);
    }
  }

  function handleDrop(e: DragEvent<HTMLDivElement>) {
    e.preventDefault();
    setDragOver(false);
    const files = Array.from(e.dataTransfer.files).filter((f) => f.type.startsWith('image/'));
    if (files.length > 0) {
      void attachFiles(files);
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
        const title = (content || '图片分析').slice(0, 30);
        const created = await api<{ id: number }>('/api/ai/sessions', {
          method: 'POST',
          body: JSON.stringify({
            title,
            model: selectedModel || undefined,
            provider: selectedProvider || undefined,
          }),
        });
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
          content: content || '请分析这张图片的内容并给出说明。',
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
      content: content || '请分析这张图片的内容并给出说明。',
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
              const idx = data.tool_call_id
                ? list.findIndex((t) => t.id === data.tool_call_id)
                : list.length - 1;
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
          setError(errObj?.message || frame.data || 'AI 请求失败');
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

  async function handleSend() {
    if (streaming) return;
    if (!input.trim() && images.length === 0) return;
    const text = input;
    const attached = images;
    setInput('');
    setImages([]);
    await runStream({ content: text, images: attached });
  }

  async function handleRegenerate() {
    if (streaming) return;
    const lastUser = [...messages].reverse().find((m) => m.role === 'user');
    if (!lastUser?.content?.trim()) {
      onToast('error', '未找到可用于重新生成的用户消息');
      return;
    }
    await runStream({ content: lastUser.content, regenerate: true });
  }

  async function commitEditResend(msg: Message) {
    const text = editingContent.trim();
    if (!text || msg.id <= 0) return;
    setEditingMsgId(null);
    setEditingContent('');
    await runStream({ content: text, truncateFromId: msg.id });
  }

  async function handleCopyMessage(key: string, text: string) {
    const ok = await copyText(text);
    if (ok) {
      setCopiedKey(key);
      window.setTimeout(() => setCopiedKey((cur) => (cur === key ? null : cur)), 1600);
    }
  }

  const currentChoice = selectedModel
    ? encodeModelChoice(selectedProvider || defaultProvider, selectedModel)
    : '';
  const hasCurrentInList = providers.some((p) =>
    p.models.some((m) => encodeModelChoice(p.provider_id, m) === currentChoice),
  );
  const lastAssistantKey = [...messages]
    .reverse()
    .find((m) => m.role === 'assistant')?._clientKey;

  return (
    <section
      className={`chat ${dragOver ? 'drag-over' : ''}`}
      onDragOver={(e) => {
        e.preventDefault();
        setDragOver(true);
      }}
      onDragLeave={() => setDragOver(false)}
      onDrop={handleDrop}
    >
      <header className="chat-header">
        <div className="chat-header-left">
          <button
            type="button"
            className="icon-btn"
            onClick={onToggleSidebar}
            aria-label="切换侧栏"
            title="切换侧栏 (Ctrl+B)"
          >
            ☰
          </button>
          <h2 className="chat-title">{session?.title || '新对话'}</h2>
        </div>

        <div className="chat-header-right">
          {(providers.length > 0 || selectedModel) && (
            <select
              className="model-select"
              value={currentChoice}
              onChange={(e) => void handleModelChange(e.target.value)}
              aria-label="选择模型"
            >
              {!hasCurrentInList && selectedModel && (
                <option value={currentChoice}>{selectedModel}</option>
              )}
              {providers.map((p) => (
                <optgroup key={p.provider_id} label={p.provider_name || p.provider_id}>
                  {p.models.map((m) => {
                    const val = encodeModelChoice(p.provider_id, m);
                    return (
                      <option key={val} value={val}>
                        {m}
                      </option>
                    );
                  })}
                </optgroup>
              ))}
            </select>
          )}
          {messages.length > 0 && (
            <button
              type="button"
              className="btn-secondary btn-sm"
              onClick={() => exportSessionMarkdown(session?.title || '新对话', messages)}
              title="导出为 Markdown"
            >
              导出
            </button>
          )}
        </div>
      </header>

      <div className="runner-bar">
        <span className="muted">本地执行器:</span>
        <select
          aria-label="选择本地 Runner"
          value={selectedRunnerId}
          onChange={(e) => setSelectedRunnerId(e.target.value)}
        >
          <option value="">无（仅云端对话）</option>
          {runners.map((r) => (
            <option key={r.runner_id} value={r.runner_id}>
              {r.name} · {r.workspace_root} ({r.sandbox_mode})
            </option>
          ))}
        </select>
        <button
          type="button"
          className="btn-secondary btn-sm"
          onClick={() => void refreshRunners()}
        >
          刷新
        </button>
      </div>

      <div
        className="messages-wrap"
        ref={messagesWrapRef}
        onScroll={handleMessagesScroll}
      >
        <div className="messages-inner">
          {loadingHistory ? (
            <div className="chat-center-hint">正在加载对话历史...</div>
          ) : messages.length === 0 ? (
            <div className="welcome-view">
              <div className="welcome-icon" aria-hidden="true">
                <svg viewBox="0 0 64 64" width="44" height="44">
                  <defs>
                    <linearGradient id="wel-bg" x1="0" y1="0" x2="1" y2="1">
                      <stop offset="0%" stopColor="#4f46e5" />
                      <stop offset="100%" stopColor="#2563eb" />
                    </linearGradient>
                  </defs>
                  <rect x="2" y="2" width="60" height="60" rx="16" fill="url(#wel-bg)" />
                  <path
                    d="M32 13l4.6 13.4L50 31l-13.4 4.6L32 49l-4.6-13.4L14 31l13.4-4.6L32 13z"
                    fill="#fff"
                  />
                  <circle cx="46" cy="18" r="3" fill="#c7d2fe" />
                </svg>
              </div>
              <h3>有什么可以帮你？</h3>
              <p className="muted">支持多轮对话、深度思考、工具调用、图片识别与 Web / 桌面端实时同步</p>
              <div className="quick-prompts">
                {[
                  '帮我总结一段技术方案的关键风险',
                  '写一个 Rust 异步超时重试示例',
                  '检查我当前的任务思路有什么遗漏',
                ].map((prompt) => (
                  <button
                    key={prompt}
                    type="button"
                    className="prompt-chip"
                    onClick={() => {
                      setInput(prompt);
                      textareaRef.current?.focus();
                    }}
                  >
                    {prompt}
                  </button>
                ))}
              </div>
            </div>
          ) : (
            <>
              {messages.length < total && (
                <div className="load-more-wrap">
                  <button
                    type="button"
                    className="btn-secondary btn-sm"
                    disabled={loadingMore}
                    onClick={() => void loadOlderMessages()}
                  >
                    {loadingMore
                      ? '加载中...'
                      : `加载更早消息（还有 ${total - messages.length} 条）`}
                  </button>
                </div>
              )}

              {messages.map((m) => {
                const key = m._clientKey || `db-${m.id}`;
                const isUser = m.role === 'user';
                const isEditing = editingMsgId === m.id && m.id > 0;
                const isLastAssistant = !isUser && key === lastAssistantKey;
                const hasThinking = Boolean(m.thinking_content?.trim());
                const hasTools = Boolean(m._toolCalls && m._toolCalls.length > 0);
                const hasMemories = Boolean(m._memoryRefs && m._memoryRefs.length > 0);

                return (
                  <article key={key} className={`msg-row ${isUser ? 'msg-user' : 'msg-assistant'}`}>
                    <div className="msg-bubble">
                      {isEditing ? (
                        <div className="edit-box">
                          <textarea
                            value={editingContent}
                            rows={3}
                            autoFocus
                            onChange={(e) => setEditingContent(e.target.value)}
                            onKeyDown={(e) => {
                              if (
                                e.key === 'Enter' &&
                                !e.shiftKey &&
                                !e.nativeEvent.isComposing
                              ) {
                                e.preventDefault();
                                void commitEditResend(m);
                              } else if (e.key === 'Escape') {
                                setEditingMsgId(null);
                              }
                            }}
                          />
                          <div className="edit-actions">
                            <button
                              type="button"
                              className="btn-primary btn-sm"
                              onClick={() => void commitEditResend(m)}
                            >
                              保存并重发
                            </button>
                            <button
                              type="button"
                              className="btn-secondary btn-sm"
                              onClick={() => setEditingMsgId(null)}
                            >
                              取消
                            </button>
                          </div>
                        </div>
                      ) : (
                        <>
                          {!isUser && hasThinking && (
                            <details className="thinking-box">
                              <summary>
                                {m._streaming && !m.content ? '正在思考...' : '思考过程'}
                              </summary>
                              <div className="thinking-body">{m.thinking_content}</div>
                            </details>
                          )}

                          {!isUser && hasTools && (
                            <div className="tool-calls-list">
                              {m._toolCalls!.map((tc) => {
                                const argSummary = summarizeToolArgs(tc.arguments);
                                const hasArgs = Boolean(tc.arguments && tc.arguments.trim() !== '{}');
                                return (
                                  <details key={tc.id} className="tool-card">
                                    <summary>
                                      <span
                                        className={`tool-state ${tc.status === 'running' ? 'running' : 'done'}`}
                                      >
                                        {tc.status === 'running' ? '⟳' : '✓'}
                                      </span>
                                      <span className="tool-name">{tc.name}</span>
                                      {tc.status === 'running' ? (
                                        <span className="muted">调用中</span>
                                      ) : argSummary ? (
                                        <span className="tool-arg-summary">{argSummary}</span>
                                      ) : null}
                                    </summary>
                                    <div className="tool-detail">
                                      {hasArgs && (
                                        <div>
                                          <span className="tool-label">参数</span>
                                          <pre>{formatPrettyJson(tc.arguments)}</pre>
                                        </div>
                                      )}
                                      {tc.output && (
                                        <pre className="terminal-output">{tc.output}</pre>
                                      )}
                                      {tc.diff && (
                                        <DiffViewer diff={tc.diff} title={tc.diffPath || 'Diff'} />
                                      )}
                                      {tc.result !== undefined && (
                                        <div>
                                          <span className="tool-label">结果</span>
                                          <pre>{formatPrettyJson(tc.result)}</pre>
                                        </div>
                                      )}
                                    </div>
                                  </details>
                                );
                              })}
                            </div>
                          )}

                          {!isUser && hasMemories && (
                            <details className="memory-pill-wrap">
                              <summary>引用了 {m._memoryRefs!.length} 条记忆</summary>
                              <ul className="memory-list">
                                {m._memoryRefs!.map((mem, idx) => (
                                  <li key={mem.id ?? idx}>
                                    <strong>{mem.title || mem.category || `记忆 ${idx + 1}`}</strong>
                                    {(mem.summary || mem.content) && (
                                      <p>{mem.summary || mem.content}</p>
                                    )}
                                  </li>
                                ))}
                              </ul>
                            </details>
                          )}

                          {isUser ? (
                            <div className="user-text">{m.content}</div>
                          ) : m.content ? (
                            <Markdown content={m.content} />
                          ) : m._streaming ? (
                            <div className="typing-indicator" aria-label="生成中">
                              <span />
                              <span />
                              <span />
                            </div>
                          ) : null}

                          {!m._streaming && (m.content || m.thinking_content) && (
                            <div className="msg-footer">
                              <div className="msg-meta">
                                {!isUser && m.model && <span>{m.model}</span>}
                                {!isUser && m._stats?.total_tokens ? (
                                  <span>{m._stats.total_tokens} tok</span>
                                ) : null}
                                {!isUser && m._stats?.elapsed_ms ? (
                                  <span>{(m._stats.elapsed_ms / 1000).toFixed(1)}s</span>
                                ) : null}
                              </div>
                              <div className="msg-actions">
                                <button
                                  type="button"
                                  className="msg-action-btn"
                                  onClick={() => void handleCopyMessage(key, m.content)}
                                >
                                  {copiedKey === key ? '已复制' : '复制'}
                                </button>
                                {isUser && m.id > 0 && !streaming && (
                                  <button
                                    type="button"
                                    className="msg-action-btn"
                                    onClick={() => {
                                      setEditingMsgId(m.id);
                                      setEditingContent(m.content);
                                    }}
                                  >
                                    编辑
                                  </button>
                                )}
                                {isLastAssistant && !streaming && (
                                  <button
                                    type="button"
                                    className="msg-action-btn"
                                    onClick={() => void handleRegenerate()}
                                  >
                                    重新生成
                                  </button>
                                )}
                              </div>
                            </div>
                          )}
                        </>
                      )}
                    </div>
                  </article>
                );
              })}
            </>
          )}
        </div>
      </div>

      {showScrollBtn && (
        <button
          type="button"
          className="scroll-bottom-btn"
          onClick={scrollToBottom}
          aria-label="回到底部"
        >
          ↓ 回到底部
        </button>
      )}

      <div className="composer-area">
        {pendingApproval && (
          <ApprovalCard
            request={pendingApproval}
            busy={approvalBusy}
            onRespond={(decision: ApprovalDecision, feedback: string) => {
              setApprovalBusy(true);
              void respondApproval(pendingApproval.request_id, decision, feedback)
                .then(() => setPendingApproval(null))
                .catch((err) =>
                  onToast('error', err instanceof Error ? err.message : '审批提交失败'),
                )
                .finally(() => setApprovalBusy(false));
            }}
          />
        )}

        {error && (
          <div className="composer-error">
            <span>{error}</span>
            <button type="button" className="icon-btn" onClick={() => setError('')} aria-label="关闭错误">
              ✕
            </button>
          </div>
        )}

        <div className="composer-box">
          {images.length > 0 && (
            <div className="image-previews">
              {images.map((src, idx) => (
                <div key={idx} className="image-chip">
                  <img src={src} alt={`附件 ${idx + 1}`} />
                  <button
                    type="button"
                    aria-label="移除图片"
                    onClick={() => setImages((prev) => prev.filter((_, i) => i !== idx))}
                  >
                    ✕
                  </button>
                </div>
              ))}
            </div>
          )}

          <textarea
            ref={textareaRef}
            value={input}
            rows={1}
            onChange={(e) => setInput(e.target.value)}
            onPaste={handlePaste}
            onKeyDown={(e) => {
              if (
                e.key === 'Enter' &&
                !e.shiftKey &&
                !e.nativeEvent.isComposing &&
                e.keyCode !== 229
              ) {
                e.preventDefault();
                void handleSend();
              }
            }}
            placeholder="输入消息，Enter 发送，Shift+Enter 换行，支持粘贴/拖拽图片"
          />

          <div className="composer-toolbar">
            <div className="composer-tools-left">
              <input
                ref={fileInputRef}
                type="file"
                accept="image/png,image/jpeg,image/webp,image/gif"
                multiple
                hidden
                onChange={(e) => {
                  if (e.target.files) void attachFiles(e.target.files);
                  e.target.value = '';
                }}
              />
              <button
                type="button"
                className="tool-chip"
                onClick={() => fileInputRef.current?.click()}
                title="附加图片（最多 3 张）"
              >
                🖼 图片{images.length > 0 ? ` (${images.length})` : ''}
              </button>
              <button
                type="button"
                className={`tool-chip ${enableThinking ? 'active' : ''}`}
                onClick={() => setEnableThinking((v) => !v)}
                title="切换深度思考模式"
              >
                ✦ 深度思考
              </button>
            </div>

            {streaming ? (
              <button type="button" className="btn-danger send-btn" onClick={stopStreaming}>
                ■ 停止
              </button>
            ) : (
              <button
                type="button"
                className="btn-primary send-btn"
                onClick={() => void handleSend()}
                disabled={!input.trim() && images.length === 0}
              >
                发送 ↑
              </button>
            )}
          </div>
        </div>
      </div>
    </section>
  );
}
