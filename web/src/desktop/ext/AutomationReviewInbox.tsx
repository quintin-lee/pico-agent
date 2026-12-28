import { useCallback, useEffect, useMemo, useState } from 'react';
import { LOCAL_CONNECTION_ID, threadKey } from '../model/normalize';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import {
  buildInbox, filterInbox, inboxSummary, upsertRun,
  type InboxEntry, type InboxFilter,
} from './automationInbox';
import { extSource } from './extSource';
import type { AutomationDef, ReviewItem, RunRecord } from './extTypes';

interface Props {
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

const FILTERS: { id: InboxFilter; label: string }[] = [
  { id: 'attention', label: 'Attention' },
  { id: 'pending', label: 'Pending' },
  { id: 'running', label: 'Running' },
  { id: 'all', label: 'All' },
];

const RUN_CAP = 100;

export function AutomationReviewInbox({ onToast }: Props) {
  const { state, localSource, selectThread } = useDesktopStore();
  const caps = state.connections[LOCAL_CONNECTION_ID]?.capabilities;
  const enabled = caps ? caps.automations !== false : true;

  const [reviews, setReviews] = useState<ReviewItem[]>([]);
  const [runs, setRuns] = useState<RunRecord[]>([]);
  const [automations, setAutomations] = useState<AutomationDef[]>([]);
  const [filter, setFilter] = useState<InboxFilter>('attention');

  const reload = useCallback(async () => {
    try {
      const [revs, runList, auts] = await Promise.all([
        extSource.listReviews({}),
        extSource.listAutomationRuns({ limit: RUN_CAP }),
        extSource.listAutomations(),
      ]);
      setReviews(revs); setRuns(runList); setAutomations(auts);
    } catch (e) {
      onToast('error', e instanceof Error ? e.message : 'Failed to load automation inbox');
    }
  }, [onToast]);

  useEffect(() => { if (enabled) void reload(); }, [enabled, reload]);

  useEffect(() => {
    if (!enabled) return;
    return localSource.subscribeHostEvents((ev) => {
      if (ev.method === 'workspace/automation/runUpdated') {
        const params = ev.params as { run?: RunRecord } | undefined;
        if (params?.run) {
          // Hot path: merge the pushed snapshot instead of refetching everything.
          setRuns((prev) => upsertRun(prev, params.run as RunRecord));
        } else {
          void reload();
        }
      } else if (ev.method === 'workspace/review/updated' || ev.method === 'workspace/automation/heartbeat') {
        void reload();
      }
    });
  }, [enabled, localSource, reload]);

  const entries = useMemo(() => buildInbox(reviews, runs, automations), [reviews, runs, automations]);
  const visible = useMemo(() => filterInbox(entries, filter), [entries, filter]);
  const summary = useMemo(() => inboxSummary(entries), [entries]);

  const handleResolve = async (id: string, action: 'approve' | 'reject' | 'skip') => {
    try {
      await extSource.resolveReview(id, action);
      onToast('success', `Review ${action}d`);
      await reload();
    } catch (e) {
      onToast('error', e instanceof Error ? e.message : 'Resolve failed');
    }
  };

  const openThread = (entry: InboxEntry) => {
    if (!entry.threadId) return;
    /* Prefer the store-known thread (fresh title/runtime); fall back to a
     * minimal stub whose key still selects the thread for readThread. */
    const key = threadKey({ connectionId: LOCAL_CONNECTION_ID, threadId: entry.threadId });
    const known = state.threads[key];
    if (known) {
      void selectThread(known);
      return;
    }
    void selectThread({
      ref: { connectionId: LOCAL_CONNECTION_ID, threadId: entry.threadId },
      projectId: '',
      title: entry.title,
      createdAt: 0,
      updatedAt: 0,
      pinned: false,
      archived: false,
      runtime: 'idle',
    });
  };

  if (!enabled) {
    return (
      <main className="ds-main ds-ext-page">
        <header className="ds-ext-head"><div><h2>Automation inbox</h2>
          <p className="ds-muted">The inbox requires the local thread host connection.</p></div></header>
      </main>
    );
  }

  return (
    <main className="ds-main ds-ext-page">
      <header className="ds-ext-head">
        <div>
          <h2>Automation inbox</h2>
          <p className="ds-muted">
            Unified review queue across all automation runs.
            <span className="ds-badge">{summary.needsReview} to review</span>
            <span className="ds-badge">{summary.running} running</span>
            {summary.failed > 0 && <span className="ds-badge">{summary.failed} failed</span>}
          </p>
        </div>
        <div className="ds-ext-head-actions">
          <button type="button" className="ds-btn" onClick={() => void reload()}>Refresh</button>
        </div>
      </header>

      <div className="ds-badge-row">
        {FILTERS.map((f) => (
          <button
            key={f.id}
            type="button"
            className={`ds-mini-btn ${filter === f.id ? 'is-active' : ''}`}
            onClick={() => setFilter(f.id)}
          >
            {f.label}
          </button>
        ))}
      </div>

      <div className="ds-list-stack">
        {visible.length === 0 && <p className="ds-muted ds-small">Nothing in this view.</p>}
        {visible.map((entry) => (
          <div key={entry.key} className="ds-mem-item">
            <div className="ds-badge-row">
              <strong>{entry.title}</strong>
              <span className="ds-badge">{entry.statusLabel}</span>
              <span className="ds-badge">{entry.automationName}</span>
              <span className="ds-muted ds-small">{new Date(entry.timeMs).toLocaleString()}</span>
            </div>
            {entry.detail && (
              <div className={entry.failed ? 'ds-error-text ds-small' : 'ds-mem-content'}>
                {entry.detail}
              </div>
            )}
            <div className="ds-card-actions">
              {entry.kind === 'review' && entry.needsReview && (
                <>
                  <button type="button" className="ds-mini-btn" onClick={() => void handleResolve(entry.reviewId, 'approve')}>Approve</button>
                  <button type="button" className="ds-mini-btn" onClick={() => void handleResolve(entry.reviewId, 'reject')}>Reject</button>
                  <button type="button" className="ds-mini-btn" onClick={() => void handleResolve(entry.reviewId, 'skip')}>Skip</button>
                </>
              )}
              {entry.threadId && (
                <button type="button" className="ds-mini-btn" onClick={() => openThread(entry)}>Open thread</button>
              )}
            </div>
          </div>
        ))}
      </div>
    </main>
  );
}