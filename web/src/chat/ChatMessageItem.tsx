import type { Message } from '../api/types';
import { ToolCallList } from '../components/ToolCallList';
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

            {!isUser && hasTools && <ToolCallList tools={m._toolCalls!} />}

            {!isUser && hasMemories && (
              <details className="memory-pill-wrap">
                <summary>Referenced {m._memoryRefs!.length} memories</summary>
                <ul className="memory-list">
                  {m._memoryRefs!.map((mem, idx) => (
                    <li key={mem.id ?? idx}>
                      <strong>
                        {mem.title || mem.memory_key || mem.category || mem.kind || `Memory ${idx + 1}`}
                      </strong>
                      {(mem.pinned || mem.stale || mem.match_mode || mem.kind) && (
                        <span>
                          {' '}
                          {[mem.kind, mem.match_mode, mem.pinned ? 'pinned' : '', mem.stale ? 'stale' : '']
                            .filter(Boolean)
                            .join(' · ')}
                        </span>
                      )}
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
