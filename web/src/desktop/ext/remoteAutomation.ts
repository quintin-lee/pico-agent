/**
 * Cloud-side ("server-side") automation helpers.
 *
 * Cloud automations are owned by the serve backend (see
 * src/application/automation/cloud_automation_scheduler.c): the server ticks
 * and runs them even when no browser tab is open. The legacy browser ticker
 * that used to live here was removed; this module now only exposes a
 * one-time migration helper for old localStorage payloads written by that
 * ticker, so stale definitions can be offered for re-creation on the server.
 */

export interface LegacyRemoteAutomationDef {
  id: string;
  name: string;
  prompt: string;
  kind: 'interval' | 'cron';
  /** Interval milliseconds, or cron expression (5 fields, UTC server clock). */
  expr: string;
  model?: string;
  provider?: string;
  enabled: boolean;
  createdAt: number;
  lastRunAt: number;
}

export interface LegacyRemoteAutomationStore {
  defs: LegacyRemoteAutomationDef[];
  runs: unknown[];
}

function storageKey(origin: string): string {
  return `pico-agent-remote-automations:${origin}`;
}

/**
 * Read a legacy localStorage store left behind by the removed browser
 * ticker. Used only to offer a one-time migration prompt in the cloud
 * automations view; never written to anymore.
 */
export function loadLegacyStore(origin: string): LegacyRemoteAutomationStore {
  try {
    const raw = localStorage.getItem(storageKey(origin));
    if (!raw) return { defs: [], runs: [] };
    const parsed = JSON.parse(raw) as Partial<LegacyRemoteAutomationStore>;
    return {
      defs: Array.isArray(parsed.defs) ? parsed.defs : [],
      runs: Array.isArray(parsed.runs) ? parsed.runs : [],
    };
  } catch {
    return { defs: [], runs: [] };
  }
}

/** Drop a legacy localStorage store after the user dismisses the migration prompt. */
export function clearLegacyStore(origin: string): void {
  try {
    localStorage.removeItem(storageKey(origin));
  } catch {
    // Storage may be unavailable (private mode); nothing to clean.
  }
}