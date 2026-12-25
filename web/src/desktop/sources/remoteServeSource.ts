import {
  api,
  ApiError,
  chatStream,
  currentTokens,
  respondApproval as apiRespondApproval,
} from '../../api/client';
import type { Message, Paginated, Session } from '../../api/types';
import { hydrateMessage, parseJsonSafe } from '../../chat/chatUtils';
import { SyncPoller } from '../../sync/poller';
import {
  normalizeRemoteMessage,
  normalizeRemoteSession,
  REMOTE_CONNECTION_ID,
  REMOTE_SERVE_CAPABILITIES,
} from '../model/normalize';
import type {
  Connection,
  PendingApproval,
  Thread,
  ThreadMessage,
  ThreadSource,
  TurnInputPart,
} from '../model/types';

export interface RemoteSourceCallbacks {
  onStatus: (status: Connection['status']) => void;
  onSessionsReplaced: (threads: Thread[]) => void;
  onSessionsDelta: (threads: Thread[]) => void;
  onMessagesDelta: (threadId: string, messages: ThreadMessage[]) => void;
  onStreamEvent: (
    threadId: string,
    ev:
      | { kind: 'delta'; text: string }
      | { kind: 'thinking'; text: string }
      | { kind: 'tool_call'; id: string; name: string; args: string }
      | { kind: 'tool_result'; id: string; name: string; result: string }
      | { kind: 'approval'; req: Omit<PendingApproval, 'threadKey' | 'threadId'> }
      | { kind: 'error'; message: string }
      | { kind: 'done' },
  ) => void;
}

export class RemoteServeSource implements ThreadSource {
  readonly connectionId = REMOTE_CONNECTION_ID;
  readonly kind = 'remote-serve' as const;
  readonly capabilities = REMOTE_SERVE_CAPABILITIES;

  private poller: SyncPoller | null = null;
  private aborters = new Map<string, AbortController>();
  private generation = 0;

  constructor(private callbacks: RemoteSourceCallbacks) {}

  start(): void {
    this.stop();
    const gen = ++this.generation;
    if (!currentTokens()?.token) {
      this.callbacks.onStatus('auth-required');
      return;
    }
    this.callbacks.onStatus('connecting');
    const poller = new SyncPoller({
      onSessionsReplaced: (list) => {
        if (this.generation !== gen) return;
        this.callbacks.onSessionsReplaced(list.map((s) => normalizeRemoteSession(s)));
      },
      onSessionsDelta: (delta) => {
        if (this.generation !== gen) return;
        this.callbacks.onSessionsDelta(delta.map((s) => normalizeRemoteSession(s)));
      },
      onMessages: (sid, msgs) => {
        if (this.generation !== gen) return;
        this.callbacks.onMessagesDelta(
          String(sid),
          msgs.map((m) => normalizeRemoteMessage(hydrateMessage(m))),
        );
      },
      onStatus: (st) => {
        if (this.generation !== gen) return;
        if (st === 'synced') this.callbacks.onStatus('ready');
        else if (st === 'offline') {
          this.callbacks.onStatus(currentTokens()?.token ? 'offline' : 'auth-required');
        }
      },
    });
    this.poller = poller;
    poller.start();
  }

  stop(): void {
    this.generation += 1;
    this.poller?.stop();
    this.poller = null;
    for (const ac of this.aborters.values()) {
      ac.abort();
    }
    this.aborters.clear();
  }

  setActiveThread(threadId: string | null): void {
    const num = threadId ? Number(threadId) : NaN;
    this.poller?.setActiveSession(Number.isFinite(num) && num > 0 ? num : null);
  }

  private handleError(err: unknown): never {
    if (err instanceof ApiError && err.code === 401) {
      this.callbacks.onStatus('auth-required');
    }
    throw err;
  }

  async listThreads(): Promise<Thread[]> {
    if (!currentTokens()?.token) {
      this.callbacks.onStatus('auth-required');
      return [];
    }
    try {
      const page = await api<Paginated<Session>>('/api/ai/sessions?page=1&page_size=100');
      this.callbacks.onStatus('ready');
      return Array.isArray(page?.list) ? page.list.map((s) => normalizeRemoteSession(s)) : [];
    } catch (err) {
      return this.handleError(err);
    }
  }

  async readThread(threadId: string): Promise<{ thread: Thread; messages: ThreadMessage[] }> {
    const gen = this.generation;
    try {
      const [sessions, msgs] = await Promise.all([
        this.listThreads(),
        api<Paginated<Message>>(`/api/ai/sessions/${encodeURIComponent(threadId)}/messages?page=1&page_size=100`),
      ]);
      if (this.generation !== gen) {
        throw new DOMException('stale response', 'AbortError');
      }
      const list = Array.isArray(msgs?.list) ? msgs.list.map((m) => normalizeRemoteMessage(hydrateMessage(m))) : [];
      const maxId = Array.isArray(msgs?.list)
        ? msgs.list.reduce((acc, m) => (m.id > acc ? m.id : acc), 0)
        : 0;
      const numId = Number(threadId);
      if (Number.isFinite(numId) && numId > 0) {
        this.poller?.setActiveSession(numId, maxId);
      }
      const found = sessions.find((t) => t.ref.threadId === threadId);
      return {
        thread: found ?? normalizeRemoteSession({
          id: numId || 0,
          user_id: 0,
          title: 'Chat',
          model: '',
          provider: '',
          created_at: '',
          updated_at: '',
        }),
        messages: list,
      };
    } catch (err) {
      return this.handleError(err);
    }
  }

