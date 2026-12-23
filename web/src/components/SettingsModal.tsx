import { useEffect, useState } from 'react';
import {
  api,
  checkServerHealth,
  getApiBaseUrl,
  setApiBaseUrl,
} from '../api/client';
import type {
  AiProviderConfig,
  AiSettings,
  TestConnectionResult,
  UserProfile,
} from '../api/types';
import { DevicePanel } from '../auth/DeviceShare';
import {
  getDesktopInfo,
  isTauri,
  platformName,
  saveTheme,
  type DesktopInfo,
  type ThemeMode,
} from '../platform';

type Tab = 'general' | 'devices' | 'ai';

interface Props {
  user: UserProfile | null;
  theme: ThemeMode;
  onThemeChange: (mode: ThemeMode) => void;
  onClose: () => void;
  onLogoutCurrent: () => Promise<void>;
  onLogoutAll: () => Promise<void>;
  onAiSettingsSaved: () => Promise<void>;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

interface ProviderDraft extends AiProviderConfig {
  modelsText: string;
  newApiKey: string;
}

export function SettingsModal({
  user,
  theme,
  onThemeChange,
  onClose,
  onLogoutCurrent,
  onLogoutAll,
  onAiSettingsSaved,
  onToast,
}: Props) {
  const [tab, setTab] = useState<Tab>('general');
  const [desktopInfo, setDesktopInfo] = useState<DesktopInfo | null>(null);

  const [serverUrl, setServerUrl] = useState(() => getApiBaseUrl());
  const [healthText, setHealthText] = useState<{ ok: boolean; text: string } | null>(null);
  const [testingHealth, setTestingHealth] = useState(false);

  const [aiLoading, setAiLoading] = useState(false);
  const [aiError, setAiError] = useState('');
  const [aiSaving, setAiSaving] = useState(false);
  const [defaultProvider, setDefaultProvider] = useState('');
  const [defaultModel, setDefaultModel] = useState('');
  const [contextSize, setContextSize] = useState(20);
  const [systemPrompt, setSystemPrompt] = useState('');
  const [privacyMode, setPrivacyMode] = useState('full');
  const [effectivePrivacyMode, setEffectivePrivacyMode] = useState('');
  const [providers, setProviders] = useState<ProviderDraft[]>([]);
  const [testResults, setTestResults] = useState<Record<string, TestConnectionResult>>({});
  const [testingProv, setTestingProv] = useState<string | null>(null);

  useEffect(() => {
    void getDesktopInfo().then((info) => {
      if (info) setDesktopInfo(info);
    });
  }, []);

  useEffect(() => {
    function onKeyDown(e: KeyboardEvent) {
      if (e.key === 'Escape') onClose();
    }
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, [onClose]);

  async function loadAiSettings() {
    setAiLoading(true);
    setAiError('');
    try {
      const data = await api<AiSettings>('/api/settings/ai');
      setDefaultProvider(data.default_provider || '');
      setDefaultModel(data.default_model || '');
      setContextSize(data.context_size || 20);
      setSystemPrompt(data.system_prompt || '');
      setPrivacyMode(data.privacy_mode || 'full');
      setEffectivePrivacyMode(data.effective_privacy_mode || data.privacy_mode || 'full');
      setProviders(
        (data.providers || []).map((p) => ({
          ...p,
          modelsText: (p.models || []).join(', '),
          newApiKey: '',
        })),
      );
    } catch (err) {
      setAiError(err instanceof Error ? err.message : String(err));
    } finally {
      setAiLoading(false);
    }
  }

  useEffect(() => {
    if (tab === 'ai' && providers.length === 0 && !aiLoading) {
      void loadAiSettings();
    }
  }, [tab]);

  function handleThemeSelect(mode: ThemeMode) {
    saveTheme(mode);
    onThemeChange(mode);
  }

  async function handleSaveAndTestServer() {
    setTestingHealth(true);
    const prev = getApiBaseUrl();
    const next = setApiBaseUrl(serverUrl);
    setServerUrl(next);
    const res = await checkServerHealth(next);
    setHealthText(
      res.ok
        ? { ok: true, text: `OK · ${res.latencyMs}ms` }
        : { ok: false, text: res.error || 'Connection failed' },
    );
    if (prev !== next) {
      onToast('info', 'Server URL updated; please log in again if the account differs');
    } else if (res.ok) {
      onToast('success', 'Server connection OK');
    }
    setTestingHealth(false);
  }

  function updateProvider(index: number, patch: Partial<ProviderDraft>) {
    setProviders((prev) => prev.map((p, i) => (i === index ? { ...p, ...patch } : p)));
  }

  async function testProvider(prov: ProviderDraft) {
    setTestingProv(prov.id);
    try {
      const models = prov.modelsText
        .split(',')
        .map((m) => m.trim())
        .filter(Boolean);
      const res = await api<TestConnectionResult>('/api/settings/ai/test', {
        method: 'POST',
        body: JSON.stringify({
          id: prov.id,
          base_url: prov.base_url,
          driver: prov.driver || undefined,
          api_key: prov.newApiKey.trim() || undefined,
          model: models[0] || defaultModel || undefined,
        }),
      });
      setTestResults((prev) => ({ ...prev, [prov.id]: res }));
      onToast(
        res.success ? 'success' : 'error',
        res.success ? `${prov.name || prov.id} connected (${res.latency_ms}ms)` : res.message,
      );
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      setTestResults((prev) => ({
        ...prev,
        [prov.id]: { success: false, latency_ms: 0, message: msg },
      }));
      onToast('error', msg);
    } finally {
      setTestingProv(null);
    }
  }

  async function saveAiSettings() {
    setAiSaving(true);
    setAiError('');
    try {
      const payload = {
        default_provider: defaultProvider,
        default_model: defaultModel.trim(),
        context_size: Number(contextSize) || 20,
        system_prompt: systemPrompt,
        privacy_mode: privacyMode,
        providers: providers.map((p) => {
          const item: Record<string, unknown> = {
            id: p.id,
            name: p.name,
            base_url: p.base_url.trim(),
            models: p.modelsText
              .split(',')
              .map((m) => m.trim())
              .filter(Boolean),
          };
          if (p.driver !== undefined) item.driver = p.driver;
          if (p.newApiKey.trim()) item.api_key = p.newApiKey.trim();
          if (p.price_input !== undefined) item.price_input = p.price_input;
          if (p.price_output !== undefined) item.price_output = p.price_output;
          return item;
        }),
      };
      await api('/api/settings/ai', {
        method: 'PUT',
        body: JSON.stringify(payload),
      });
      onToast('success', 'AI configuration saved');
      await loadAiSettings();
      await onAiSettingsSaved();
    } catch (err) {
      setAiError(err instanceof Error ? err.message : String(err));
    } finally {
      setAiSaving(false);
    }
  }

  const storageLabel = isTauri()
    ? desktopInfo?.storage === 'file'
      ? 'Local permissions file (0600)'
      : 'System keychain'
    : 'Browser localStorage';

  return (
    <div
      className="modal-backdrop"
      role="dialog"
      aria-modal="true"
      aria-label="Settings"
      onMouseDown={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <div className="modal">
        <div className="modal-header">
          <h3>Settings</h3>
          <button type="button" className="icon-btn" onClick={onClose} aria-label="Close">
            ✕
          </button>
        </div>

        <div className="modal-tabs" role="tablist">
          <button
            type="button"
            role="tab"
            aria-selected={tab === 'general'}
            className={tab === 'general' ? 'active' : ''}
            onClick={() => setTab('general')}
          >
             General & Connection
          </button>
          <button
            type="button"
            role="tab"
            aria-selected={tab === 'devices'}
            className={tab === 'devices' ? 'active' : ''}
            onClick={() => setTab('devices')}
          >
             Devices & Cross-device
          </button>
          <button
            type="button"
            role="tab"
            aria-selected={tab === 'ai'}
            className={tab === 'ai' ? 'active' : ''}
            onClick={() => setTab('ai')}
          >
             AI Model Configuration
          </button>
        </div>

        <div className="modal-body">
          {tab === 'general' && (
            <div className="settings-stack">
              <div className="info-card">
                <div className="section-row">
                  <div>
                    <div className="account-name">
                      <strong>{user?.username || 'Current user'}</strong>
                      <span className={`badge ${user?.is_admin ? 'badge-accent' : ''}`}>
                        {user?.is_admin ? 'Administrator' : 'Regular user'}
                      </span>
                      {user?.totp_enabled && <span className="badge badge-ok">2FA enabled</span>}
                    </div>
                    <p className="muted">Current client: {platformName()}</p>
                  </div>
                </div>
              </div>

              <div className="section-block">
                <h4>Appearance theme</h4>
                <div className="segmented">
                  {(
                    [
                      ['system', 'Follow system'],
                      ['light', 'Light'],
                      ['dark', 'Dark'],
                    ] as const
                  ).map(([val, label]) => (
                    <button
                      key={val}
                      type="button"
                      className={theme === val ? 'active' : ''}
                      onClick={() => handleThemeSelect(val)}
                    >
                      {label}
                    </button>
                  ))}
                </div>
              </div>

              <div className="section-block">
                <h4>Server URL</h4>
                <div className="inline-row">
                  <input
                    value={serverUrl}
                    onChange={(e) => setServerUrl(e.target.value)}
                    placeholder="http://localhost:8080"
                  />
                  <button
                    type="button"
                    className="btn-secondary"
                    onClick={() => void handleSaveAndTestServer()}
                    disabled={testingHealth}
                  >
                    {testingHealth ? 'Checking...' : 'Save and test'}
                  </button>
                </div>
                {healthText && (
                  <p className={`status-pill ${healthText.ok ? 'ok' : 'fail'}`}>
                    {healthText.text}
                  </p>
                )}
              </div>

              <div className="section-block">
                <h4>Runtime environment</h4>
                <dl className="kv-list">
                  <div>
                    <dt>Platform</dt>
                    <dd>
                      {isTauri() && desktopInfo
                        ? `Tauri Desktop · ${desktopInfo.os} / ${desktopInfo.arch} · v${desktopInfo.version}`
                        : platformName()}
                    </dd>
                  </div>
                  <div>
                    <dt>Token storage</dt>
                    <dd>{storageLabel}</dd>
                  </div>
                </dl>
              </div>

              <div className="section-block">
                <h4>Session security</h4>
                <div className="inline-row">
                  <button
                    type="button"
                    className="btn-secondary"
                    onClick={() => void onLogoutCurrent()}
                  >
                     Sign out of current device
                  </button>
                  <button
                    type="button"
                    className="btn-danger-outline btn-secondary"
                    onClick={() => void onLogoutAll()}
                  >
                     Sign out of all devices
                  </button>
                </div>
              </div>
            </div>
          )}

          {tab === 'devices' && (
            <DevicePanel
              onCurrentDeviceRevoked={onLogoutCurrent}
              onToast={onToast}
            />
          )}

          {tab === 'ai' && (
            <div className="settings-stack">
              {aiError && <p className="alert alert-error">{aiError}</p>}
              {aiLoading ? (
                <p className="muted">Loading AI configuration...</p>
              ) : (
                <>
                  {!user?.is_admin && (
                    <p className="alert alert-info">Only the instance administrator may modify global AI model configuration (currently read-only).</p>
                  )}

                  <div className="form-grid">
                    <label className="field">
                      <span>Default provider</span>
                      <select
                        value={defaultProvider}
                        onChange={(e) => setDefaultProvider(e.target.value)}
                        disabled={!user?.is_admin}
                      >
                        {providers.map((p) => (
                          <option key={p.id} value={p.id}>
                            {p.name || p.id}
                          </option>
                        ))}
                      </select>
                    </label>
                    <label className="field">
                      <span>Default model</span>
                      <input
                        value={defaultModel}
                        onChange={(e) => setDefaultModel(e.target.value)}
                        disabled={!user?.is_admin}
                        placeholder="e.g. gpt-4o-mini"
                      />
                    </label>
                    <label className="field">
                      <span>Context message count</span>
                      <input
                        type="number"
                        min={1}
                        max={200}
                        value={contextSize}
                        onChange={(e) => setContextSize(Number(e.target.value))}
                        disabled={!user?.is_admin}
                      />
                    </label>
                    <label className="field">
                      <span>Privacy mode (effective: {effectivePrivacyMode || privacyMode})</span>
                      <input value={privacyMode} disabled />
                    </label>
                  </div>

                  <label className="field">
                    <span>System prompt</span>
                    <textarea
                      rows={3}
                      value={systemPrompt}
                      onChange={(e) => setSystemPrompt(e.target.value)}
                      disabled={!user?.is_admin}
                    />
                  </label>

                  <div className="section-block">
                    <h4>Provider list</h4>
                    <div className="provider-list">
                      {providers.map((prov, index) => {
                        const res = testResults[prov.id];
                        return (
                          <div key={prov.id} className="provider-card">
                            <div className="provider-head">
                              <div>
                                <strong>{prov.name || prov.id}</strong>
                                <span className="muted-mono"> ({prov.id})</span>
                              </div>
                              <div className="inline-row-tight">
                                <span className={`badge ${prov.has_api_key ? 'badge-ok' : ''}`}>
                                  {prov.has_api_key ? 'Secret configured' : 'Secret not configured'}
                                </span>
                                {user?.is_admin && (
                                  <button
                                    type="button"
                                    className="btn-secondary btn-sm"
                                    disabled={testingProv === prov.id}
                                    onClick={() => void testProvider(prov)}
                                  >
                                    {testingProv === prov.id ? 'Testing...' : 'Test connection'}
                                  </button>
                                )}
                              </div>
                            </div>

                            <div className="form-grid">
                              <label className="field">
                                <span>Base URL</span>
                                <input
                                  value={prov.base_url}
                                  onChange={(e) =>
                                    updateProvider(index, { base_url: e.target.value })
                                  }
                                  disabled={!user?.is_admin}
                                />
                              </label>
                              <label className="field">
                                <span>Driver</span>
                                <input
                                  value={prov.driver || 'auto'}
                                  onChange={(e) =>
                                    updateProvider(index, { driver: e.target.value })
                                  }
                                  disabled={!user?.is_admin}
                                  placeholder="openai / anthropic / ollama / auto"
                                />
                              </label>
                            </div>

                            {user?.is_admin && (
                              <label className="field">
                                <span>Update API Key</span>
                                <input
                                  type="password"
                                  value={prov.newApiKey}
                                  onChange={(e) =>
                                    updateProvider(index, { newApiKey: e.target.value })
                                  }
                                  placeholder="Leave blank to keep the saved secret"
                                  autoComplete="new-password"
                                />
                              </label>
                            )}

                            <label className="field">
                              <span>Model list (comma-separated)</span>
                              <input
                                value={prov.modelsText}
                                onChange={(e) =>
                                  updateProvider(index, { modelsText: e.target.value })
                                }
                                disabled={!user?.is_admin}
                              />
                            </label>

                            {res && (
                              <p className={`status-pill ${res.success ? 'ok' : 'fail'}`}>
                                {res.success ? `Available · ${res.latency_ms}ms` : res.message}
                              </p>
                            )}
                          </div>
                        );
                      })}
                    </div>
                  </div>

                  {user?.is_admin && (
                    <div className="modal-actions">
                      <button
                        type="button"
                        className="btn-primary"
                        disabled={aiSaving}
                        onClick={() => void saveAiSettings()}
                      >
                        {aiSaving ? 'Saving...' : 'Save configuration'}
                      </button>
                    </div>
                  )}
                </>
              )}
            </div>
          )}
        </div>
      </div>
    </div>
  );
}
