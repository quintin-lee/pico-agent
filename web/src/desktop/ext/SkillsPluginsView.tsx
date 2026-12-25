import { useMemo, useState } from 'react';
import { LOCAL_CONNECTION_ID } from '../model/normalize';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { PluginMarketplaceTab } from './PluginMarketplaceTab';
import { SkillsLibraryTab } from './SkillsLibraryTab';

interface Props {
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function SkillsPluginsView({ onToast }: Props) {
  const { state, dispatch, insertIntoComposer } = useDesktopStore();
  const [tab, setTab] = useState<'skills' | 'plugins'>('skills');

  const localProjects = useMemo(
    () =>
      Object.values(state.projects).filter(
        (p) => p.kind === 'local' && p.connectionId === LOCAL_CONNECTION_ID,
      ),
    [state.projects],
  );
  const defaultProjId =
    localProjects.find((p) => p.id === state.selectedProjectId)?.id ?? localProjects[0]?.id ?? '';
  const [projectId, setProjectId] = useState<string>(defaultProjId);

  const handleUseInThread = (text: string) => {
    if (!state.selectedThreadKey) {
      onToast('info', 'Select a thread first to insert this skill');
      return;
    }
    insertIntoComposer(text);
    dispatch({ type: 'ui/view', view: 'threads' });
  };

  return (
    <main className="ds-main ds-ext-page">
      <header className="ds-ext-head">
        <div>
          <h2>Skills &amp; Plugins</h2>
          <p className="ds-muted">Manage reusable SKILL.md workflows and local-first plugins.</p>
        </div>
        <div className="ds-ext-head-actions">
          <div className="ds-seg-tabs">
            <button
              type="button"
              className={`ds-seg-tab ${tab === 'skills' ? 'is-active' : ''}`}
              onClick={() => setTab('skills')}
            >
              Skills Library
            </button>
            <button
              type="button"
              className={`ds-seg-tab ${tab === 'plugins' ? 'is-active' : ''}`}
              onClick={() => setTab('plugins')}
            >
              Plugin Marketplace
            </button>
          </div>
          {localProjects.length > 0 && (
            <select
              className="ds-ext-select"
              value={projectId}
              onChange={(e) => setProjectId(e.target.value)}
              aria-label="Project scope"
            >
              <option value="">Global only</option>
              {localProjects.map((p) => (
                <option key={p.id} value={p.id}>
                  {p.name}
                </option>
              ))}
            </select>
          )}
        </div>
      </header>

      <div className="ds-ext-body">
        {tab === 'skills' ? (
          <SkillsLibraryTab
            projectId={projectId || undefined}
            onUseInThread={handleUseInThread}
            onToast={onToast}
          />
        ) : (
          <PluginMarketplaceTab onToast={onToast} />
        )}
      </div>
    </main>
  );
}
