import { getApiBaseUrl } from '../../api/client';
import {
  cronExprValid, cronMatches, runRemoteAutomation, saveStore,
  type RemoteAutomationDef, type RemoteAutomationStore,
} from '../ext/remoteAutomation';

/**
 * App-shell owner of the cloud ("server-side") automation engine.
 *
 * One instance lives inside DesktopStoreProvider: it persists the store to
 * localStorage, wakes on a timeout derived from the schedule, and executes
 * due definitions through the existing remote chat pipeline. Manual "Run
 * now" stamps `lastRunAt` and pokes the engine so the next tick fires it.
 */
export class RemoteAutomationHost {
  private store: RemoteAutomationStore;
  private timer: number | undefined;
  private busy = false;
  private generation = 0;
  private manualRunIds = new Set<string>();

  constructor(
    private readonly getStore: () => RemoteAutomationStore,
    private readonly onStoreChanged: (store: RemoteAutomationStore) => void,
  ) {
    this.store = this.getStore();
  }

  start(): void {
    this.generation += 1;
    this.clearTimer();
    this.scheduleNext();
  }

  stop(): void {
    this.generation += 1;
    this.clearTimer();
  }

  snapshot(): RemoteAutomationStore {
    return this.store;
  }

  commit(next: RemoteAutomationStore): void {
    this.store = next;
    saveStore(getApiBaseUrl(), next);
    this.onStoreChanged(next);
    this.scheduleNext();
  }

  /** Queue an immediate manual run; the next tick picks it up. */
  runNow(automationId: string): void {
    this.manualRunIds.add(automationId);
    this.scheduleNext();
  }

  private clearTimer(): void {
    if (this.timer !== undefined) {
      window.clearTimeout(this.timer);
      this.timer = undefined;
    }
  }

  private nextWakeMs(now: number): number {
    if (this.manualRunIds.size > 0) return now;
    let wake = now + 60_000;
    for (const def of this.store.defs) {
      if (!def.enabled || !def.prompt.trim()) continue;
      if (def.kind === 'interval') {
        const ms = Number(def.expr);
        if (!Number.isFinite(ms) || ms <= 0) continue;
        wake = Math.min(wake, def.lastRunAt ? def.lastRunAt + ms : now);
      } else if (cronExprValid(def.expr)) {
        // Wake near the top of every UTC minute to evaluate cron matches.
        wake = Math.min(wake, Math.floor(now / 60_000) * 60_000 + 60_000);
      }
    }
    return Math.max(now + 1_000, wake);
  }

  private scheduleNext(): void {
    const gen = this.generation;
    this.clearTimer();
    const delay = Math.max(500, this.nextWakeMs(Date.now()) - Date.now());
    this.timer = window.setTimeout(() => {
      if (this.generation === gen) void this.tick();
    }, delay);
  }

  private async tick(): Promise<void> {
    const gen = this.generation;
    if (this.busy || this.generation !== gen) {
      this.scheduleNext();
      return;
    }
    const now = Date.now();
    const manual = this.manualRunIds.size > 0;
    const due = manual
      ? this.store.defs.filter((d) => this.manualRunIds.has(d.id))
      : this.store.defs.filter((d) => this.isDue(d, now));

    if (due.length === 0) {
      this.scheduleNext();
      return;
    }
    this.busy = true;
    try {
      for (const def of due) {
        if (this.generation !== gen) return;
        this.manualRunIds.delete(def.id);
        // Stamp lastRunAt before firing so concurrent tabs converge.
        this.commit({
          ...this.store,
          defs: this.store.defs.map((d) => (d.id === def.id ? { ...d, lastRunAt: now } : d)),
        });
        const record = await runRemoteAutomation(def, {
          isRunning: () => this.generation === gen,
        });
        if (this.generation !== gen) return;
        this.commit({
          ...this.store,
          runs: [record, ...this.store.runs].slice(0, 50),
        });
      }
    } finally {
      this.busy = false;
      if (this.generation === gen) this.scheduleNext();
    }
  }

  private isDue(def: RemoteAutomationDef, now: number): boolean {
    if (def.kind === 'interval') {
      const ms = Number(def.expr);
      if (!Number.isFinite(ms) || ms <= 0) return false;
      return !def.lastRunAt || now - def.lastRunAt >= ms;
    }
    if (!cronExprValid(def.expr)) return false;
    // Due when the current UTC minute matches the cron and we have not
    // already fired within that same minute.
    const d = new Date(now);
    d.setUTCSeconds(0, 0);
    return cronMatches(def.expr, d) && now - def.lastRunAt >= 60_000;
  }
}