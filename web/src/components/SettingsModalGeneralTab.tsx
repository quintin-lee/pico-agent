import type { UserProfile } from '../api/types';
import {
  isTauri,
  platformName,
  type DesktopInfo,
  type ThemeMode,
} from '../platform';

interface SettingsModalGeneralTabProps {
  user: UserProfile | null;
  theme: ThemeMode;
  desktopInfo: DesktopInfo | null;
  serverUrl: string;
  healthText: { ok: boolean; text: string } | null;
  testingHealth: boolean;
  onServerUrlChange: (url: string) => void;
  onThemeSelect: (mode: ThemeMode) => void;
  onSaveAndTestServer: () => void;
  onLogoutCurrent: () => Promise<void>;
  onLogoutAll: () => Promise<void>;
}

export function SettingsModalGeneralTab({
  user,
  theme,
  desktopInfo,
  serverUrl,
  healthText,
  testingHealth,
  onServerUrlChange,
  onThemeSelect,
  onSaveAndTestServer,
  onLogoutCurrent,
  onLogoutAll,
}: SettingsModalGeneralTabProps) {
  const storageLabel = isTauri()
    ? desktopInfo?.storage === 'file'
      ? 'Local permissions file (0600)'
      : 'System keychain'
    : 'Browser localStorage';

  return (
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
              onClick={() => onThemeSelect(val)}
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
            onChange={(e) => onServerUrlChange(e.target.value)}
            placeholder="http://localhost:8080"
          />
          <button
            type="button"
            className="btn-secondary"
            onClick={onSaveAndTestServer}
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
  );
}
