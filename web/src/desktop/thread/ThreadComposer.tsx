import { useEffect, useRef, useState } from 'react';
import { extSource, formatSkillInsertion } from '../ext/extSource';
import type { ModelItem, SkillMeta } from '../ext/extTypes';
import type {
  ConnectionCapabilities,
  PersonalityMode,
  ThreadRuntime,
  TurnInputPart,
} from '../model/types';
import type { ComposerInsertReq } from '../store/desktopState';

export const REASONING_EFFORTS = ['auto', 'minimal', 'low', 'medium', 'high'] as const;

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
  const [skillsOpen, setSkillsOpen] = useState(false);
  const [skills, setSkills] = useState<SkillMeta[]>([]);
  const inputRef = useRef<HTMLTextAreaElement | null>(null);

  const toggleSkillsPicker = () => {
    const next = !skillsOpen;
    setSkillsOpen(next);
    if (next && isLocal) {
      void extSource
        .listSkills(projectId ? { projectId } : undefined)
        .then(setSkills)
        .catch(() => setSkills([]));
    }
  };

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
          {isLocal && capabilities.skills && (
            <div className="ds-skill-picker-wrap">
              <button
                type="button"
                className="ds-btn"
                disabled={disabled}
                title="Insert a skill ($skill-name)"
                onClick={toggleSkillsPicker}
              >
                $ Skills
              </button>
              {skillsOpen && (
                <div className="ds-skill-popover">
                  {skills.length === 0 ? (
                    <div className="ds-muted ds-small">No skills found</div>
                  ) : (
                    skills.map((sk) => (
                      <button
                        key={`${sk.source}:${sk.name}`}
                        type="button"
                        className="ds-skill-pop-item"
                        onClick={() => {
                          const ins = formatSkillInsertion(sk);
                          setText((prev) => (prev.trim() ? `${prev.trim()} ${ins}` : ins));
                          setSkillsOpen(false);
                          inputRef.current?.focus();
                        }}
                      >
                        <strong>${sk.name}</strong>
                        <span className="ds-muted ds-small ds-ellipsis">{sk.description}</span>
                      </button>
                    ))
                  )}
                </div>
              )}
            </div>
          )}
          {isLocal && (
            <>
              {models.length > 0 && (
                <select
                  className="ds-ext-select ds-ext-select-model"
                  aria-label="Turn model"
                  title="Model used for the next turn (TUI: /model)"
                  value={model}
                  disabled={disabled}
                  onChange={(e) => {
                    const picked = models.find((m) => `${m.provider}/${m.model}` === e.target.value);
                    onModelChange?.(picked?.model ?? '', picked?.provider ?? '');
                  }}
                >
                  <option value="">Default model</option>
                  {models.map((m) => (
                    <option key={`${m.provider}/${m.model}`} value={`${m.provider}/${m.model}`}>
                      {m.provider === provider && m.model === model ? m.model : `${m.provider}: ${m.model}`}
                    </option>
                  ))}
                </select>
              )}
              <select
                className="ds-ext-select ds-ext-select-effort"
                aria-label="Reasoning effort"
                title="Reasoning effort for the next turn (TUI: /effort)"
                value={reasoningEffort}
                disabled={disabled}
                onChange={(e) => onReasoningEffortChange?.(e.target.value)}
              >
                {REASONING_EFFORTS.map((eff) => (
                  <option key={eff} value={eff}>
                    {eff === 'auto' ? 'Effort: auto' : `Effort: ${eff}`}
                  </option>
                ))}
              </select>
              <select
                className="ds-ext-select"
                aria-label="Turn personality"
                value={personality}
                disabled={disabled}
                onChange={(e) => onPersonalityChange?.(e.target.value as PersonalityMode)}
              >
                <option value="pragmatic">Pragmatic</option>
                <option value="friendly">Friendly</option>
                <option value="terse">Terse</option>
              </select>
              <button
                type="button"
                className={`ds-pill-btn ${webSearch ? 'is-active' : ''}`}
                disabled={disabled}
                title="Toggle web search for turns"
                onClick={() => onWebSearchToggle?.()}
              >
                Web
              </button>
              <button
                type="button"
                className={`ds-pill-btn ${showSuggestions ? 'is-active' : ''}`}
                disabled={disabled}
                title="Toggle proactive suggestions"
                onClick={() => onSuggestionsToggle?.()}
              >
                Tips
              </button>
            </>
          )}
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
