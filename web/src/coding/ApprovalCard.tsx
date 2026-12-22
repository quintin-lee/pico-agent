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
    <div className="approval-card" role="alertdialog" aria-label="工具执行审批">
      <div className="approval-head">
        <span className="approval-badge">需要审批</span>
        <strong>{request.tool_name}</strong>
        <span className="muted">{request.reason || request.summary}</span>
      </div>
      {request.command && (
        <pre className="approval-cmd">
          <code>{request.command}</code>
        </pre>
      )}
      {request.path && (
        <div className="approval-path muted-mono">目标文件：{request.path}</div>
      )}
      {request.diff_preview && (
        <DiffViewer diff={request.diff_preview} title="变更预览" defaultOpen />
      )}
      <div className="approval-actions">
        <input
          type="text"
          className="approval-feedback"
          placeholder="拒绝时可选填反馈意见…"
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
          允许一次
        </button>
        <button
          type="button"
          className="btn-secondary btn-sm"
          disabled={busy}
          onClick={() => onRespond('allow_session', '')}
        >
          本会话允许同类
        </button>
        <button
          type="button"
          className="btn-danger btn-sm"
          disabled={busy}
          onClick={() => onRespond('deny', feedback.trim())}
        >
          拒绝
        </button>
      </div>
    </div>
  );
}
