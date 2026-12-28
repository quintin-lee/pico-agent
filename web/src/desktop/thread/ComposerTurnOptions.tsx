import type { PersonalityMode } from '../model/types';
import type { ModelItem } from '../ext/extTypes';

export const REASONING_EFFORTS = ['auto', 'minimal', 'low', 'medium', 'high'] as const;

interface Props {
  isLocal?: boolean;
  disabled?: boolean;
  models: ModelItem[];
  model: string;
  provider: string;
  reasoningEffort: string;
  personality: PersonalityMode;
  webSearch: boolean;
  showSuggestions: boolean;
  onModelChange?: (model: string, provider: string) => void;
  onReasoningEffortChange?: (effort: string) => void;
  onPersonalityChange?: (p: PersonalityMode) => void;
  onWebSearchToggle?: () => void;
  onSuggestionsToggle?: () => void;
}

/**
 * Turn-options cluster in the composer bar (local connections only): model,
 * reasoning effort, personality, and the web/suggestions toggles.
 */
export function ComposerTurnOptions({
  isLocal,
  disabled,
  models,
  model,
  provider,
  reasoningEffort,
  personality,
  webSearch,
  showSuggestions,
  onModelChange,
  onReasoningEffortChange,
  onPersonalityChange,
  onWebSearchToggle,
  onSuggestionsToggle,
}: Props) {
  if (!isLocal) return null;
  return (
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
  );
}