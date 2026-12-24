import { useState } from 'react';
import { DiffViewer } from './DiffViewer';

export interface ApprovalRequestData {
  request_id: string;
  tool_name: string;
  summary: string;
  command?: string;
  path?: string;
  reason?: string;
  diff_preview?: string;
}

export type ApprovalDecision = 'allow_once' | 'allow_session' | 'deny';

interface ApprovalCardProps {
  request: ApprovalRequestData;
  busy?: boolean;
  onRespond: (decision: ApprovalDecision, feedback: string) => void;
}

export function ApprovalCard({ request, busy = false, onRespond }: ApprovalCardProps) {
  const [feedback, setFeedback] = useState('');

  return (
    <div className="approval-card" role="alertdialog" aria-label="Tool execution approval">
      <div className="approval-head">
        <span className="approval-badge">Approval required</span>
        <strong>{request.tool_name}</strong>
        <span className="muted">{request.reason || request.summary}</span>
      </div>
      {request.command && (
        <pre className="approval-cmd">
          <code>{request.command}</code>
        </pre>
      )}
      {request.path && (
        <div className="approval-path muted-mono">Target file: {request.path}</div>
      )}
      {request.diff_preview && (
        <DiffViewer diff={request.diff_preview} title="Change preview" defaultOpen />
      )}
      <div className="approval-actions">
        <input
          type="text"
          className="approval-feedback"
          placeholder="Optional feedback when rejecting…"
          value={feedback}
          disabled={busy}
          onChange={(e) => setFeedback(e.target.value)}
        />
        <button
          type="button"
          className="btn-primary btn-sm"
          disabled={busy}
          onClick={() => onRespond('allow_once', '')}
        >
           Allow once
        </button>
        <button
          type="button"
          className="btn-secondary btn-sm"
          disabled={busy}
          onClick={() => onRespond('allow_session', '')}
        >
           Allow similar for this session
        </button>
        <button
          type="button"
          className="btn-danger btn-sm"
          disabled={busy}
          onClick={() => onRespond('deny', feedback.trim())}
        >
           Deny
        </button>
      </div>
    </div>
  );
}
