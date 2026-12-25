import type { ProviderModels, RunnerInfo } from '../api/types';
import { encodeModelChoice } from './chatUtils';

interface ChatHeaderProps {
  title: string;
  providers: ProviderModels[];
  selectedModel: string;
  currentChoice: string;
  hasCurrentInList: boolean;
  canExport: boolean;
  runners: RunnerInfo[];
  selectedRunnerId: string;
  onToggleSidebar: () => void;
  onModelChange: (value: string) => void;
  onExport: () => void;
  onRunnerChange: (runnerId: string) => void;
  onRefreshRunners: () => void;
}

export function ChatHeader({
  title,
  providers,
  selectedModel,
  currentChoice,
  hasCurrentInList,
  canExport,
  runners,
  selectedRunnerId,
  onToggleSidebar,
  onModelChange,
  onExport,
  onRunnerChange,
  onRefreshRunners,
}: ChatHeaderProps) {
  return (
    <>
      <header className="chat-header">
        <div className="chat-header-left">
          <button
            type="button"
            className="icon-btn"
            onClick={onToggleSidebar}
            aria-label="Toggle sidebar"
            title="Toggle sidebar (Ctrl+B)"
          >
            ☰
          </button>
          <h2 className="chat-title">{title}</h2>
        </div>

        <div className="chat-header-right">
          {(providers.length > 0 || selectedModel) && (
            <select
              className="model-select"
              value={currentChoice}
              onChange={(e) => onModelChange(e.target.value)}
              aria-label="Select model"
            >
              {!hasCurrentInList && selectedModel && (
                <option value={currentChoice}>{selectedModel}</option>
              )}
              {providers.map((p) => (
                <optgroup key={p.provider_id} label={p.provider_name || p.provider_id}>
                  {p.models.map((m) => {
                    const val = encodeModelChoice(p.provider_id, m);
                    return (
                      <option key={val} value={val}>
                        {m}
                      </option>
                    );
                  })}
                </optgroup>
              ))}
            </select>
          )}
          {canExport && (
            <button
              type="button"
              className="btn-secondary btn-sm"
              onClick={onExport}
              title="Export as Markdown"
            >
               Export
            </button>
          )}
        </div>
      </header>

      <div className="runner-bar">
        <span className="muted">Local executor:</span>
        <select
          aria-label="Select local Runner"
          value={selectedRunnerId}
          onChange={(e) => onRunnerChange(e.target.value)}
        >
          <option value="">None (cloud chat only)</option>
          {runners.map((r) => (
            <option key={r.runner_id} value={r.runner_id}>
              {r.name} · {r.workspace_root} ({r.sandbox_mode})
            </option>
          ))}
        </select>
        <button
          type="button"
          className="btn-secondary btn-sm"
          onClick={onRefreshRunners}
        >
           Refresh
        </button>
      </div>
    </>
  );
}
