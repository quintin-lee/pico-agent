import { describe, expect, it } from 'vitest';
import { createInitialDesktopState, desktopReducer } from '../store/desktopReducer';
import { hasRunningTurnInProject, selectFilteredProjectGroups } from '../store/selectors';

describe('desktopReducer', () => {
  it('handles streaming deltas, tool calls, and finishTurn cleanup', () => {
    let s = createInitialDesktopState('http://localhost:8080');
    const key = 'local:t1';
    s = desktopReducer(s, {
      type: 'threads/upsert',
      thread: {
        ref: { connectionId: 'local', threadId: 't1' },
        projectId: 'p1',
        title: 'Task',
        createdAt: 1,
        updatedAt: 1,
        pinned: false,
        archived: false,
        runtime: 'running',
      },
    });
    s = desktopReducer(s, { type: 'messages/appendDelta', key, kind: 'delta', text: 'Hello ' });
    s = desktopReducer(s, { type: 'messages/appendDelta', key, kind: 'delta', text: 'world' });
    s = desktopReducer(s, { type: 'messages/toolCall', key, id: 'tc1', name: 'ls', args: '{}' });
    s = desktopReducer(s, { type: 'messages/toolResult', key, id: 'tc1', name: 'ls', result: 'ok' });
    s = desktopReducer(s, {
      type: 'elicit/set',
      key,
      req: { threadKey: key, threadId: 't1', request_id: 'el1', serverName: 'mcp' },
    });
    expect(hasRunningTurnInProject(s, 'p1')).toBe(true);

    s = desktopReducer(s, { type: 'messages/finishTurn', key, runtime: 'idle' });
    expect(s.messagesByThread[key][0].content).toBe('Hello world');
    expect(s.messagesByThread[key][0].toolCalls?.[0].status).toBe('done');
    expect(s.pendingElicitations[key]).toBeUndefined();
    expect(s.threads[key].runtime).toBe('idle');
    expect(hasRunningTurnInProject(s, 'p1')).toBe(false);
  });

  it('keeps remote ThreadEntry strictly in-memory and resets on switch', () => {
    let s = createInitialDesktopState('http://localhost:8080');
    const key = 'remote-serve:7';
    s = desktopReducer(s, {
      type: 'threads/upsert',
      thread: {
        ref: { connectionId: 'remote-serve', threadId: '7' },
        projectId: 'conn:remote-serve',
        title: 'Remote 7',
        createdAt: 1,
        updatedAt: 1,
        pinned: false,
        archived: false,
        runtime: 'idle',
      },
    });
    s = desktopReducer(s, { type: 'remoteEntry/set', key, patch: { pinned: true } });
    expect(s.remoteEntries[key]?.pinned).toBe(true);
    expect(s.threads[key].pinned).toBe(true);

    s = desktopReducer(s, { type: 'remoteEntries/reset' });
    expect(Object.keys(s.remoteEntries)).toHaveLength(0);
    s = desktopReducer(s, {
      type: 'threads/replaceForConn',
      connectionId: 'remote-serve',
      threads: [{ ...s.threads[key], pinned: false }],
    });
    expect(s.threads[key].pinned).toBe(false);
  });

  it('filters archived threads and searches across project name', () => {
    let s = createInitialDesktopState('http://localhost:8080');
    s = desktopReducer(s, {
      type: 'projects/upsert',
      project: { id: 'p1', connectionId: 'local', kind: 'local', name: 'Alpha', path: '/tmp/a', addedAt: 1, lastOpenedAt: 1, sortOrder: 0 },
    });
    s = desktopReducer(s, {
      type: 'threads/replaceForConn',
      connectionId: 'local',
      threads: [
        { ref: { connectionId: 'local', threadId: '1' }, projectId: 'p1', title: 'Active', createdAt: 1, updatedAt: 2, pinned: false, archived: false, runtime: 'idle' },
        { ref: { connectionId: 'local', threadId: '2' }, projectId: 'p1', title: 'Old', createdAt: 1, updatedAt: 1, pinned: false, archived: true, runtime: 'idle' },
      ],
    });
    s = desktopReducer(s, { type: 'ui/search', query: 'alpha' });
    const activeGroups = selectFilteredProjectGroups(s);
    expect(activeGroups.find((g) => g.project.id === 'p1')?.threads.map((t) => t.ref.threadId)).toEqual(['1']);
    s = desktopReducer(s, { type: 'ui/showArchived', show: true });
    const archGroups = selectFilteredProjectGroups(s);
    expect(archGroups.find((g) => g.project.id === 'p1')?.threads.map((t) => t.ref.threadId)).toEqual(['2']);
  });

  it('accumulates toolOutput chunks onto the matching running tool call', () => {
    let s = createInitialDesktopState('http://localhost:8080');
    const key = 'local:t2';
    s = desktopReducer(s, { type: 'messages/toolCall', key, id: 'sh1', name: 'shell_exec', args: '{"command":"make test"}' });
    s = desktopReducer(s, { type: 'messages/toolOutput', key, id: 'sh1', chunk: 'line1\n' });
    s = desktopReducer(s, { type: 'messages/toolOutput', key, id: 'sh1', chunk: 'line2\n' });
    const calls = s.messagesByThread[key][0].toolCalls ?? [];
    expect(calls).toHaveLength(1);
    expect(calls[0].output).toBe('line1\nline2\n');
    expect(calls[0].status).toBe('running');

    /* Result flips the call to done while keeping accumulated output. */
    s = desktopReducer(s, { type: 'messages/toolResult', key, id: 'sh1', name: 'shell_exec', result: '{"exit_code":0}' });
    const done = s.messagesByThread[key][0].toolCalls ?? [];
    expect(done[0].status).toBe('done');
    expect(done[0].output).toBe('line1\nline2\n');

    /* Chunks for an unknown id are ignored (no phantom tool call). */
    const before = s.messagesByThread[key];
    s = desktopReducer(s, { type: 'messages/toolOutput', key, id: 'nope', chunk: 'x' });
    expect(s.messagesByThread[key]).toBe(before);

    /* Without a tool call in flight, toolOutput is a no-op. */
    let empty = createInitialDesktopState('http://localhost:8080');
    empty = desktopReducer(empty, { type: 'messages/toolOutput', key: 'local:t3', id: '', chunk: 'x' });
    expect(empty.messagesByThread['local:t3']).toBeUndefined();
  });
});
