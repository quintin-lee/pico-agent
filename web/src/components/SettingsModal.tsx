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
        ? { ok: true, text: `正常 · ${res.latencyMs}ms` }
        : { ok: false, text: res.error || '连接失败' },
    );
    if (prev !== next) {
      onToast('info', '服务器地址已更新，若账号不同请重新登录');
    } else if (res.ok) {
      onToast('success', '服务器连接正常');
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
        res.success ? `${prov.name || prov.id} 连接成功 (${res.latency_ms}ms)` : res.message,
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
      onToast('success', 'AI 配置已保存');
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
      ? '本地权限文件 (0600)'
      : '系统钥匙串'
    : '浏览器 localStorage';

  return (
    <div
      className="modal-backdrop"
      role="dialog"
      aria-modal="true"
      aria-label="设置"
      onMouseDown={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <div className="modal">
        <div className="modal-header">
          <h3>设置</h3>
          <button type="button" className="icon-btn" onClick={onClose} aria-label="关闭">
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
            常规与连接
          </button>
          <button
            type="button"
            role="tab"
            aria-selected={tab === 'devices'}
            className={tab === 'devices' ? 'active' : ''}
            onClick={() => setTab('devices')}
          >
            设备与跨端
          </button>
          <button
            type="button"
            role="tab"
            aria-selected={tab === 'ai'}
            className={tab === 'ai' ? 'active' : ''}
            onClick={() => setTab('ai')}
          >
            AI 模型配置
          </button>
        </div>

        <div className="modal-body">
          {tab === 'general' && (
            <div className="settings-stack">
              <div className="info-card">
                <div className="section-row">
                  <div>
                    <div className="account-name">
                      <strong>{user?.username || '当前用户'}</strong>
                      <span className={`badge ${user?.is_admin ? 'badge-accent' : ''}`}>
                        {user?.is_admin ? '管理员' : '普通用户'}
                      </span>
                      {user?.totp_enabled && <span className="badge badge-ok">2FA 已启用</span>}
                    </div>
                    <p className="muted">当前客户端：{platformName()}</p>
                  </div>
                </div>
              </div>

              <div className="section-block">
                <h4>外观主题</h4>
                <div className="segmented">
                  {(
                    [
                      ['system', '跟随系统'],
                      ['light', '浅色'],
                      ['dark', '深色'],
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
                <h4>服务器地址</h4>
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
                    {testingHealth ? '检测中...' : '保存并测试'}
                  </button>
                </div>
                {healthText && (
                  <p className={`status-pill ${healthText.ok ? 'ok' : 'fail'}`}>
                    {healthText.text}
                  </p>
                )}
              </div>

              <div className="section-block">
                <h4>运行环境</h4>
                <dl className="kv-list">
                  <div>
                    <dt>平台</dt>
                    <dd>
                      {isTauri() && desktopInfo
                        ? `Tauri Desktop · ${desktopInfo.os} / ${desktopInfo.arch} · v${desktopInfo.version}`
                        : platformName()}
                    </dd>
                  </div>
                  <div>
                    <dt>令牌存储</dt>
                    <dd>{storageLabel}</dd>
                  </div>
                </dl>
              </div>

              <div className="section-block">
                <h4>会话安全</h4>
                <div className="inline-row">
                  <button
                    type="button"
                    className="btn-secondary"
                    onClick={() => void onLogoutCurrent()}
                  >
                    退出当前设备
                  </button>
                  <button
                    type="button"
                    className="btn-danger-outline btn-secondary"
                    onClick={() => void onLogoutAll()}
                  >
                    全部设备下线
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
                <p className="muted">正在加载 AI 配置...</p>
              ) : (
                <>
                  {!user?.is_admin && (
                    <p className="alert alert-info">仅实例管理员可修改全局 AI 模型配置（当前为只读视图）。</p>
                  )}

                  <div className="form-grid">
                    <label className="field">
                      <span>默认供应商</span>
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
                      <span>默认模型</span>
                      <input
                        value={defaultModel}
                        onChange={(e) => setDefaultModel(e.target.value)}
                        disabled={!user?.is_admin}
                        placeholder="如 gpt-4o-mini"
                      />
                    </label>
                    <label className="field">
                      <span>上下文条数</span>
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
                      <span>隐私模式（生效：{effectivePrivacyMode || privacyMode}）</span>
                      <input value={privacyMode} disabled />
                    </label>
                  </div>

                  <label className="field">
                    <span>系统提示词</span>
                    <textarea
                      rows={3}
                      value={systemPrompt}
                      onChange={(e) => setSystemPrompt(e.target.value)}
                      disabled={!user?.is_admin}
                    />
                  </label>

                  <div className="section-block">
                    <h4>供应商列表</h4>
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
                                  {prov.has_api_key ? '已配置密钥' : '未配置密钥'}
                                </span>
                                {user?.is_admin && (
                                  <button
                                    type="button"
                                    className="btn-secondary btn-sm"
                                    disabled={testingProv === prov.id}
                                    onClick={() => void testProvider(prov)}
                                  >
                                    {testingProv === prov.id ? '测试中...' : '测试连接'}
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
                                <span>驱动</span>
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
                                <span>更新 API Key</span>
                                <input
                                  type="password"
                                  value={prov.newApiKey}
                                  onChange={(e) =>
                                    updateProvider(index, { newApiKey: e.target.value })
                                  }
                                  placeholder="留空则保留已保存密钥"
                                  autoComplete="new-password"
                                />
                              </label>
                            )}

                            <label className="field">
                              <span>模型列表（逗号分隔）</span>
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
                                {res.success ? `可用 · ${res.latency_ms}ms` : res.message}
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
                        {aiSaving ? '保存中...' : '保存配置'}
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
