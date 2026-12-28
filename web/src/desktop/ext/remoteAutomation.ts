/**
 * Cloud-side ("server-side") automation data model and executor.
 *
 * The local thread host owns scheduled automations on the desktop, but the
 * remote `serve` API has no scheduler. This module closes that gap by driving
 * the *existing* remote chat pipeline (`POST /api/ai/sessions` +
 * `chatStream`): due definitions spawn a fresh remote session per run, so
 * results surface in the normal remote thread list and sync across every
 * client — the server "runs them for you" without backend changes.
 *
 * Persistence and tick scheduling live in `store/remoteAutomationHost.ts`;
 * this file keeps the pure, testable pieces (store IO, cron matching, the
 * single-run executor).
 */
import { api, chatStream, currentTokens } from '../../api/client';

export type RemoteScheduleKind = 'interval' | 'cron';

export interface RemoteAutomationDef {
  id: string;
  name: string;
  prompt: string;
  kind: RemoteScheduleKind;
  /** Interval milliseconds, or cron expression (5 fields, UTC server clock). */
  expr: string;
  model?: string;
  provider?: string;
  enabled: boolean;
  createdAt: number;
  lastRunAt: number;
}

export interface RemoteRunRecord {
  automationId: string;
  automationName: string;
  sessionId: number;
  startedAt: number;
  status: 'running' | 'done' | 'failed';
  error?: string;
}

export interface RemoteAutomationStore {
  defs: RemoteAutomationDef[];
  runs: RemoteRunRecord[];
}

export const MAX_RUN_HISTORY = 50;
export const MIN_INTERVAL_MS = 60_000;

function storageKey(origin: string): string {
  return `pico-agent-remote-automations:${origin}`;
}

export function loadStore(origin: string): RemoteAutomationStore {
  try {
    const raw = localStorage.getItem(storageKey(origin));
    if (!raw) return { defs: [], runs: [] };
    const parsed = JSON.parse(raw) as Partial<RemoteAutomationStore>;
    return {
      defs: Array.isArray(parsed.defs) ? parsed.defs : [],
      runs: Array.isArray(parsed.runs) ? parsed.runs.slice(0, MAX_RUN_HISTORY) : [],
    };
  } catch {
    return { defs: [], runs: [] };
  }
}

export function saveStore(origin: string, store: RemoteAutomationStore): void {
  try {
    localStorage.setItem(
      storageKey(origin),
      JSON.stringify({ defs: store.defs, runs: store.runs.slice(0, MAX_RUN_HISTORY) }),
    );
  } catch {
    // Storage may be unavailable (private mode); scheduling still works in-memory.
  }
}

export function genRemoteAutomationId(): string {
  return `ra_${Date.now().toString(36)}_${Math.random().toString(36).slice(2, 8)}`;
}

/** Standard 5-field cron (minute hour dom month dow, `*`, lists, ranges, steps). */
const CRON_FIELD = /^(\*|\d+(-\d+)?)(\/(\d+))?(,(\*|\d+(-\d+)?)(\/\d+)?)*$/;

function cronFieldMatches(field: string, value: number): boolean {
  for (const part of field.split(',')) {
    const [rangePart, stepRaw] = part.split('/');
    const step = stepRaw ? Number(stepRaw) : 1;
    if (!Number.isFinite(step) || step <= 0) continue;
    if (rangePart === '*') {
      if (value % step === 0) return true;
      continue;
    }
    const [loRaw, hiRaw] = rangePart.split('-');
    const lo = Number(loRaw);
    const hi = hiRaw !== undefined ? Number(hiRaw) : lo;
    if (
      Number.isFinite(lo) &&
      Number.isFinite(hi) &&
      value >= lo &&
      value <= hi &&
      (value - lo) % step === 0
    ) {
      return true;
    }
  }
  return false;
}

export function cronExprValid(expr: string): boolean {
  const fields = expr.trim().split(/\s+/);
  if (fields.length !== 5) return false;
  return fields.every((f) => CRON_FIELD.test(f));
}

export function cronMatches(expr: string, date: Date): boolean {
  const f = expr.trim().split(/\s+/);
  if (f.length !== 5) return false;
  return (
    cronFieldMatches(f[0], date.getUTCMinutes()) &&
    cronFieldMatches(f[1], date.getUTCHours()) &&
    cronFieldMatches(f[2], date.getUTCDate()) &&
    cronFieldMatches(f[3], date.getUTCMonth() + 1) &&
    cronFieldMatches(f[4], date.getUTCDay())
  );
}

export interface RunDeps {
  /** Keep streaming while this stays true (false = engine stopped). */
  isRunning: () => boolean;
}

/**
 * Execute one automation run against the remote serve API: create a session
 * titled after the automation, stream the prompt to completion, and return
 * the outcome record. A server-side approval request simply stays pending in
 * that session like any other chat turn.
 */
export async function runRemoteAutomation(
  def: RemoteAutomationDef,
  deps: RunDeps,
): Promise<RemoteRunRecord> {
  const record: RemoteRunRecord = {
    automationId: def.id,
    automationName: def.name,
    sessionId: 0,
    startedAt: Date.now(),
    status: 'running',
  };
  try {
    if (!currentTokens()?.token) {
      throw new Error('Not signed in to the remote server');
    }
    const title = `Automation: ${def.name}`.slice(0, 120);
    const created = await api<{ id: number }>('/api/ai/sessions', {
      method: 'POST',
      body: JSON.stringify({ title }),
    });
    record.sessionId = created.id;
    const payload: Record<string, unknown> = { session_id: created.id, content: def.prompt };
    if (def.model) payload.model = def.model;
    if (def.provider) payload.provider = def.provider;
    let errored = false;
    for await (const frame of chatStream(payload)) {
      if (!deps.isRunning()) break;
      if (frame.event === 'error') {
        errored = true;
        let msg = 'Stream error';
        try {
          const d = JSON.parse(frame.data || '{}') as { error?: string; message?: string };
          msg = d.error || d.message || msg;
        } catch {
          // keep default message
        }
        record.error = msg;
        break;
      }
    }
    record.status = errored ? 'failed' : 'done';
  } catch (err) {
    record.status = 'failed';
    record.error = err instanceof Error ? err.message : String(err);
  }
  return record;
}