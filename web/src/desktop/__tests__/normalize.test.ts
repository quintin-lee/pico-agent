import { describe, expect, it } from 'vitest';
import {
  LOCAL_CAPABILITIES,
  normalizeHostThread,
  normalizeRemoteMessage,
  normalizeRemoteSession,
  REMOTE_SERVE_CAPABILITIES,
  sortThreads,
} from '../model/normalize';

describe('desktop normalize', () => {
  it('normalizes host thread with New thread fallback', () => {
    const t = normalizeHostThread({
      ref: { connectionId: 'local', threadId: 't1' },
      projectId: 'p1',
      title: '   ',
      updatedAt: 100,
    });
    expect(t.title).toBe('New thread');
    expect(t.createdAt).toBe(100);
    expect(t.runtime).toBe('idle');
    expect(t.pinned).toBe(false);
  });

  it('maps remote serve session to synthetic project', () => {
    const t = normalizeRemoteSession(
      {
        id: 42,
        user_id: 1,
        title: 'Cloud chat',
        model: 'gpt-x',
        provider: 'openai',
        created_at: '2026-12-25 01:00:00',
        updated_at: '2026-12-25 02:00:00',
      },
      { pinned: true },
    );
    expect(t.ref).toEqual({ connectionId: 'remote-serve', threadId: '42' });
    expect(t.projectId).toBe('conn:remote-serve');
    expect(t.pinned).toBe(true);
    expect(t.updatedAt).toBeGreaterThan(t.createdAt);
  });

  it('defaults tool call status when missing in remote messages', () => {
    const m = normalizeRemoteMessage({
      id: 1,
      session_id: 42,
      role: 'assistant',
      content: 'hi',
      created_at: '',
      _toolCalls: [{ id: 'c1', name: 'bash', arguments: '{}' }],
    });
    expect(m.toolCalls?.[0].status).toBe('done');
  });

  it('sorts pinned first, then updatedAt desc, then threadId desc', () => {
    const sorted = sortThreads([
      normalizeHostThread({ ref: { connectionId: 'local', threadId: 'a' }, projectId: 'p', updatedAt: 200 }),
      normalizeHostThread({ ref: { connectionId: 'local', threadId: 'b' }, projectId: 'p', updatedAt: 100, pinned: true }),
      normalizeHostThread({ ref: { connectionId: 'local', threadId: 'c' }, projectId: 'p', updatedAt: 200 }),
    ]);
    expect(sorted.map((x) => x.ref.threadId)).toEqual(['b', 'c', 'a']);
  });

  it('gates remote serve capabilities accurately', () => {
    expect(LOCAL_CAPABILITIES.steer).toBe(true);
    expect(LOCAL_CAPABILITIES.fork).toBe(true);
    expect(LOCAL_CAPABILITIES.localImage).toBe(true);
    expect(REMOTE_SERVE_CAPABILITIES.steer).toBe(false);
    expect(REMOTE_SERVE_CAPABILITIES.fork).toBe(false);
    expect(REMOTE_SERVE_CAPABILITIES.userInput).toBe(false);
    expect(REMOTE_SERVE_CAPABILITIES.approval).toBe(true);
    expect(REMOTE_SERVE_CAPABILITIES.localImage).toBe(false);
  });
});
