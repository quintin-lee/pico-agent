import { useEffect, useRef, useState } from 'react';
import { ComposerSkillPicker } from './ComposerSkillPicker';
import { ComposerTurnOptions } from './ComposerTurnOptions';
import type { ModelItem } from '../ext/extTypes';
import type {
  ConnectionCapabilities,
  PersonalityMode,
  ThreadRuntime,
  TurnInputPart,
} from '../model/types';
import type { ComposerInsertReq } from '../store/desktopState';

interface Props {
  threadKey: string;
  projectId?: string;
  isLocal?: boolean;
  runtime: ThreadRuntime;
  capabilities: ConnectionCapabilities;
  disabled?: boolean;
  personality?: PersonalityMode;
  webSearch?: boolean;
  showSuggestions?: boolean;
  models?: ModelItem[];
  model?: string;
  provider?: string;
  reasoningEffort?: string;
  insertReq?: ComposerInsertReq | null;
  onInsertConsumed?: () => void;
  onPersonalityChange?: (p: PersonalityMode) => void;
  onWebSearchToggle?: () => void;
  onSuggestionsToggle?: () => void;
  onModelChange?: (model: string, provider: string) => void;
  onReasoningEffortChange?: (effort: string) => void;
  onSend: (input: TurnInputPart[]) => void;
  onSteer: (message: string) => void;
  onCancel: () => void;
}

export function ThreadComposer({
  threadKey,
  projectId,
  isLocal,
  runtime,
  capabilities,
  disabled,
  personality = 'pragmatic',
  webSearch = false,
  showSuggestions = true,
  models = [],
  model = '',
  provider = '',
  reasoningEffort = 'auto',
  insertReq,
  onInsertConsumed,
  onPersonalityChange,
  onWebSearchToggle,
  onSuggestionsToggle,
  onModelChange,
  onReasoningEffortChange,
  onSend,
  onSteer,
  onCancel,
}: Props) {
  const [text, setText] = useState('');
  const [imagePath, setImagePath] = useState('');
  const [showImageInput, setShowImageInput] = useState(false);
  const inputRef = useRef<HTMLTextAreaElement | null>(null);

  useEffect(() => {
    if (!insertReq || insertReq.threadKey !== threadKey) return;
    setText((prev) => (prev.trim() ? `${prev.trim()}\n\n${insertReq.text}` : insertReq.text));
    onInsertConsumed?.();
    inputRef.current?.focus();
  }, [insertReq, onInsertConsumed, threadKey]);

  const isRunning =
    runtime === 'running' || runtime === 'waiting-approval' || runtime === 'waiting-input';

  const submit = () => {
    const trimmed = text.trim();
    const img = imagePath.trim();
    if (!trimmed && !img) return;
    if (isRunning && capabilities.steer && trimmed) {
      onSteer(trimmed);
      setText('');
      return;
    }
    const parts: TurnInputPart[] = [];
    if (trimmed) parts.push({ type: 'text', text: trimmed });
    if (img && capabilities.localImage) parts.push({ type: 'localImage', path: img });
    if (parts.length === 0) return;
    onSend(parts);
    setText('');
    setImagePath('');
    setShowImageInput(false);
  };

  return (
    <div className="ds-composer">
      {showImageInput && capabilities.localImage && (
        <div className="ds-image-row">
          <input
            value={imagePath}
            onChange={(e) => setImagePath(e.target.value)}
            placeholder="Absolute path to local image file..."
          />
          <button type="button" className="ds-btn" onClick={() => setShowImageInput(false)}>Close</button>
        </div>
      )}
      <textarea
        ref={inputRef}
        className="ds-composer-input"
        rows={3}
        disabled={disabled}
        value={text}
        onChange={(e) => setText(e.target.value)}
        placeholder={
          isRunning
            ? capabilities.steer
              ? 'Send steering message while running...'
              : 'Turn is running...'
            : 'Ask anything or describe a task...'
        }
        onKeyDown={(e) => {
          if (e.key === 'Enter' && !e.shiftKey) {
            e.preventDefault();
            submit();
          }
        }}
      />
      <div className="ds-composer-bar">
        <div className="ds-composer-left">
          <button
            type="button"
            className="ds-btn"
            disabled={!capabilities.localImage || disabled}
            title={capabilities.localImage ? 'Attach local image' : 'Images not supported on this connection'}
            onClick={() => setShowImageInput((v) => !v)}
          >
            Attach image
          </button>
          <ComposerSkillPicker
            projectId={projectId}
            isLocal={isLocal}
            disabled={disabled}
            onInsert={(ins) => {
              setText((prev) => (prev.trim() ? `${prev.trim()} ${ins}` : ins));
              inputRef.current?.focus();
            }}
          />
          <ComposerTurnOptions
            isLocal={isLocal}
            disabled={disabled}
            models={models}
            model={model}
            provider={provider}
            reasoningEffort={reasoningEffort}
            personality={personality}
            webSearch={webSearch}
            showSuggestions={showSuggestions}
            onModelChange={onModelChange}
            onReasoningEffortChange={onReasoningEffortChange}
            onPersonalityChange={onPersonalityChange}
            onWebSearchToggle={onWebSearchToggle}
            onSuggestionsToggle={onSuggestionsToggle}
          />
        </div>
        <div className="ds-composer-right">
          {isRunning && (
            <button type="button" className="ds-btn ds-btn-danger" onClick={onCancel}>
              Cancel
            </button>
          )}
          <button
            type="button"
            className="ds-btn ds-btn-primary"
            disabled={disabled || (isRunning && !capabilities.steer) || (!text.trim() && !imagePath.trim())}
            onClick={submit}
          >
            {isRunning && capabilities.steer ? 'Steer' : 'Send'}
          </button>
        </div>
      </div>
    </div>
  );
}