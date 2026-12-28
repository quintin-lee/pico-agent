import { describe, expect, it, vi } from 'vitest';

import { reduceHostEvent } from '../hostEventReducer';
import { createInitialDesktopState, type DesktopAction, type DesktopState } from '../desktopReducer';
import { LOCAL_CONNECTION_ID } from '../../model/normalize';
import type { HostEventPayload } from '../../sources/hostBridge';

function freshState(): DesktopState {
  return createInitialDesktopState('http://localhost:8080', {} as never);
}

function collect(dispatch: ReturnType<typeof vi.fn>, ev: HostEventPayload, state?: DesktopState) {
  reduceHostEvent(ev, state ?? freshState(), dispatch as never);
  return dispatch.mock.calls.map((c) => c[0] as DesktopAction);
}

describe('reduceHostEvent', () => {
  it('maps turn lifecycle to runtime patches', () => {
    const dispatch = vi.fn();
    const started = collect(dispatch, {
      method: 'turn/started',
      params: { threadId: 'th_1' },
    });
    expect(started).toContainEqual({ type: 'thread/error', key: expect.stringContaining('th_1'), error: null });
    expect(started).toContainEqual({
      type: 'threads/patch',
      key: expect.stringContaining('th_1'),
      patch: { runtime: 'running' },
    });
  });

  it('extracts stream text from content/delta/text variants', () => {
    const dispatch = vi.fn();
    collect(dispatch, { method: 'turn/delta', params: { threadId: 'th_1', content: 'a' } });
    collect(dispatch, { method: 'assistant/delta', params: { threadId: 'th_1', delta: 'b' } });
    collect(dispatch, { method: 'turn/thinking', params: { threadId: 'th_1', text: 'c' } });
    const deltas = dispatch.mock.calls
      .map((c) => c[0] as DesktopAction)
      .filter((a) => a.type === 'messages/appendDelta');
    expect(deltas).toHaveLength(3);
    expect((deltas[0] as { text: string }).text).toBe('a');
    expect((deltas[1] as { text: string }).text).toBe('b');
    expect((deltas[2] as { kind: string }).kind).toBe('thinking');
  });

  it('builds an approval request with normalized fields', () => {
    const dispatch = vi.fn();
    const actions = collect(dispatch, {
      method: 'approval/request',
      params: { threadId: 'th_1', request_id: 'ap_1', tool_name: 'shell_exec', summary: 'rm -rf /tmp/x' },
    });
    const approval = actions.find((a) => a.type === 'approval/set') as Extract<DesktopAction, { type: 'approval/set' }>;
    const req = approval.req!;
    expect(req.request_id).toBe('ap_1');
    expect(req.tool_name).toBe('shell_exec');
    expect(req.threadId).toBe('th_1');
  });

  it('marks host exit offline', () => {
    const dispatch = vi.fn();
    const actions = collect(dispatch, { method: 'host/exited', params: {} });
    expect(actions).toContainEqual({
      type: 'conn/status',
      connectionId: LOCAL_CONNECTION_ID,
      status: 'offline',
    });
  });

  it('ignores events without threadId for thread-scoped methods', () => {
    const dispatch = vi.fn();
    const actions = collect(dispatch, { method: 'turn/delta', params: { content: 'x' } });
    expect(actions).toHaveLength(0);
  });
});