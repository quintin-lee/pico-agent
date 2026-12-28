import type { AutomationDef, ReviewItem, RunRecord } from './extTypes';

/**
 * Unified review inbox for automations.
 *
 * The host stores runs and review items in two separate stores; this module
 * joins them into one timeline so every automation outcome (pending, running,
 * failed, awaiting review, resolved) lands in a single sorted view.
 */

export type InboxFilter = 'attention' | 'pending' | 'running' | 'all';

export interface InboxEntry {
  /** `review:<id>` or `run:<id>` — stable React key. */
  key: string;
  /** Bare review id (empty for run entries) used by resolve actions. */
  reviewId: string;
  automationId: string;
  automationName: string;
  runId: string;
  threadId: string;
  /** Sort key: review creation, otherwise run start. */
  timeMs: number;
  /** Raw status from the host store (filter key). */
  status: string;
  /** Human-friendly status for display. */
  statusLabel: string;
  kind: 'review' | 'run';
  title: string;
  detail: string;
  /** Awaiting human decision — the actionable subset. */
  needsReview: boolean;
  /** Terminal run with an error worth attention. */
  failed: boolean;
}

const REVIEW_DECISION: Record<string, string> = {
  pending: 'awaiting review',
  approved: 'approved',
  rejected: 'rejected',
  skipped: 'skipped',
};

function reviewStatusLabel(status: string): string {
  return REVIEW_DECISION[status] ?? status;
}

export function automationLabel(automations: AutomationDef[], automationId: string): string {
  return automations.find((a) => a.id === automationId)?.name ?? automationId;
}

export function reviewEntry(v: ReviewItem, automationName: string): InboxEntry {
  return {
    key: `review:${v.id}`,
    reviewId: v.id,
    automationId: v.automationId,
    automationName,
    runId: v.runId,
    threadId: v.threadId,
    timeMs: v.createdMs,
    status: v.status,
    statusLabel: reviewStatusLabel(v.status),
    kind: 'review',
    title: v.title || 'Review proposal',
    detail: v.content,
    needsReview: v.status === 'pending',
    failed: false,
  };
}

export function runEntry(r: RunRecord, automationName: string): InboxEntry {
  const failed = r.status === 'failed' || Boolean(r.error);
  return {
    key: `run:${r.id}`,
    reviewId: '',
    automationId: r.automationId,
    automationName,
    runId: r.id,
    threadId: r.threadId,
    timeMs: r.startedMs,
    status: r.status,
    statusLabel: r.status,
    kind: 'run',
    title: `Run ${r.id}`,
    detail: r.error || r.summary || '',
    needsReview: false,
    failed,
  };
}

export function buildInbox(
  reviews: ReviewItem[],
  runs: RunRecord[],
  automations: AutomationDef[],
): InboxEntry[] {
  const entries = [
    ...reviews.map((v) => reviewEntry(v, automationLabel(automations, v.automationId))),
    ...runs.map((r) => runEntry(r, automationLabel(automations, r.automationId))),
  ];
  entries.sort((a, b) => b.timeMs - a.timeMs);
  return entries;
}

export function filterInbox(entries: InboxEntry[], filter: InboxFilter): InboxEntry[] {
  switch (filter) {
    case 'attention':
      return entries.filter((e) => e.needsReview || e.failed);
    case 'pending':
      return entries.filter((e) => e.status === 'pending');
    case 'running':
      // Anything still in flight: running/pending runs and awaiting reviews.
      return entries.filter((e) => e.needsReview || e.status === 'running');
    default:
      return entries;
  }
}

/**
 * Merge a fresh runUpdated snapshot into the already-seen run list without a
 * refetch: replace by id when known, otherwise insert and keep newest-first.
 */
export function upsertRun(runs: RunRecord[], incoming: RunRecord): RunRecord[] {
  const idx = runs.findIndex((r) => r.id === incoming.id);
  if (idx === -1) {
    return [incoming, ...runs].sort((a, b) => b.startedMs - a.startedMs);
  }
  const next = runs.slice();
  next[idx] = incoming;
  return next;
}

export function inboxSummary(entries: InboxEntry[]): {
  needsReview: number;
  failed: number;
  running: number;
} {
  return {
    needsReview: entries.filter((e) => e.needsReview).length,
    failed: entries.filter((e) => e.failed).length,
    running: entries.filter((e) => e.kind === 'run' && (e.status === 'pending' || e.status === 'running')).length,
  };
}