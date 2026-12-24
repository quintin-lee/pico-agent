import type { Message } from '../api/types';
import { DiffViewer } from '../coding/components/DiffViewer';
import { formatPrettyJson, summarizeToolArgs } from './chatUtils';
import { Markdown } from './Markdown';

interface ChatMessageItemProps {
  message: Message;
  itemKey: string;
  isEditing: boolean;
  editingContent: string;
  isLastAssistant: boolean;
  streaming: boolean;
  copied: boolean;
  onEditingContentChange: (value: string) => void;
  onCommitEdit: (msg: Message) => void;
  onCancelEdit: () => void;
  onCopy: (key: string, text: string) => void;
  onStartEdit: (msg: Message) => void;
  onRegenerate: () => void;
}

export function ChatMessageItem({
  message: m,
  itemKey: key,
  isEditing,
  editingContent,
  isLastAssistant,
  streaming,
  copied,
  onEditingContentChange,
  onCommitEdit,
  onCancelEdit,
  onCopy,
  onStartEdit,
  onRegenerate,
}: ChatMessageItemProps) {
  const isUser = m.role === 'user';
  const hasThinking = Boolean(m.thinking_content?.trim());
  const hasTools = Boolean(m._toolCalls && m._toolCalls.length > 0);
  const hasMemories = Boolean(m._memoryRefs && m._memoryRefs.length > 0);

  return (
    <article className={`msg-row ${isUser ? 'msg-user' : 'msg-assistant'}`}>
      <div className="msg-bubble">
        {isEditing ? (
          <div className="edit-box">
            <textarea
              value={editingContent}
              rows={3}
              autoFocus
              onChange={(e) => onEditingContentChange(e.target.value)}
              onKeyDown={(e) => {
                if (
                  e.key === 'Enter' &&
                  !e.shiftKey &&
                  !e.nativeEvent.isComposing
                ) {
                  e.preventDefault();
                  onCommitEdit(m);
                } else if (e.key === 'Escape') {
                  onCancelEdit();
                }
              }}
            />
            <div className="edit-actions">
              <button
                type="button"
                className="btn-primary btn-sm"
                onClick={() => onCommitEdit(m)}
              >
                 Save and resend
              </button>
              <button
                type="button"
                className="btn-secondary btn-sm"
                onClick={onCancelEdit}
              >
                 Cancel
              </button>
            </div>
          </div>
        ) : (
          <>
            {!isUser && hasThinking && (
              <details className="thinking-box">
                <summary>
                  {m._streaming && !m.content ? 'Thinking...' : 'Reasoning process'}
                </summary>
                <div className="thinking-body">{m.thinking_content}</div>
              </details>
            )}

            {!isUser && hasTools && (
              <div className="tool-calls-list">
                {m._toolCalls!.map((tc) => {
                  const argSummary = summarizeToolArgs(tc.arguments);
                  const hasArgs = Boolean(tc.arguments && tc.arguments.trim() !== '{}');
                  return (
                    <details key={tc.id} className="tool-card">
                      <summary>
                        <span
                          className={`tool-state ${tc.status === 'running' ? 'running' : 'done'}`}
                        >
                          {tc.status === 'running' ? '⟳' : '✓'}
                        </span>
                        <span className="tool-name">{tc.name}</span>
                        {tc.status === 'running' ? (
                          <span className="muted">Running</span>
                        ) : argSummary ? (
                          <span className="tool-arg-summary">{argSummary}</span>
                        ) : null}
                      </summary>
                      <div className="tool-detail">
                        {hasArgs && (
                          <div>
                            <span className="tool-label">Arguments</span>
                            <pre>{formatPrettyJson(tc.arguments)}</pre>
                          </div>
                        )}
                        {tc.output && (
                          <pre className="terminal-output">{tc.output}</pre>
                        )}
                        {tc.diff && (
                          <DiffViewer diff={tc.diff} title={tc.diffPath || 'Diff'} />
                        )}
                        {tc.result !== undefined && (
                          <div>
                            <span className="tool-label">Result</span>
                            <pre>{formatPrettyJson(tc.result)}</pre>
                          </div>
                        )}
                      </div>
                    </details>
                  );
                })}
              </div>
            )}

            {!isUser && hasMemories && (
              <details className="memory-pill-wrap">
                <summary>Referenced {m._memoryRefs!.length} memories</summary>
                <ul className="memory-list">
                  {m._memoryRefs!.map((mem, idx) => (
                    <li key={mem.id ?? idx}>
                      <strong>{mem.title || mem.category || `Memory ${idx + 1}`}</strong>
                      {(mem.summary || mem.content) && (
                        <p>{mem.summary || mem.content}</p>
                      )}
                    </li>
                  ))}
                </ul>
              </details>
            )}

            {isUser ? (
              <div className="user-text">{m.content}</div>
            ) : m.content ? (
              <Markdown content={m.content} />
            ) : m._streaming ? (
              <div className="typing-indicator" aria-label="Generating">
                <span />
                <span />
                <span />
              </div>
            ) : null}

            {!m._streaming && (m.content || m.thinking_content) && (
              <div className="msg-footer">
                <div className="msg-meta">
                  {!isUser && m.model && <span>{m.model}</span>}
                  {!isUser && m._stats?.total_tokens ? (
                    <span>{m._stats.total_tokens} tok</span>
                  ) : null}
                  {!isUser && m._stats?.elapsed_ms ? (
                    <span>{(m._stats.elapsed_ms / 1000).toFixed(1)}s</span>
                  ) : null}
                </div>
                <div className="msg-actions">
                  <button
                    type="button"
                    className="msg-action-btn"
                    onClick={() => onCopy(key, m.content)}
                  >
                    {copied ? 'Copied' : 'Copy'}
                  </button>
                  {isUser && m.id > 0 && !streaming && (
                    <button
                      type="button"
                      className="msg-action-btn"
                      onClick={() => onStartEdit(m)}
                    >
                       Edit
                    </button>
                  )}
                  {isLastAssistant && !streaming && (
                    <button
                      type="button"
                      className="msg-action-btn"
                      onClick={onRegenerate}
                    >
                       Regenerate
                    </button>
                  )}
                </div>
              </div>
            )}
          </>
        )}
      </div>
    </article>
  );
}
