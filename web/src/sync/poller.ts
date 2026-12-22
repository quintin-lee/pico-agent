import { api } from '../api/client';
import type { Message, Session } from '../api/types';

/** SQLite CURRENT_TIMESTAMP ("YYYY-MM-DD HH:MM:SS", UTC) -> unix seconds. */
function toUnix(ts: string): number {
  const parsed = Date.parse(ts.replace(' ', 'T') + 'Z');
  return Number.isFinite(parsed) ? Math.floor(parsed / 1000) : 0;
}

/**
 * Lightweight cross-client sync: poll changed sessions, then new messages in
 * each session. Multi-client live streaming is a phase-2 concern.
 */
export class SyncPoller {
  private timer: number | undefined;
  private since = 0;
  private afterById = new Map<number, number>();
  private running = false;

  constructor(
    private onSessions: (sessions: Session[]) => void,
    private onMessages: (sessionId: number, messages: Message[]) => void,
  ) {}

  async tick(): Promise<void> {
    if (this.running) return;
    this.running = true;
    try {
      const sessions = await api<Session[]>(`/api/ai/sessions/sync?since=${this.since}`);
      if (sessions.length > 0) {
        this.onSessions(sessions);
        for (const s of sessions) {
          const stamp = toUnix(s.updated_at);
          if (stamp > this.since) this.since = stamp;
        }
      }

      for (const s of sessions) {
        const after = this.afterById.get(s.id) ?? 0;
        const messages = await api<Message[]>(
          `/api/ai/sessions/${s.id}/messages/sync?after_id=${after}`,
        );
        if (messages.length > 0) {
          this.onMessages(s.id, messages);
          const last = messages[messages.length - 1].id;
          if (last > after) this.afterById.set(s.id, last);
        }
      }
    } finally {
      this.running = false;
    }
  }

  start(intervalMs = 3000): void {
    void this.tick();
    this.timer = window.setInterval(() => {
      void this.tick().catch(() => undefined);
    }, intervalMs);
  }

  stop(): void {
    if (this.timer !== undefined) {
      window.clearInterval(this.timer);
      this.timer = undefined;
    }
  }
}
