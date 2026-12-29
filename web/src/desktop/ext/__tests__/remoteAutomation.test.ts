import { beforeEach, describe, expect, it, vi } from 'vitest';

/* Minimal localStorage stub (node test env has none). */
const lsStore = new Map<string, string>();
const localStorageStub = {
  getItem: (k: string) => lsStore.get(k) ?? null,
  setItem: (k: string, v: string) => void lsStore.set(k, v),
  removeItem: (k: string) => void lsStore.delete(k),
  clear: () => lsStore.clear(),
};
vi.stubGlobal('localStorage', localStorageStub);

import { clearLegacyStore, loadLegacyStore } from '../remoteAutomation';
import { cronExprValid } from '../../../api/cronExpr';

describe('cronExpr', () => {
  it('validates 5-field expressions', () => {
    expect(cronExprValid('0 9 * * 1-5')).toBe(true);
    expect(cronExprValid('*/15 * * * *')).toBe(true);
    expect(cronExprValid('* * *')).toBe(false);
    expect(cronExprValid('99-x * * * *')).toBe(false);
  });
});

describe('legacy remote automation store', () => {
  beforeEach(() => {
    localStorage.clear();
  });

  it('returns an empty store when no legacy key exists', () => {
    expect(loadLegacyStore('https://example.com')).toEqual({ defs: [], runs: [] });
  });

  it('reads legacy definitions written by the removed browser ticker', () => {
    localStorage.setItem(
      'pico-agent-remote-automations:https://example.com',
      JSON.stringify({
        defs: [{ id: 'ra_1', name: 'Nightly', prompt: 'p', kind: 'interval', expr: '900000', enabled: true }],
        runs: [{ automationId: 'ra_1', status: 'done' }],
      }),
    );
    const store = loadLegacyStore('https://example.com');
    expect(store.defs).toHaveLength(1);
    expect(store.defs[0]?.name).toBe('Nightly');
    expect(store.runs).toHaveLength(1);
  });

  it('survives corrupted payloads', () => {
    localStorage.setItem('pico-agent-remote-automations:https://x.test', '{oops');
    expect(loadLegacyStore('https://x.test')).toEqual({ defs: [], runs: [] });
  });

  it('clears the legacy key on dismissal', () => {
    localStorage.setItem('pico-agent-remote-automations:https://x.test', '{"defs":[]}');
    clearLegacyStore('https://x.test');
    expect(loadLegacyStore('https://x.test')).toEqual({ defs: [], runs: [] });
  });
});