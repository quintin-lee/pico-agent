import { useEffect, useState } from 'react';
import {
  checkServerHealth,
  getApiBaseUrl,
  setApiBaseUrl,
} from '../api/client';
import type { UserProfile } from '../api/types';
import { DevicePanel } from '../auth/DeviceShare';
import {
  getDesktopInfo,
  saveTheme,
  type DesktopInfo,
  type ThemeMode,
} from '../platform';
import { SettingsModalAiTab, useSettingsModalAi } from './SettingsModalAiTab';
import { SettingsModalGeneralTab } from './SettingsModalGeneralTab';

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

  const aiState = useSettingsModalAi({
    active: tab === 'ai',
    onAiSettingsSaved,
    onToast,
  });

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
            <SettingsModalGeneralTab
              user={user}
              theme={theme}
              desktopInfo={desktopInfo}
              serverUrl={serverUrl}
              healthText={healthText}
              testingHealth={testingHealth}
              onServerUrlChange={setServerUrl}
              onThemeSelect={handleThemeSelect}
              onSaveAndTestServer={() => void handleSaveAndTestServer()}
              onLogoutCurrent={onLogoutCurrent}
              onLogoutAll={onLogoutAll}
            />
          )}

          {tab === 'devices' && (
            <DevicePanel
              onCurrentDeviceRevoked={onLogoutCurrent}
              onToast={onToast}
            />
          )}

          {tab === 'ai' && (
            <SettingsModalAiTab user={user} state={aiState} />
          )}
        </div>
      </div>
    </div>
  );
}
