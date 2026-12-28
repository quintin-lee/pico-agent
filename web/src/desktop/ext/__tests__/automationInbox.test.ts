import { describe, expect, it } from 'vitest';

import {
  automationLabel,
  buildInbox,
  filterInbox,
  inboxSummary,
  runEntry,
  upsertRun,
} from '../automationInbox';
import type { AutomationDef, ReviewItem, RunRecord } from '../extTypes';

function automation(id: string, name: string): AutomationDef {
  return {
    id, name, projectPath: '/tmp/p', schedule: { kind: 'interval', expr: '60000' },
    prompt: '', skills: [], threadTemplateId: '', worktree: { mode: 'project' },
    model: '', enabled: true, nextRunMs: 0, lastRunMs: 0,
  };
}

function review(id: string, overrides: Partial<ReviewItem> = {}): ReviewItem {
  return {
    id, automationId: 'auto_1', runId: 'run_1', threadId: 'th_1',
    title: 'Proposal', content: 'body', createdMs: 2_000, status: 'pending', resolvedMs: 0,
    ...overrides,
  };
}

function run(id: string, overrides: Partial<RunRecord> = {}): RunRecord {
  return {
    id, automationId: 'auto_1', startedMs: 1_000, finishedMs: 0, status: 'running',
    threadId: 'th_1', worktree: { name: '', removed: false }, summary: '', error: '',
    ...overrides,
  };
}

describe('automationInbox', () => {
  it('resolves automation labels with id fallback', () => {
    const auts = [automation('auto_1', 'Nightly docs')];
    expect(automationLabel(auts, 'auto_1')).toBe('Nightly docs');
    expect(automationLabel(auts, 'auto_x')).toBe('auto_x');
  });

  it('builds a newest-first merged inbox', () => {
    const auts = [automation('auto_1', 'A'), automation('auto_2', 'B')];
    const entries = buildInbox(
      [review('rev_1', { createdMs: 5_000 })],
      [run('run_1', { startedMs: 3_000, automationId: 'auto_2' })],
      auts,
    );
    expect(entries.map((e) => e.key)).toEqual(['review:rev_1', 'run:run_1']);
    expect(entries[1].automationName).toBe('B');
    expect(entries[0].reviewId).toBe('rev_1');
    expect(entries[1].reviewId).toBe('');
  });

  it('marks actionable entries and summaries', () => {
    const entries = buildInbox(
      [review('rev_1'), review('rev_2', { status: 'approved', resolvedMs: 6_000 })],
      [
        run('run_ok', { status: 'done', summary: 'all good' }),
        run('run_bad', { status: 'failed', error: 'boom' }),
        run('run_live', { status: 'pending' }),
      ],
      [automation('auto_1', 'A')],
    );
    const summary = inboxSummary(entries);
    expect(summary.needsReview).toBe(1);
    expect(summary.failed).toBe(1);
    expect(summary.running).toBe(1);
  });

  it('treats runs with an error payload as failed', () => {
    const entry = runEntry(run('run_1', { status: 'done', error: 'partial failure' }), 'A');
    expect(entry.failed).toBe(true);
  });

  it('filters attention, pending, running and all', () => {
    const entries = buildInbox(
      [review('rev_1'), review('rev_2', { status: 'skipped' })],
      [run('run_live', { status: 'running' }), run('run_old', { status: 'done' })],
      [automation('auto_1', 'A')],
    );
    // Attention = actionable only: pending reviews and failed runs.
    expect(filterInbox(entries, 'attention').map((e) => e.key)).toEqual(['review:rev_1']);
    expect(filterInbox(entries, 'pending').map((e) => e.key)).toEqual(['review:rev_1']);
    expect(entries.find((e) => e.key === 'review:rev_1')?.statusLabel).toBe('awaiting review');
    // In-flight view: running runs plus reviews still awaiting a decision.
    expect(filterInbox(entries, 'running').map((e) => e.key)).toEqual([
      'review:rev_1', 'run:run_live',
    ]);
    expect(filterInbox(entries, 'all')).toHaveLength(4);
  });

  it('merges pushed run snapshots without duplicates', () => {
    const initial = [run('run_a', { startedMs: 2_000 }), run('run_b', { startedMs: 1_000 })];
    const updated = upsertRun(initial, run('run_a', { status: 'done', finishedMs: 4_000 }));
    expect(updated).toHaveLength(2);
    expect(updated.find((r) => r.id === 'run_a')?.status).toBe('done');

    const inserted = upsertRun(updated, run('run_c', { startedMs: 3_000 }));
    expect(inserted.map((r) => r.id)).toEqual(['run_c', 'run_a', 'run_b']);
  });
});