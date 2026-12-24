import { useCallback, useEffect, useRef, useState } from 'react';
import { Markdown } from '../../chat/Markdown';
import {
  ApprovalCard,
  type ApprovalDecision,
  type ApprovalRequestData,
} from './ApprovalCard';
import { DiffViewer } from './DiffViewer';
import type { UserInputRequestData } from '../localAgent';
import { isToolError, summarizeToolArgs, type WorkbenchMsg } from '../workbenchTypes';

interface WorkbenchTimelineProps {
  workspaceRoot: string;
  workspaceInput: string;
  messages: WorkbenchMsg[];
  pendingApproval: ApprovalRequestData | null;
  approvalBusy: boolean;
  onApproval: (decision: ApprovalDecision, feedback: string) => void;
  pendingInput: UserInputRequestData | null;
  inputAnswers: Record<string, string>;
  inputBusy: boolean;
  onInputAnswerChange: (questionId: string, value: string) => void;
  onSubmitUserInput: (cancelled: boolean) => void;
  retryNotice: string;
  error: string;
  lastFailedPrompt: string;
  running: boolean;
  engineReady: boolean;
  onRetryPrompt: (prompt: string) => void;
  scrollToBottomSignal: number;
}

export function WorkbenchTimeline({
  workspaceRoot,
  workspaceInput,
  messages,
  pendingApproval,
  approvalBusy,
  onApproval,
  pendingInput,
  inputAnswers,
  inputBusy,
  onInputAnswerChange,
  onSubmitUserInput,
  retryNotice,
  error,
  lastFailedPrompt,
  running,
  engineReady,
  onRetryPrompt,
  scrollToBottomSignal,
}: WorkbenchTimelineProps) {
  const [showScrollBottom, setShowScrollBottom] = useState(false);
  const scrollRef = useRef<HTMLDivElement>(null);
  const stickToBottomRef = useRef(true);

  const scrollToEnd = useCallback((force = false) => {
    const el = scrollRef.current;
    if (!el) return;
    if (force || stickToBottomRef.current) {
      el.scrollTop = el.scrollHeight;
      if (force) {
        stickToBottomRef.current = true;
        setShowScrollBottom(false);
      }
    }
  }, []);

  const handleTimelineScroll = useCallback(() => {
    const el = scrollRef.current;
    if (!el) return;
    const distance = el.scrollHeight - el.scrollTop - el.clientHeight;
    const atBottom = distance < 48;
    stickToBottomRef.current = atBottom;
    setShowScrollBottom(!atBottom);
  }, []);

  useEffect(() => {
    scrollToEnd(false);
  }, [messages, pendingApproval, scrollToEnd]);

  useEffect(() => {
    if (scrollToBottomSignal > 0) {
      scrollToEnd(true);
    }
  }, [scrollToBottomSignal, scrollToEnd]);

  return (
    <div className="workbench-timeline" ref={scrollRef} onScroll={handleTimelineScroll}>
      {messages.length === 0 && (
        <div className="wb-empty">
          <h3>pico-agent local coding workspace</h3>
          <p className="muted">
            Current directory: <code>{workspaceRoot || workspaceInput}</code>
          </p>
          <p className="muted">
            Built-in tools: <code>read_file</code> · <code>find_files</code> ·{' '}
            <code>search_files</code> · <code>apply_patch</code> · <code>shell_exec</code> ·{' '}
            <code>shell_start</code> · <code>delegate_task</code> · <code>update_plan</code>
          </p>
        </div>
      )}

      {messages.map((m) =>
        m.role === 'compact' ? (
          <div key={m.key} className="wb-msg-compact">
            <div className="wb-compact-divider">
              <span>
                ✦ Context compacted
                {m.compactMeta
                  ? ` · ${m.compactMeta.trigger}/${m.compactMeta.strategy} · ${m.compactMeta.messagesCompacted} ${m.compactMeta.strategy === 'micro' ? 'tool outputs' : 'messages'} · ~${m.compactMeta.tokensBefore} → ~${m.compactMeta.tokensAfter} tok`
                  : ''}
              </span>
            </div>
            {m.content.trim().length > 0 && (
              <details className="wb-compact-details">
                <summary>View compaction summary</summary>
                <Markdown content={m.content} />
              </details>
            )}
          </div>
        ) : (
          <div key={m.key} className={`wb-msg wb-msg-${m.role}`}>
            <div className="wb-msg-role">{m.role === 'user' ? 'You' : 'Agent'}</div>
            {m.thinking.trim().length > 0 && (
              <details className="wb-thinking">
                <summary>Reasoning process</summary>
                <pre>{m.thinking}</pre>
              </details>
            )}
            {m.tools.map((t) => {
              const hasErr = isToolError(t);
              const argSummary = summarizeToolArgs(t.arguments);
              const showArgs = Boolean(t.arguments && t.arguments.trim() !== '{}' && !t.diff);
              const showResult = Boolean(t.result && !t.diff);
              return (
                <details
                  key={t.id}
                  className={`wb-tool wb-tool-${t.status}${hasErr ? ' wb-tool-err' : ''}`}
                  open={t.status === 'running' || hasErr}
                >
                  <summary className="wb-tool-head">
                    <span className={`tool-state ${t.status === 'running' ? 'running' : hasErr ? 'err' : 'done'}`}>
                      {t.status === 'running' ? '⟳' : hasErr ? '✗' : '✓'}
                    </span>
                    <span className="wb-tool-name">{t.name}</span>
                    {t.status === 'running' ? (
                      <span className="muted-mono">Running…</span>
                    ) : argSummary ? (
                      <span className="wb-tool-summary">{argSummary}</span>
                    ) : null}
                  </summary>
                  <div className="wb-tool-body">
                    {t.diff && <DiffViewer diff={t.diff} title={t.diffPath || 'Patch Diff'} />}
                    {t.output && <pre className="terminal-output">{t.output}</pre>}
                    {showArgs && <pre className="wb-tool-args">{t.arguments}</pre>}
                    {showResult && <pre className="wb-tool-result">{t.result!.slice(0, 4000)}</pre>}
                  </div>
                </details>
              );
            })}
            {m.content && <Markdown content={m.content} />}
            {m.streaming && !m.content && m.tools.length === 0 && (
              <div className="muted">Thinking…</div>
            )}
          </div>
        ),
      )}

      {pendingApproval && (
        <ApprovalCard
          request={pendingApproval}
          busy={approvalBusy}
          onRespond={onApproval}
        />
      )}

      {pendingInput && (
        <div
          className="wb-approval-card"
          style={{ border: '1px solid var(--border)', borderRadius: 10, padding: 12, margin: '8px 0' }}
        >
          <div style={{ fontWeight: 600, marginBottom: 8 }}>Please confirm the following</div>
          {pendingInput.questions.map((q) => (
            <div key={q.id} style={{ marginBottom: 10 }}>
              <div style={{ fontSize: 13, fontWeight: 500 }}>
                {q.header ? `${q.header}: ` : ''}{q.question}
              </div>
              {q.options && q.options.length > 0 && (
                <div style={{ display: 'flex', flexWrap: 'wrap', gap: 6, marginTop: 6 }}>
                  {q.options.map((opt) => (
                    <button
                      key={opt.label}
                      type="button"
                      className={inputAnswers[q.id] === opt.label ? 'btn-primary btn-sm' : 'btn-secondary btn-sm'}
                      disabled={inputBusy}
                      title={opt.description || ''}
                      onClick={() => onInputAnswerChange(q.id, opt.label)}
                    >
                      {opt.label}
                    </button>
                  ))}
                </div>
              )}
              <input
                type="text"
                placeholder="Or type a custom response…"
                value={inputAnswers[q.id] || ''}
                disabled={inputBusy}
                style={{ marginTop: 6, width: '100%' }}
                onChange={(e) => onInputAnswerChange(q.id, e.target.value)}
              />
            </div>
          ))}
          <div style={{ display: 'flex', gap: 8 }}>
            <button
              type="button"
              className="btn-primary btn-sm"
              disabled={inputBusy}
              onClick={() => onSubmitUserInput(false)}
            >
               Submit answer
            </button>
            <button
              type="button"
              className="btn-secondary btn-sm"
              disabled={inputBusy}
              onClick={() => onSubmitUserInput(true)}
            >
               Cancel
            </button>
          </div>
        </div>
      )}

      {retryNotice && <div className="wb-error">{retryNotice}</div>}
      {error && (
        <div
          className="wb-error"
          style={{ display: 'flex', alignItems: 'center', justifyContent: 'space-between', gap: 12 }}
        >
          <span>{error}</span>
          {lastFailedPrompt && !running && engineReady && (
            <button
              type="button"
              className="btn-secondary btn-sm"
              onClick={() => onRetryPrompt(lastFailedPrompt)}
            >
               Retry
            </button>
          )}
        </div>
      )}
      {showScrollBottom && (
        <button
          type="button"
          className="btn-secondary btn-sm"
          style={{ position: 'sticky', bottom: 8, alignSelf: 'flex-end', zIndex: 10 }}
          onClick={() => scrollToEnd(true)}
        >
           Back to bottom
        </button>
      )}
    </div>
  );
}