  async startThread(params: { title?: string }): Promise<Thread> {
    try {
      const title = params.title?.trim() || 'New chat';
      const created = await api<{ id: number }>('/api/ai/sessions', {
        method: 'POST',
        body: JSON.stringify({ title }),
      });
      const now = new Date().toISOString().replace('T', ' ').slice(0, 19);
      return normalizeRemoteSession({
        id: created.id,
        user_id: 0,
        title,
        model: '',
        provider: '',
        created_at: now,
        updated_at: now,
      });
    } catch (err) {
      return this.handleError(err);
    }
  }

  async renameThread(threadId: string, name: string): Promise<void> {
    try {
      await api(`/api/ai/sessions/${encodeURIComponent(threadId)}`, {
        method: 'PUT',
        body: JSON.stringify({ title: name }),
      });
    } catch (err) {
      this.handleError(err);
    }
  }

  async deleteThread(threadId: string): Promise<void> {
    this.aborters.get(threadId)?.abort();
    this.aborters.delete(threadId);
    try {
      await api(`/api/ai/sessions/${encodeURIComponent(threadId)}`, { method: 'DELETE' });
    } catch (err) {
      this.handleError(err);
    }
  }

  async sendTurn(
    threadId: string,
    input: TurnInputPart[],
    opts?: { model?: string; provider?: string },
  ): Promise<void> {
    const content = input
      .filter((p): p is { type: 'text'; text: string } => p.type === 'text')
      .map((p) => p.text)
      .join('\n')
      .trim();
    if (!content) {
      throw new Error('Remote serve chats require text input');
    }
    this.aborters.get(threadId)?.abort();
    const ac = new AbortController();
    const gen = this.generation;
    this.aborters.set(threadId, ac);
    const numId = Number(threadId);
    const payload: Record<string, unknown> = {
      session_id: Number.isFinite(numId) ? numId : threadId,
      content,
    };
    if (opts?.model) payload.model = opts.model;
    if (opts?.provider) payload.provider = opts.provider;

    try {
      for await (const frame of chatStream(payload, ac.signal)) {
        if (this.generation !== gen || ac.signal.aborted) break;
        if (frame.event === 'delta') {
          const d = parseJsonSafe<{ content?: string }>(frame.data);
          if (d?.content) this.callbacks.onStreamEvent(threadId, { kind: 'delta', text: d.content });
        } else if (frame.event === 'thinking') {
          const d = parseJsonSafe<{ content?: string }>(frame.data);
          if (d?.content) this.callbacks.onStreamEvent(threadId, { kind: 'thinking', text: d.content });
        } else if (frame.event === 'tool_call') {
          const d = parseJsonSafe<{ id?: string; name?: string; arguments?: unknown }>(frame.data);
          if (d) {
            this.callbacks.onStreamEvent(threadId, {
              kind: 'tool_call',
              id: d.id || `tc_${Date.now()}`,
              name: d.name || 'tool',
              args: typeof d.arguments === 'string' ? d.arguments : JSON.stringify(d.arguments ?? {}),
            });
          }
        } else if (frame.event === 'tool_result') {
          const d = parseJsonSafe<{ tool_call_id?: string; id?: string; name?: string; result?: unknown }>(frame.data);
          if (d) {
            this.callbacks.onStreamEvent(threadId, {
              kind: 'tool_result',
              id: d.tool_call_id || d.id || '',
              name: d.name || 'tool',
              result: typeof d.result === 'string' ? d.result : JSON.stringify(d.result ?? {}),
            });
          }
        } else if (frame.event === 'approval_request') {
          const d = parseJsonSafe<Record<string, unknown>>(frame.data);
          if (d && typeof d.request_id === 'string') {
            this.callbacks.onStreamEvent(threadId, {
              kind: 'approval',
              req: {
                request_id: d.request_id,
                tool_name: String(d.tool_name || 'tool'),
                summary: String(d.summary || 'Approval required'),
                command: typeof d.command === 'string' ? d.command : undefined,
                path: typeof d.path === 'string' ? d.path : undefined,
                reason: typeof d.reason === 'string' ? d.reason : undefined,
                diff_preview: typeof d.diff_preview === 'string' ? d.diff_preview : undefined,
              },
            });
          }
        } else if (frame.event === 'error') {
          const d = parseJsonSafe<{ error?: string; message?: string }>(frame.data);
          this.callbacks.onStreamEvent(threadId, {
            kind: 'error',
            message: d?.error || d?.message || 'Stream error',
          });
        }
      }
      if (this.generation === gen) {
        this.callbacks.onStreamEvent(threadId, { kind: 'done' });
      }
    } catch (err) {
      if (this.generation === gen && !(err instanceof DOMException && err.name === 'AbortError')) {
        if (err instanceof ApiError && err.code === 401) {
          this.callbacks.onStatus('auth-required');
        }
        this.callbacks.onStreamEvent(threadId, {
          kind: 'error',
          message: err instanceof Error ? err.message : String(err),
        });
        this.callbacks.onStreamEvent(threadId, { kind: 'done' });
      }
    } finally {
      if (this.aborters.get(threadId) === ac) {
        this.aborters.delete(threadId);
      }
    }
  }

  async cancelTurn(threadId: string): Promise<void> {
    this.aborters.get(threadId)?.abort();
    this.aborters.delete(threadId);
    this.callbacks.onStreamEvent(threadId, { kind: 'done' });
  }

  async respondApproval(
    _threadId: string,
    requestId: string,
    decision: 'deny' | 'allow_once' | 'allow_session',
    feedback?: string,
  ): Promise<void> {
    await apiRespondApproval(requestId, decision, feedback);
  }
}
