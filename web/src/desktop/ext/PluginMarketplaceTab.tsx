import { useCallback, useEffect, useState } from 'react';
import { invoke } from '@tauri-apps/api/core';
import { extSource } from './extSource';
import type { PluginInfo } from './extTypes';

interface Props {
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

const CATEGORIES = ['all', 'quality', 'git', 'docs', 'mcp', 'workflow'];

export function PluginMarketplaceTab({ onToast }: Props) {
  const [plugins, setPlugins] = useState<PluginInfo[]>([]);
  const [query, setQuery] = useState('');
  const [category, setCategory] = useState('all');
  const [loading, setLoading] = useState(false);

  const load = useCallback(async () => {
    setLoading(true);
    try {
      const list = await extSource.listPlugins({
        query: query.trim() || undefined,
        category: category === 'all' ? undefined : category,
      });
      setPlugins(list);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to load plugins');
    } finally {
      setLoading(false);
    }
  }, [category, onToast, query]);

  useEffect(() => {
    void load();
  }, [load]);

  const handleInstallLocal = async () => {
    try {
      const dir = await invoke<string | null>('pick_workspace_dir');
      if (!dir) return;
      const res = await extSource.installPlugin({ sourcePath: dir });
      onToast('success', `Installed local plugin ${res.plugin.name}`);
      await load();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Local plugin install failed');
    }
  };

  const handleInstall = async (id: string) => {
    try {
      const res = await extSource.installPlugin({ id });
      onToast('success', `Installed ${res.plugin.name}`);
      await load();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Install failed');
    }
  };

  const handleToggle = async (p: PluginInfo) => {
    try {
      await extSource.togglePlugin(p.id, !p.enabled);
      onToast('info', `${p.name} ${!p.enabled ? 'enabled' : 'disabled'}`);
      await load();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Toggle failed');
    }
  };

  const handleUninstall = async (p: PluginInfo) => {
    try {
      await extSource.uninstallPlugin(p.id);
      onToast('info', `Uninstalled ${p.name}`);
      await load();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Uninstall failed');
    }
  };

  return (
    <div className="ds-plugins-wrap">
      <div className="ds-ext-toolbar">
        <input
          className="ds-ext-input"
          value={query}
          onChange={(e) => setQuery(e.target.value)}
          placeholder="Search plugins..."
        />
        <button type="button" className="ds-btn" onClick={() => void handleInstallLocal()}>
          Install Local Folder...
        </button>
      </div>

      <div className="ds-pill-row">
        {CATEGORIES.map((c) => (
          <button
            key={c}
            type="button"
            className={`ds-pill-btn ${category === c ? 'is-active' : ''}`}
            onClick={() => setCategory(c)}
          >
            {c}
          </button>
        ))}
      </div>

      {loading && <div className="ds-muted">Loading plugin catalog...</div>}

      <div className="ds-plugin-grid">
        {plugins.map((p) => (
          <article key={p.id} className="ds-plugin-card">
            <div className="ds-plugin-card-head">
              <div>
                <strong>{p.name}</strong>
                <div className="ds-muted ds-small">
                  v{p.version} · {p.author}
                </div>
              </div>
              <div className="ds-badge-row">
                <span className="ds-badge">{p.category}</span>
                <span className="ds-badge">{p.source}</span>
              </div>
            </div>
            <p className="ds-plugin-desc">{p.description}</p>
            {p.skills.length > 0 && (
              <div className="ds-chip-list">
                {p.skills.map((sk) => (
                  <span key={sk} className="ds-chip ds-mono">
                    ${sk}
                  </span>
                ))}
              </div>
            )}
            <div className="ds-plugin-actions">
              {!p.installed ? (
                <button
                  type="button"
                  className="ds-btn ds-btn-primary"
                  onClick={() => void handleInstall(p.id)}
                >
                  Install
                </button>
              ) : (
                <>
                  <button
                    type="button"
                    className={`ds-btn ${p.enabled ? 'ds-btn-primary' : ''}`}
                    onClick={() => void handleToggle(p)}
                  >
                    {p.enabled ? 'Enabled' : 'Disabled'}
                  </button>
                  <button
                    type="button"
                    className="ds-btn ds-btn-danger"
                    onClick={() => void handleUninstall(p)}
                  >
                    Uninstall
                  </button>
                </>
              )}
            </div>
          </article>
        ))}
      </div>
    </div>
  );
}
