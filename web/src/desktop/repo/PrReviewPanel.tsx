import { useCallback, useEffect, useState } from 'react';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { repoSource } from './repoSource';
import type { PrReviewEvent, PrStatusResponse, PrSummary, PrViewResponse } from './repoTypes';

interface Props {
  projectId: string;
  threadId: string;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function PrReviewPanel({ projectId, threadId, onToast }: Props) {
  const { dispatch, selectThread, sendTurnToActive, insertIntoComposer } = useDesktopStore();
  const [status, setStatus] = useState<PrStatusResponse | null>(null);
  const [loading, setLoading] = useState(false);
  const [selected, setSelected] = useState<PrViewResponse | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [commentBody, setCommentBody] = useState('');
  const [reviewEvent, setReviewEvent] = useState<PrReviewEvent>('comment');
  const [reviewBody, setReviewBody] = useState('');
  const [busy, setBusy] = useState(false);

  const loadStatus = useCallback(async () => {
    setLoading(true);
    setError(null);
    try {
      const res = await repoSource.prStatus({ projectId, threadId });
      setStatus(res);
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setLoading(false);
    }
  }, [projectId, threadId]);

  useEffect(() => {
    void loadStatus();
  }, [loadStatus]);

  const openPr = async (num: number) => {
    setLoading(true);
    setError(null);
    try {
      const res = await repoSource.prView({ projectId, threadId }, num);
      setSelected(res);
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setLoading(false);
    }
  };

  const handleCheckout = async (num: number) => {
    setBusy(true);
    try {
      const res = await repoSource.prCheckout({ projectId }, num, true, true);
      onToast('success', `Checked out PR #${num} in worktree`);
      if (res.thread) {
        dispatch({ type: 'threads/upsert', thread: res.thread });
        await selectThread(res.thread);
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'PR checkout failed');
    } finally {
      setBusy(false);
    }
  };

  const handleComment = async () => {
    if (!selected || !commentBody.trim()) return;
    setBusy(true);
    try {
      await repoSource.prComment({ projectId, threadId }, selected.pr.number, commentBody.trim());
      setCommentBody('');
      onToast('success', `Commented on PR #${selected.pr.number}`);
      await openPr(selected.pr.number);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Comment failed');
    } finally {
      setBusy(false);
    }
  };

  const handleReview = async () => {
    if (!selected) return;
    if (reviewEvent !== 'approve' && !reviewBody.trim()) {
      onToast('error', 'Review body is required for comment or request-changes');
      return;
    }
    setBusy(true);
    try {
      await repoSource.prReview({ projectId, threadId }, selected.pr.number, reviewEvent, reviewBody.trim() || undefined);
      setReviewBody('');
      onToast('success', `Submitted ${reviewEvent} review on PR #${selected.pr.number}`);
      await openPr(selected.pr.number);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Review submission failed');
    } finally {
      setBusy(false);
    }
  };

  const buildAiPrompt = (pv: PrViewResponse) => {
    const diffSlice = pv.diff.length > 24000 ? `${pv.diff.slice(0, 24000)}\n... [truncated]` : pv.diff;
    return `Please review GitHub PR #${pv.pr.number}: ${pv.pr.title}\nBranch: ${pv.pr.headRefName} -> ${pv.pr.baseRefName}\n\n${pv.pr.body ?? ''}\n\nDiff:\n\`\`\`diff\n${diffSlice}\n\`\`\``;
  };

  const renderPrCard = (pr: PrSummary, badge?: string) => (
    <button key={pr.number} type="button" className="ds-wt-card ds-pr-card" onClick={() => void openPr(pr.number)}>
      <div className="ds-wt-head">
        <span className="ds-wt-name">#{pr.number} {pr.title}</span>
        {badge && <span className="ds-meta-chip ds-chip-accent">{badge}</span>}
      </div>
      <div className="ds-wt-sub">
        <span>{pr.headRefName} → {pr.baseRefName}</span>
        <span className="ds-stat-add">+{pr.additions ?? 0}</span>
        <span className="ds-stat-del">-{pr.deletions ?? 0}</span>
      </div>
    </button>
  );

  if (selected) {
    const pr = selected.pr;
    return (
      <div className="ds-repo-panel">
        <div className="ds-repo-toolbar">
          <button type="button" className="ds-mini-btn" onClick={() => setSelected(null)}>← Back</button>
          <span className="ds-meta-chip">{pr.state}</span>
        </div>
        <div className="ds-repo-section">
          <div className="ds-card-title">#{pr.number} {pr.title}</div>
          <div className="ds-muted">{pr.headRefName} → {pr.baseRefName} · +{pr.additions ?? 0}/-{pr.deletions ?? 0}</div>
          {pr.body && <pre className="ds-mini-pre">{pr.body}</pre>}
          <div className="ds-btn-row">
            <button type="button" className="ds-btn ds-btn-primary ds-btn-xs" onClick={() => void sendTurnToActive([{ type: 'text', text: buildAiPrompt(selected) }])}>
              Review with AI
            </button>
            <button type="button" className="ds-btn ds-btn-xs" onClick={() => insertIntoComposer(buildAiPrompt(selected))}>
              Insert
            </button>
            <button type="button" className="ds-btn ds-btn-xs" disabled={busy} onClick={() => void handleCheckout(pr.number)}>
              Checkout WT
            </button>
          </div>
        </div>

        <div className="ds-repo-section">
          <div className="ds-card-title">Comment</div>
          <textarea className="ds-textarea" rows={2} value={commentBody} onChange={(e) => setCommentBody(e.target.value)} placeholder="Write a PR comment..." />
          <button type="button" className="ds-btn ds-btn-xs" disabled={busy || !commentBody.trim()} onClick={() => void handleComment()}>
            Post Comment
          </button>
        </div>

        <div className="ds-repo-section">
          <div className="ds-card-title">Submit Review</div>
          <select className="ds-input" value={reviewEvent} onChange={(e) => setReviewEvent(e.target.value as PrReviewEvent)}>
            <option value="comment">Comment</option>
            <option value="approve">Approve</option>
            <option value="request-changes">Request changes</option>
          </select>
          <textarea className="ds-textarea" rows={2} value={reviewBody} onChange={(e) => setReviewBody(e.target.value)} placeholder="Review summary..." />
          <button type="button" className="ds-btn ds-btn-primary ds-btn-xs" disabled={busy} onClick={() => void handleReview()}>
            Submit Review
          </button>
        </div>

        {selected.pr.reviews && selected.pr.reviews.length > 0 && (
          <div className="ds-repo-section">
            <div className="ds-card-title">Reviews ({selected.pr.reviews.length})</div>
            {selected.pr.reviews.map((r, i) => (
              <div key={i} className="ds-pr-note">
                <strong>{r.author?.login ?? 'user'}</strong> <span className="ds-meta-chip">{r.state}</span>
                {r.body && <div>{r.body}</div>}
              </div>
            ))}
          </div>
        )}
      </div>
    );
  }

  return (
    <div className="ds-repo-panel">
      <div className="ds-repo-toolbar">
        <strong>GitHub PRs</strong>
        <button type="button" className="ds-mini-btn" onClick={() => void loadStatus()} title="Refresh">&#x21bb;</button>
      </div>
      {error && <div className="ds-error-text">{error}</div>}
      {loading && !status && <div className="ds-muted">Checking GitHub CLI...</div>}
      {status && (!status.available || !status.authenticated) && (
        <div className="ds-empty-box">
          <p className="ds-muted">{status.reason || 'GitHub CLI is unavailable.'}</p>
        </div>
      )}
      {status?.available && status.authenticated && (
        <div className="ds-wt-list">
          {status.currentPr && renderPrCard(status.currentPr, 'current')}
          {status.pullRequests
            .filter((p) => p.number !== status.currentPr?.number)
            .map((p) => renderPrCard(p))}
          {!status.currentPr && status.pullRequests.length === 0 && (
            <p className="ds-muted">No open pull requests found.</p>
          )}
        </div>
      )}
    </div>
  );
}
