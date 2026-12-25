import { useEffect, useState } from 'react';
import { extSource } from './extSource';
import type { ProactiveSuggestion } from './extTypes';

interface Props {
  projectId: string;
  threadId: string;
  refreshTick: number;
  onInsertPrompt: (text: string) => void;
  onAction: (action: string) => void;
  onDismiss: () => void;
}

export function ProactiveSuggestionsBar({
  projectId,
  threadId,
  refreshTick,
  onInsertPrompt,
  onAction,
  onDismiss,
}: Props) {
  const [items, setItems] = useState<ProactiveSuggestion[]>([]);

  useEffect(() => {
    let cancelled = false;
    void extSource
      .getSuggestions({ projectId, threadId })
      .then((list) => {
        if (!cancelled) setItems(list);
      })
      .catch(() => {
        if (!cancelled) setItems([]);
      });
    return () => {
      cancelled = true;
    };
  }, [projectId, threadId, refreshTick]);

  if (items.length === 0) return null;

  return (
    <div className="ds-suggest-bar" aria-label="Suggestions">
      <div className="ds-suggest-chips">
        {items.map((s) => (
          <button
            key={s.id}
            type="button"
            className={`ds-suggest-chip kind-${s.kind}`}
            title={s.subtitle}
            onClick={() => {
              if (s.kind === 'action' && s.action) onAction(s.action);
              else if (s.prompt) onInsertPrompt(s.prompt);
            }}
          >
            <span className="ds-suggest-kind">
              {s.kind === 'skill' ? '$' : s.kind === 'action' ? '→' : '✦'}
            </span>
            <span>{s.title}</span>
          </button>
        ))}
      </div>
      <button
        type="button"
        className="ds-icon-btn"
        title="Hide suggestions"
        onClick={onDismiss}
      >
        &times;
      </button>
    </div>
  );
}
