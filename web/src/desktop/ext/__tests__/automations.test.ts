import { beforeEach, describe, expect, it, vi } from 'vitest';

const hostRpcMock = vi.fn();
vi.mock('../../sources/hostBridge', () => ({
  hostRpc: (...args: unknown[]) => hostRpcMock(...args),
}));

import { extSource } from '../extSource';
import {
  LOCAL_CAPABILITIES,
  LOCAL_CONNECTION_ID,
  REMOTE_SERVE_CAPABILITIES,
} from '../../model/normalize';

describe('Phase 4 automations frontend', () => {
  beforeEach(() => {
    hostRpcMock.mockReset();
  });

  it('exposes automations capability for local host only', () => {
    expect(LOCAL_CAPABILITIES.automations).toBe(true);
    expect(REMOTE_SERVE_CAPABILITIES.automations).toBe(false);
    expect(LOCAL_CONNECTION_ID).toBe('local');
  });

  it('uses design-conformant automation RPC params and return shapes', async () => {
    hostRpcMock.mockResolvedValue({ automations: [] });
    await extSource.listAutomations();
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/automation/list', {});

    hostRpcMock.mockResolvedValue({ automation: { id: 'auto_1', name: 'A' } });
    const saved = await extSource.saveAutomation({
      name: 'A',
      projectPath: '/tmp/proj',
      schedule: { kind: 'cron', expr: '0 9 * * 1-5', tz: 'system' },
      prompt: 'hi',
      worktree: { mode: 'project', autoCleanup: true },
    });
    expect(saved.id).toBe('auto_1');
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/automation/save', {
      name: 'A',
      projectPath: '/tmp/proj',
      schedule: { kind: 'cron', expr: '0 9 * * 1-5', tz: 'system' },
      prompt: 'hi',
      worktree: { mode: 'project', autoCleanup: true },
    });

    hostRpcMock.mockResolvedValue({ ok: true });
    await extSource.removeAutomation('auto_1');
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/automation/remove', { id: 'auto_1' });

    hostRpcMock.mockResolvedValue({ runId: 'run_1', status: 'pending' });
    const run = await extSource.runAutomationNow('auto_1');
    expect(run).toEqual({ runId: 'run_1', status: 'pending' });
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/automation/runNow', { id: 'auto_1' });

    hostRpcMock.mockResolvedValue({ runs: [{ id: 'run_1', status: 'done' }] });
    const runs = await extSource.listAutomationRuns({ automationId: 'auto_1', limit: 25 });
    expect(runs).toHaveLength(1);
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/automation/runList', {
      automationId: 'auto_1',
      limit: 25,
    });
  });

  it('handles review list and resolve flows', async () => {
    hostRpcMock.mockResolvedValue({ items: [{ id: 'review_1', status: 'pending' }] });
    const pending = await extSource.listReviews({ status: 'pending' });
    expect(pending).toHaveLength(1);
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/review/list', { status: 'pending' });

    hostRpcMock.mockResolvedValue({ item: { id: 'review_1', status: 'approved' } });
    const resolved = await extSource.resolveReview('review_1', 'approve');
    expect(resolved.status).toBe('approved');
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/review/resolve', {
      id: 'review_1',
      action: 'approve',
    });

    hostRpcMock.mockResolvedValue({ item: { id: 'review_1', status: 'rejected' } });
    await extSource.resolveReview('review_1', 'reject');
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/review/resolve', {
      id: 'review_1',
      action: 'reject',
    });
  });

  it('handles thread template list, save and fork', async () => {
    hostRpcMock.mockResolvedValue({ templates: [{ id: 'tpl_1', name: 'T' }] });
    expect(await extSource.listThreadTemplates()).toHaveLength(1);

    hostRpcMock.mockResolvedValue({ template: { id: 'tpl_1', name: 'T' } });
    const tpl = await extSource.saveThreadTemplate({
      name: 'T',
      projectPath: '/tmp/proj',
      systemPrompt: 'sys',
      firstPrompt: 'go',
      worktree: { mode: 'dedicated', name: 'wt' },
    });
    expect(tpl.id).toBe('tpl_1');
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/threadTemplate/save', {
      name: 'T',
      projectPath: '/tmp/proj',
      systemPrompt: 'sys',
      firstPrompt: 'go',
      worktree: { mode: 'dedicated', name: 'wt' },
    });

    hostRpcMock.mockResolvedValue({ threadId: 'th_1' });
    const forked = await extSource.forkThreadTemplate('tpl_1');
    expect(forked.threadId).toBe('th_1');
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/threadTemplate/fork', { id: 'tpl_1' });

    await extSource.forkThreadTemplate('tpl_1', '/tmp/other');
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/threadTemplate/fork', {
      id: 'tpl_1',
      projectPath: '/tmp/other',
    });
  });

  it('propagates host errors so the view can toast them', async () => {
    hostRpcMock.mockRejectedValue(new Error('at most one of prompt, skills or threadTemplateId may be set'));
    await expect(
      extSource.saveAutomation({
        name: 'A',
        projectPath: '/tmp/proj',
        schedule: { kind: 'interval', expr: '600000', tz: 'system' },
        prompt: 'hi',
        skills: ['demo-skill'],
      }),
    ).rejects.toThrow(/at most one of prompt/);

    hostRpcMock.mockRejectedValue(new Error('review item already resolved'));
    await expect(extSource.resolveReview('review_1', 'approve')).rejects.toThrow(/already resolved/);
  });
});
