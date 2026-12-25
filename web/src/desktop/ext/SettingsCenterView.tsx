import { useMemo, useState } from 'react';
import type { ThemeMode } from '../../platform';
import { LOCAL_CONNECTION_ID } from '../model/normalize';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { GeneralSettingsTab } from './GeneralSettingsTab';
import { McpSettingsTab } from './McpSettingsTab';
import { PolicySettingsTab } from './PolicySettingsTab';
import { SecurityHooksTab } from './SecurityHooksTab';

type SettingsTab = 'general' | 'mcp' | 'policy' | 'security';

interface Props {
  theme: ThemeMode;
  onThemeChange: (t: ThemeMode) => void;
  onOpenCloudSettings: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

const TABS: Array<{ id: SettingsTab; label: string }> = [
  { id: 'general', label: 'General' },
  { id: 'mcp', label: 'MCP' },
  { id: 'policy', label: 'ExecPolicy' },
  { id: 'security', label: 'Security & Hooks' },
];

export function SettingsCenterView({
  theme,
  onThemeChange,
  onOpenCloudSettings,
  onToast,
}: Props) {
  const { state } = useDesktopStore();
  const [tab, setTab] = useState<SettingsTab>('general');

  const localProjects = useMemo(
    () =>
      Object.values(state.projects).filter(
        (p) => p.kind === 'local' && p.connectionId === LOCAL_CONNECTION_ID,
      ),
    [state.projects],
  );
  const [projectId, setProjectId] = useState<string>(
    () => localProjects.find((p) => p.id === state.selectedProjectId)?.id ?? '',
  );

  return (
    <main className="ds-main ds-ext-page">
      <header className="ds-ext-head">
        <div>
          <h2>Settings Center</h2>
          <p className="ds-muted">Configure models, features, MCP servers, exec policies, trust, and hooks.</p>
        </div>
        <div className="ds-ext-head-actions">
          <select
            className="ds-ext-select"
            value={projectId}
            onChange={(e) => setProjectId(e.target.value)}
            aria-label="Settings scope"
          >
            <option value="">Global (User)</option>
            {localProjects.map((p) => (
              <option key={p.id} value={p.id}>
                Project: {p.name}
              </option>
            ))}
          </select>
          <button type="button" className="ds-btn" onClick={onOpenCloudSettings}>
            Cloud &amp; Account
          </button>
        </div>
      </header>

      <div className="ds-pill-row ds-settings-tabbar">
        {TABS.map((t) => (
          <button
            key={t.id}
            type="button"
            className={`ds-seg-tab ${tab === t.id ? 'is-active' : ''}`}
            onClick={() => setTab(t.id)}
          >
            {t.label}
          </button>
        ))}
      </div>

      <div className="ds-ext-body">
        {tab === 'general' && (
          <GeneralSettingsTab
            projectId={projectId || undefined}
            theme={theme}
            onThemeChange={onThemeChange}
            onToast={onToast}
          />
        )}
        {tab === 'mcp' && (
          <McpSettingsTab projectId={projectId || undefined} onToast={onToast} />
        )}
        {tab === 'policy' && (
          <PolicySettingsTab projectId={projectId || undefined} onToast={onToast} />
        )}
        {tab === 'security' && (
          <SecurityHooksTab projectId={projectId || undefined} onToast={onToast} />
        )}
      </div>
    </main>
  );
}
