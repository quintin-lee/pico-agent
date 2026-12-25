import { describe, expect, it, vi } from 'vitest';
import { REMOTE_SERVE_CAPABILITIES } from '../model/normalize';
import { RemoteServeSource } from '../sources/remoteServeSource';

vi.mock('../../api/client', () => ({
  api: vi.fn(),
  ApiError: class ApiError extends Error {
    constructor(public code: number, message: string) {
      super(message);
    }
  },
  chatStream: vi.fn(),
  currentTokens: vi.fn(() => null),
  respondApproval: vi.fn(),
}));

describe('RemoteServeSource', () => {
  it('transitions to auth-required when no token is present', async () => {
    const onStatus = vi.fn();
    const src = new RemoteServeSource({
      onStatus,
      onSessionsReplaced: vi.fn(),
      onSessionsDelta: vi.fn(),
      onMessagesDelta: vi.fn(),
      onStreamEvent: vi.fn(),
    });
    src.start();
    expect(onStatus).toHaveBeenCalledWith('auth-required');
    const list = await src.listThreads();
    expect(list).toEqual([]);
    expect(src.capabilities).toEqual(REMOTE_SERVE_CAPABILITIES);
    src.stop();
  });

  it('rejects non-text turn input on remote serve', async () => {
    const src = new RemoteServeSource({
      onStatus: vi.fn(),
      onSessionsReplaced: vi.fn(),
      onSessionsDelta: vi.fn(),
      onMessagesDelta: vi.fn(),
      onStreamEvent: vi.fn(),
    });
    await expect(src.sendTurn('1', [{ type: 'localImage', path: '/tmp/a.png' }])).rejects.toThrow(/text/i);
  });
});
