import { beforeEach, describe, expect, it, vi } from 'vitest';

const apiMock = vi.fn();
const chatStreamMock = vi.fn();
const currentTokensMock = vi.fn();
vi.mock('../../../api/client', () => ({
  api: (...args: unknown[]) => apiMock(...args),
  chatStream: (...args: unknown[]) => chatStreamMock(...args),
  currentTokens: () => currentTokensMock(),
}));

/* Minimal localStorage stub (node test env has none). */
const lsStore = new Map<string, string>();
const localStorageStub = {
  getItem: (k: string) => lsStore.get(k) ?? null,
  setItem: (k: string, v: string) => void lsStore.set(k, v),
  removeItem: (k: string) => void lsStore.delete(k),
  clear: () => lsStore.clear(),
};
vi.stubGlobal('localStorage', localStorageStub);

import {
  cronExprValid,
  cronMatches,
  loadStore,
  MIN_INTERVAL_MS,
  runRemoteAutomation,
  saveStore,
  type RemoteAutomationDef,
} from '../remoteAutomation';

function def(overrides: Partial<RemoteAutomationDef> = {}): RemoteAutomationDef {
  return {
    id: 'ra_1', name: 'Nightly', prompt: 'summarize repo', kind: 'interval',
    expr: String(15 * 60_000), enabled: true, createdAt: 0, lastRunAt: 0,
    ...overrides,
  };
}

describe('remoteAutomation cron', () => {
  it('validates 5-field expressions', () => {
    expect(cronExprValid('0 9 * * 1-5')).toBe(true);
    expect(cronExprValid('*/15 * * * *')).toBe(true);
    expect(cronExprValid('* * *')).toBe(false);
    expect(cronExprValid('99-x * * * *')).toBe(false);
  });

  it('matches UTC minute/hour/dom/month/dow', () => {
    // 2026-12-28 is a Monday.
    const mon9am = new Date(Date.UTC(2026, 11, 28, 9, 0, 0));
    expect(cronMatches('0 9 * * 1-5', mon9am)).toBe(true);
    expect(cronMatches('0 9 * * 6', mon9am)).toBe(false);
    expect(cronMatches('30 9 * * *', mon9am)).toBe(false);
    const every15 = new Date(Date.UTC(2026, 11, 28, 9, 45, 0));
    expect(cronMatches('*/15 * * * *', every15)).toBe(true);
    const midnight = new Date(Date.UTC(2026, 11, 28, 0, 0, 0));
    expect(cronMatches('0 0 28 12 *', midnight)).toBe(true);
  });

  it('rejects malformed expressions in cronMatches', () => {
    expect(cronMatches('nonsense', new Date())).toBe(false);
  });
});

describe('remoteAutomation store IO', () => {
  beforeEach(() => {
    localStorage.clear();
  });

  it('round-trips through localStorage keyed by origin', () => {
    const store = { defs: [def()], runs: [] };
    saveStore('https://example.com', store);
    expect(loadStore('https://example.com')).toEqual(store);
    expect(loadStore('https://other.com')).toEqual({ defs: [], runs: [] });
  });

  it('survives corrupted payloads', () => {
    localStorage.setItem('pico-agent-remote-automations:https://x.test', '{oops');
    expect(loadStore('https://x.test')).toEqual({ defs: [], runs: [] });
  });

  it('caps run history on save', () => {
    const runs = Array.from({ length: 80 }, (_, i) => ({
      automationId: 'ra_1', automationName: 'N', sessionId: i, startedAt: i, status: 'done' as const,
    }));
    saveStore('https://example.com', { defs: [], runs });
    expect(loadStore('https://example.com').runs).toHaveLength(50);
  });
});

describe('remoteAutomation executor', () => {
  beforeEach(() => {
    apiMock.mockReset();
    chatStreamMock.mockReset();
    currentTokensMock.mockReset();
  });

  it('creates a titled session and streams the prompt', async () => {
    currentTokensMock.mockReturnValue({ token: 'tok' });
    apiMock.mockResolvedValue({ id: 42 });
    chatStreamMock.mockImplementation(async function* () {
      yield { event: 'delta', data: '{"content":"ok"}' };
    });
    const record = await runRemoteAutomation(def(), { isRunning: () => true });
    expect(record.status).toBe('done');
    expect(record.sessionId).toBe(42);
    expect(apiMock).toHaveBeenCalledWith('/api/ai/sessions', expect.objectContaining({ method: 'POST' }));
    const body = JSON.parse(apiMock.mock.calls[0]?.[1]?.body as string);
    expect(body.title).toContain('Automation: Nightly');
    const payload = chatStreamMock.mock.calls[0]?.[0] as Record<string, unknown>;
    expect(payload).toMatchObject({ session_id: 42, content: 'summarize repo' });
  });

  it('fails when signed out', async () => {
    currentTokensMock.mockReturnValue(null);
    const record = await runRemoteAutomation(def(), { isRunning: () => true });
    expect(record.status).toBe('failed');
    expect(record.error).toMatch(/signed in/i);
    expect(apiMock).not.toHaveBeenCalled();
  });

  it('marks failures from stream error frames', async () => {
    currentTokensMock.mockReturnValue({ token: 'tok' });
    apiMock.mockResolvedValue({ id: 7 });
    chatStreamMock.mockImplementation(async function* () {
      yield { event: 'error', data: JSON.stringify({ message: 'provider exploded' }) };
    });
    const record = await runRemoteAutomation(def(), { isRunning: () => true });
    expect(record.status).toBe('failed');
    expect(record.error).toBe('provider exploded');
  });

  it('stops consuming frames once isRunning flips false', async () => {
    currentTokensMock.mockReturnValue({ token: 'tok' });
    apiMock.mockResolvedValue({ id: 8 });
    let frames = 0;
    chatStreamMock.mockImplementation(async function* () {
      while (true) {
        frames += 1;
        yield { event: 'delta', data: '{}' };
      }
    });
    const record = await runRemoteAutomation(def({ name: 'X' }), { isRunning: () => false });
    expect(frames).toBeLessThanOrEqual(1);
    expect(record.status).toBe('done');
  });

  it('rejects intervals below the floor in validation guidance', () => {
    expect(MIN_INTERVAL_MS).toBe(60_000);
  });
});