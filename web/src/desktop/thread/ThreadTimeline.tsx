import { useEffect, useRef, useState } from 'react';
import { copyText } from '../../platform';
import { Markdown } from '../../chat/Markdown';
import { ApprovalCard } from '../../coding/components/ApprovalCard';
import { ToolCallList } from '../../components/ToolCallList';
import type {
  PendingApproval,
  PendingElicitation,
  PendingUserInput,
  ThreadMessage,
} from '../model/types';

interface Props {
  messages: ThreadMessage[];
  loading: boolean;
  error?: string;
  pendingApproval?: PendingApproval;
  pendingInput?: PendingUserInput;
  pendingElicitation?: PendingElicitation;
  onRetry?: () => void;
  onApproval: (decision: 'deny' | 'allow_once' | 'allow_session', feedback?: string) => void;
  onInputSubmit: (answers: Record<string, string>, cancelled: boolean) => void;
  onElicitationSubmit: (action: 'accept' | 'decline' | 'cancel', content?: unknown) => void;
}

function AssistantMessageBody({ m }: { m: ThreadMessage }) {
  const [copied, setCopied] = useState(false);
  const thinking = m.thinkingContent?.trim();

  async function onCopy() {
    const ok = await copyText(m.content);
    if (ok) {
      setCopied(true);
      window.setTimeout(() => setCopied(false), 1800);
    }
  }

  return (
    <>
      {thinking && (
        <details className="ds-thinking" open={Boolean(m.streaming && !m.content)}>
          <summary>
            {m.streaming && !m.content ? 'Thinking…' : `Reasoning${m.model ? ` · ${m.model}` : ''}`}
          </summary>
          <div className="ds-thinking-body">{m.thinkingContent}</div>
        </details>
      )}
      {m.content ? (
        <>
          <Markdown content={m.content} />
          {!m.streaming && (
            <div className="ds-msg-footer">
              {m.model && <span className="ds-msg-meta">{m.model}</span>}
              <button
                type="button"
                className="ds-msg-action-btn"
                onClick={() => void onCopy()}
              >
                {copied ? 'Copied' : 'Copy'}
              </button>
            </div>
          )}
        </>
      ) : m.streaming ? (
        <div className="typing-indicator" aria-label="Generating">
          <span />
          <span />
          <span />
        </div>
      ) : null}
    </>
  );
}

export function ThreadTimeline({
  messages,
  loading,
  error,
  pendingApproval,
  pendingInput,
  pendingElicitation,
  onRetry,
  onApproval,
  onInputSubmit,
  onElicitationSubmit,
}: Props) {
  const endRef = useRef<HTMLDivElement | null>(null);
  const [answers, setAnswers] = useState<Record<string, string>>({});
  const [elicitText, setElicitText] = useState('');

  useEffect(() => {
    endRef.current?.scrollIntoView({ behavior: 'smooth', block: 'end' });
  }, [messages.length, pendingApproval, pendingInput, pendingElicitation]);

  if (loading && messages.length === 0) {
    return (
      <div className="ds-timeline" role="status" aria-label="Loading thread history">
        <div className="ds-skeleton-row" />
        <div className="ds-skeleton-row" />
        <div className="ds-skeleton-row" />
      </div>
    );
  }

  return (
    <div className="ds-timeline">
      {messages.length === 0 && !error && (
        <div className="ds-state-center ds-muted">No messages yet. Start the conversation below.</div>
      )}
      {messages.map((m) => (
        <article key={m.id} className={`ds-msg ds-msg-${m.role}`}>
          <div className="ds-msg-role">{m.role}</div>
          {m.toolCalls && m.toolCalls.length > 0 && (
            <ToolCallList
              tools={m.toolCalls.map((tc) => ({
                ...tc,
                status: tc.status === 'running' ? 'running' : 'done',
              }))}
            />
          )}
          {m.role === 'assistant' ? (
            (m.content || m.thinkingContent || m.streaming) && <AssistantMessageBody m={m} />
          ) : (
            m.content && <div className="ds-msg-text">{m.content}</div>
          )}
        </article>
      ))}

      {pendingApproval && (
        <div className="ds-interaction-box">
          <ApprovalCard
            request={{
              request_id: pendingApproval.request_id,
              tool_name: pendingApproval.tool_name,
              summary: pendingApproval.summary,
              command: pendingApproval.command,
              path: pendingApproval.path,
              reason: pendingApproval.reason,
              diff_preview: pendingApproval.diff_preview,
            }}
            busy={false}
            onRespond={(decision, feedback) => onApproval(decision, feedback)}
          />
        </div>
      )}

      {pendingInput && (
        <div className="ds-interaction-box ds-input-card" role="dialog" aria-label="User input requested">
          <div className="ds-card-title">Input requested</div>
          {pendingInput.questions.map((q) => (
            <label key={q.id} className="ds-input-field">
              <span>{q.header ? `${q.header}: ` : ''}{q.question}</span>
              <input
                value={answers[q.id] ?? ''}
                onChange={(e) => setAnswers((prev) => ({ ...prev, [q.id]: e.target.value }))}
                placeholder="Type your answer..."
              />
            </label>
          ))}
          <div className="ds-card-actions">
            <button type="button" className="ds-btn" onClick={() => onInputSubmit({}, true)}>Cancel</button>
            <button
              type="button"
              className="ds-btn ds-btn-primary"
              onClick={() => {
                onInputSubmit(answers, false);
                setAnswers({});
              }}
            >
              Submit
            </button>
          </div>
        </div>
      )}

      {pendingElicitation && (
        <div className="ds-interaction-box ds-input-card" role="dialog" aria-label="MCP elicitation">
          <div className="ds-card-title">MCP Elicitation ({pendingElicitation.serverName})</div>
          {pendingElicitation.message && <p className="ds-muted">{pendingElicitation.message}</p>}
          <textarea
            rows={3}
            value={elicitText}
            onChange={(e) => setElicitText(e.target.value)}
            placeholder="Optional JSON or text response..."
          />
          <div className="ds-card-actions">
            <button type="button" className="ds-btn" onClick={() => onElicitationSubmit('decline')}>Decline</button>
            <button type="button" className="ds-btn" onClick={() => onElicitationSubmit('cancel')}>Cancel</button>
            <button
              type="button"
              className="ds-btn ds-btn-primary"
              onClick={() => {
                let parsed: unknown = elicitText ? { value: elicitText } : undefined;
                if (elicitText.trim().startsWith('{')) {
                  try { parsed = JSON.parse(elicitText); } catch { /* keep raw */ }
                }
                onElicitationSubmit('accept', parsed);
                setElicitText('');
              }}
            >
              Accept
            </button>
          </div>
        </div>
      )}

      {error && (
        <div className="ds-error-banner">
          <span>{error}</span>
          {onRetry && (
            <button type="button" className="ds-btn" onClick={onRetry}>Retry</button>
          )}
        </div>
      )}
      <div ref={endRef} />
    </div>
  );
}