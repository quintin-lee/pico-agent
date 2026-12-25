import { useCallback, useEffect, useState } from 'react';
import type { ThemeMode } from '../../platform';
import { extSource } from './extSource';
import type { FeaturesMap, HostConfigRead, ModelsListResponse, PersonalityMode } from './extTypes';

interface Props {
  projectId?: string;
  theme: ThemeMode;
  onThemeChange: (t: ThemeMode) => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

const FEATURE_LABELS: Array<{ key: keyof FeaturesMap; label: string }> = [
  { key: 'web_search', label: 'Web search' },
  { key: 'hooks', label: 'Lifecycle hooks' },
  { key: 'mcp_pool', label: 'MCP session pool' },
  { key: 'mcp_lazy_startup', label: 'MCP lazy startup' },
  { key: 'lsp', label: 'LSP integration' },
  { key: 'auto_compact', label: 'Auto-compact context' },
  { key: 'thinking', label: 'Thinking mode' },
  { key: 'subagents', label: 'Subagents' },
  { key: 'memories', label: 'Local memories' },
  { key: 'bell', label: 'Completion bell' },
];

export function GeneralSettingsTab({ projectId, theme, onThemeChange, onToast }: Props) {
  const [cfg, setCfg] = useState<HostConfigRead | null>(null);
  const [models, setModels] = useState<ModelsListResponse | null>(null);
  const [loading, setLoading] = useState(false);

  const load = useCallback(async () => {
    setLoading(true);
    try {
      const [c, m] = await Promise.all([
        extSource.readConfig(projectId ? { projectId } : undefined),
        extSource.listModels(),
      ]);
      setCfg(c);
      setModels(m);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to load config');
    } finally {
      setLoading(false);
    }
  }, [onToast, projectId]);

  useEffect(() => {
    void load();
  }, [load]);

  const applyUpdate = async (updates: Record<string, unknown>) => {
    try {
      const next = await extSource.updateConfig({
        projectId,
        scope: projectId ? 'workspace' : 'user',
        updates,
      });
      setCfg(next);
      onToast('success', 'Settings saved');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Update failed');
    }
  };

  const toggleFeature = async (key: keyof FeaturesMap) => {
    if (!cfg) return;
    try {
      const res = await extSource.updateFeature({
        name: key,
        enabled: !cfg.features[key],
        projectId,
        scope: projectId ? 'workspace' : 'user',
      });
      setCfg({ ...cfg, features: res.features });
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Feature update failed');
    }
  };

  if (loading && !cfg) return <div className="ds-muted">Loading settings...</div>;
  if (!cfg) return <div className="ds-muted">Config unavailable. Start local thread host first.</div>;

  const activeProvider = models?.providers.find((p) => p.providerId === (cfg.provider || models.defaultProvider));

  return (
    <div className="ds-settings-grid">
      <section className="ds-ext-card">
        <h3>Appearance &amp; Personality</h3>
        <div className="ds-ext-form-row">
          <label>
            Theme
            <select
              className="ds-ext-select"
              value={theme}
              onChange={(e) => onThemeChange(e.target.value as ThemeMode)}
            >
              <option value="system">System</option>
              <option value="light">Light</option>
              <option value="dark">Dark</option>
            </select>
          </label>
          <label>
            Default Personality
            <select
              className="ds-ext-select"
              value={cfg.personality}
              onChange={(e) => void applyUpdate({ personality: e.target.value as PersonalityMode })}
            >
              <option value="pragmatic">Pragmatic</option>
              <option value="friendly">Friendly</option>
              <option value="terse">Terse</option>
            </select>
          </label>
        </div>
        <div className="ds-ext-form-row">
          <label>
            Verbosity
            <select
              className="ds-ext-select"
              value={cfg.modelVerbosity}
              onChange={(e) => void applyUpdate({ model_verbosity: e.target.value })}
            >
              <option value="default">Default</option>
              <option value="low">Low</option>
              <option value="medium">Medium</option>
              <option value="high">High</option>
            </select>
          </label>
          <label>
            Subagent Auto Mode
            <select
              className="ds-ext-select"
              value={cfg.subagentAutoMode}
              onChange={(e) => void applyUpdate({ subagent_auto_mode: e.target.value })}
            >
              <option value="auto">Auto</option>
              <option value="manual">Manual</option>
              <option value="off">Off</option>
            </select>
          </label>
        </div>
      </section>

      <section className="ds-ext-card">
        <h3>Model &amp; Reasoning</h3>
        <div className="ds-ext-form-row">
          <label>
            Provider
            <select
              className="ds-ext-select"
              value={cfg.provider || ''}
              onChange={(e) => void applyUpdate({ provider: e.target.value })}
            >
              <option value="">Default ({models?.defaultProvider || '-'})</option>
              {models?.providers.map((p) => (
                <option key={p.providerId} value={p.providerId}>
                  {p.providerName}
                </option>
              ))}
            </select>
          </label>
          <label>
            Model
            <select
              className="ds-ext-select"
              value={cfg.model || ''}
              onChange={(e) => void applyUpdate({ model: e.target.value })}
            >
              <option value="">Default ({models?.defaultModel || '-'})</option>
              {(activeProvider?.models ?? models?.models.map((m) => m.model) ?? []).map((m) => (
                <option key={m} value={m}>
                  {m}
                </option>
              ))}
            </select>
          </label>
        </div>
        <div className="ds-ext-form-row">
          <label>
            Reasoning Effort
            <select
              className="ds-ext-select"
              value={cfg.reasoningEffort}
              onChange={(e) => void applyUpdate({ reasoning_effort: e.target.value })}
            >
              <option value="auto">Auto</option>
              <option value="low">Low</option>
              <option value="medium">Medium</option>
              <option value="high">High</option>
            </select>
          </label>
          <label>
            Auto-compact %
            <input
              type="number"
              className="ds-ext-input"
              min={0}
              max={99}
              defaultValue={cfg.autoCompactPct}
              onBlur={(e) => {
                const v = Number(e.target.value);
                if (v === 0 || (v >= 10 && v <= 99)) void applyUpdate({ auto_compact_pct: v });
              }}
            />
          </label>
        </div>
      </section>

      <section className="ds-ext-card">
        <h3>Task Budgets &amp; Auto-continue</h3>
        <div className="ds-ext-form-row">
          <label className="ds-checkbox-row">
            <input
              type="checkbox"
              checked={cfg.autoContinue}
              onChange={(e) => void applyUpdate({ auto_continue: e.target.checked })}
            />
            Auto-continue long tasks
          </label>
          <label>
            Max Segments
            <input
              type="number"
              className="ds-ext-input"
              min={1}
              max={100}
              defaultValue={cfg.maxSegments}
              onBlur={(e) => void applyUpdate({ max_segments: Math.max(1, Number(e.target.value) || 1) })}
            />
          </label>
        </div>
        <div className="ds-ext-form-row">
          <label>
            Timeout (sec, 0=none)
            <input
              type="number"
              className="ds-ext-input"
              min={0}
              defaultValue={cfg.taskTimeoutSec}
              onBlur={(e) => void applyUpdate({ task_timeout_sec: Math.max(0, Number(e.target.value) || 0) })}
            />
          </label>
          <label>
            Token Budget (0=none)
            <input
              type="number"
              className="ds-ext-input"
              min={0}
              defaultValue={cfg.taskTokenBudget}
              onBlur={(e) => void applyUpdate({ task_token_budget: Math.max(0, Number(e.target.value) || 0) })}
            />
          </label>
        </div>
      </section>

      <section className="ds-ext-card">
        <h3>Feature Flags</h3>
        <div className="ds-feature-grid">
          {FEATURE_LABELS.map(({ key, label }) => (
            <label key={key} className="ds-feature-toggle">
              <input
                type="checkbox"
                checked={Boolean(cfg.features[key])}
                onChange={() => void toggleFeature(key)}
              />
              <span>{label}</span>
            </label>
          ))}
        </div>
      </section>
    </div>
  );
}
