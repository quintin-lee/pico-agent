import { useEffect, useState } from 'react';
import { api } from '../api/client';
import type {
  AiProviderConfig,
  AiSettings,
  TestConnectionResult,
  UserProfile,
} from '../api/types';

export interface ProviderDraft extends AiProviderConfig {
  modelsText: string;
  newApiKey: string;
}

interface UseSettingsModalAiOptions {
  active: boolean;
  onAiSettingsSaved: () => Promise<void>;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function useSettingsModalAi({
  active,
  onAiSettingsSaved,
  onToast,
}: UseSettingsModalAiOptions) {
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
    if (active && providers.length === 0 && !aiLoading) {
      void loadAiSettings();
    }
  }, [active]);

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

  return {
    aiLoading,
    aiError,
    aiSaving,
    defaultProvider,
    setDefaultProvider,
    defaultModel,
    setDefaultModel,
    contextSize,
    setContextSize,
    systemPrompt,
    setSystemPrompt,
    privacyMode,
    effectivePrivacyMode,
    providers,
    testResults,
    testingProv,
    updateProvider,
    testProvider,
    saveAiSettings,
  };
}

interface SettingsModalAiTabProps {
  user: UserProfile | null;
  state: ReturnType<typeof useSettingsModalAi>;
}

export function SettingsModalAiTab({ user, state }: SettingsModalAiTabProps) {
  const {
    aiLoading,
    aiError,
    aiSaving,
    defaultProvider,
    setDefaultProvider,
    defaultModel,
    setDefaultModel,
    contextSize,
    setContextSize,
    systemPrompt,
    setSystemPrompt,
    privacyMode,
    effectivePrivacyMode,
    providers,
    testResults,
    testingProv,
    updateProvider,
    testProvider,
    saveAiSettings,
  } = state;

  return (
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
  );
}
