import { api } from '../api/client';
import type { Message, Paginated, Session, SyncStatus } from '../api/types';

/** SQLite CURRENT_TIMESTAMP ("YYYY-MM-DD HH:MM:SS", UTC) -> unix seconds. */
function toUnix(ts: string): number {
  if (!ts) return 0;
  const parsed = Date.parse(ts.replace(' ', 'T') + (ts.endsWith('Z') ? '' : 'Z'));
  return Number.isFinite(parsed) ? Math.floor(parsed / 1000) : 0;
}

export interface SyncPollerCallbacks {
  onSessionsDelta: (sessions: Session[]) => void;
  onSessionsReplaced: (sessions: Session[]) => void;
  onMessages: (sessionId: number, messages: Message[]) => void;
  onStatus?: (status: SyncStatus) => void;
}

/**
 * Lightweight cross-client sync:
 * - Periodically reconciles the full first page of sessions so remote deletions stay in sync.
 * - Uses `/api/ai/sessions/sync` between reconciles.
 * - Polls `/api/ai/sessions/:id/messages/sync` only for the active session once hydrated.
 * - Pauses while the tab is hidden and backs off exponentially on network errors.
 */
export class SyncPoller {
  private timer: number | undefined;
  private since = 0;
  private activeSessionId: number | null = null;
  private afterById = new Map<number, number>();
  private hydratedSessions = new Set<number>();
  private tickCount = 0;
  private running = false;
  private stopped = true;
  private pendingReconcile = false;
  private readonly baseIntervalMs = 3000;
  private readonly maxIntervalMs = 30000;
  private currentIntervalMs = 3000;

  constructor(private callbacks: SyncPollerCallbacks) {}

  private handleVisibilityChange = (): void => {
    if (document.visibilityState === 'visible') {
      void this.triggerNow(false);
    } else {
      this.clearTimer();
    }
  };

  private handleFocusOrOnline = (): void => {
    if (document.visibilityState === 'visible') {
      void this.triggerNow(false);
    }
  };

  private clearTimer(): void {
    if (this.timer !== undefined) {
      window.clearTimeout(this.timer);
      this.timer = undefined;
    }
  }

  private scheduleNext(): void {
    this.clearTimer();
    if (this.stopped || document.visibilityState === 'hidden') return;
    this.timer = window.setTimeout(() => {
      void this.tick(false);
    }, this.currentIntervalMs);
  }

  private advanceSince(sessions: Session[]): void {
    for (const s of sessions) {
      const stamp = toUnix(s.updated_at);
      if (stamp > this.since) this.since = stamp;
    }
  }

  setActiveSession(sessionId: number | null, lastMessageId?: number): void {
    this.activeSessionId = sessionId;
    if (sessionId && lastMessageId && lastMessageId > 0) {
      this.noteMessageId(sessionId, lastMessageId);
    }
  }

  noteMessageId(sessionId: number, messageId: number): void {
    if (sessionId <= 0) return;
    this.hydratedSessions.add(sessionId);
    if (messageId <= 0) return;
    const prev = this.afterById.get(sessionId) ?? 0;
    if (messageId > prev) {
      this.afterById.set(sessionId, messageId);
    }
  }

  async triggerNow(reconcile = false): Promise<void> {
    if (this.stopped) return;
    this.clearTimer();
    if (this.running) {
      if (reconcile) this.pendingReconcile = true;
      return;
    }
    await this.tick(reconcile);
  }

  async tick(forceReconcile = false): Promise<void> {
    if (this.running || this.stopped) return;
    this.running = true;
    this.callbacks.onStatus?.('syncing');

    const shouldReconcile =
      forceReconcile || this.pendingReconcile || this.tickCount === 0 || this.tickCount % 10 === 0;
    this.pendingReconcile = false;

    try {
      if (shouldReconcile) {
        const page = await api<Paginated<Session>>('/api/ai/sessions?page=1&page_size=100');
        if (this.stopped) return;
        const list = Array.isArray(page?.list) ? page.list : [];
        this.callbacks.onSessionsReplaced(list);
        this.advanceSince(list);
      } else {
        const delta = await api<Session[]>(`/api/ai/sessions/sync?since=${this.since}`);
        if (this.stopped) return;
        if (Array.isArray(delta) && delta.length > 0) {
          this.callbacks.onSessionsDelta(delta);
          this.advanceSince(delta);
        }
      }

      const activeId = this.activeSessionId;
      const after = activeId ? (this.afterById.get(activeId) ?? 0) : 0;
      if (activeId && (after > 0 || this.hydratedSessions.has(activeId))) {
        const messages = await api<Message[]>(
          `/api/ai/sessions/${activeId}/messages/sync?after_id=${after}`,
        );
        if (this.stopped) return;
        if (Array.isArray(messages) && messages.length > 0) {
          const maxId = messages[messages.length - 1].id;
          this.noteMessageId(activeId, maxId);
          if (this.activeSessionId === activeId) {
            this.callbacks.onMessages(activeId, messages);
          }
        }
      }

      if (this.stopped) return;
      this.tickCount += 1;
      this.currentIntervalMs = this.baseIntervalMs;
      this.callbacks.onStatus?.('synced');
    } catch {
      if (this.stopped) return;
      this.currentIntervalMs = Math.min(this.currentIntervalMs * 2, this.maxIntervalMs);
      this.callbacks.onStatus?.('offline');
    } finally {
      this.running = false;
      this.scheduleNext();
    }
  }

  start(): void {
    if (!this.stopped) return;
    this.stopped = false;
    this.tickCount = 0;
    this.currentIntervalMs = this.baseIntervalMs;
    document.addEventListener('visibilitychange', this.handleVisibilityChange);
    window.addEventListener('focus', this.handleFocusOrOnline);
    window.addEventListener('online', this.handleFocusOrOnline);
    void this.tick(true);
  }

  stop(): void {
    this.stopped = true;
    this.clearTimer();
    document.removeEventListener('visibilitychange', this.handleVisibilityChange);
    window.removeEventListener('focus', this.handleFocusOrOnline);
    window.removeEventListener('online', this.handleFocusOrOnline);
  }
}
