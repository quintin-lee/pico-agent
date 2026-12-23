import { useEffect, useState } from 'react';
import { api, currentTokens } from '../api/client';
import type { DeviceSession } from '../api/types';
import { copyText, isTauri } from '../platform';
import { getDeviceId } from './store';

interface DevicePanelProps {
  onCurrentDeviceRevoked: () => Promise<void>;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

function formatUnixTime(unixSec: number): string {
  if (!unixSec) return 'Unknown';
  const diff = Math.floor(Date.now() / 1000) - unixSec;
  if (diff < 60) return 'just now';
  if (diff < 3600) return `${Math.floor(diff / 60)} min ago`;
  if (diff < 86400) return `${Math.floor(diff / 3600)} hours ago`;
  const d = new Date(unixSec * 1000);
  const pad = (n: number) => String(n).padStart(2, '0');
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}`;
}

export function DevicePanel({ onCurrentDeviceRevoked, onToast }: DevicePanelProps) {
  const [ticket, setTicket] = useState<string | null>(null);
  const [remainingSec, setRemainingSec] = useState(0);
  const [shareBusy, setShareBusy] = useState(false);

  const [devices, setDevices] = useState<DeviceSession[]>([]);
  const [loading, setLoading] = useState(true);
  const [revokingId, setRevokingId] = useState<number | null>(null);
  const [confirmId, setConfirmId] = useState<number | null>(null);
  const [error, setError] = useState('');
  const [myDeviceId, setMyDeviceId] = useState('');
  const mySessionId = currentTokens()?.deviceSessionId;

  async function loadDevices() {
    setLoading(true);
    setError('');
    try {
      const [list, devId] = await Promise.all([
        api<DeviceSession[]>('/api/auth/devices'),
        getDeviceId(),
      ]);
      setDevices(Array.isArray(list) ? list : []);
      setMyDeviceId(devId);
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setLoading(false);
    }
  }

  useEffect(() => {
    void loadDevices();
  }, []);

  useEffect(() => {
    if (remainingSec <= 0) return;
    const timer = window.setInterval(() => {
      setRemainingSec((s) => {
        if (s <= 1) {
          setTicket(null);
          return 0;
        }
        return s - 1;
      });
    }, 1000);
    return () => window.clearInterval(timer);
  }, [remainingSec > 0]);

  async function generateTicket() {
    setShareBusy(true);
    setError('');
    try {
      const data = await api<{ ticket: string; expires_in: number }>('/api/auth/device-ticket', {
        method: 'POST',
      });
      setTicket(data.ticket);
      setRemainingSec(data.expires_in || 60);
      const url = `pico-agent://auth?ticket=${encodeURIComponent(data.ticket)}`;
      window.location.href = url;
      onToast('success', 'One-time login ticket generated');
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setShareBusy(false);
    }
  }

  async function handleCopy(label: string, text: string) {
    const ok = await copyText(text);
    onToast(ok ? 'success' : 'error', ok ? `Copied ${label}` : 'Copy failed');
  }

  async function revokeDevice(dev: DeviceSession, isCurrent: boolean) {
    setRevokingId(dev.id);
    setError('');
    try {
      await api(`/api/auth/devices/${dev.id}`, { method: 'DELETE' });
      setConfirmId(null);
      if (isCurrent) {
        onToast('info', 'Current device signed out');
        await onCurrentDeviceRevoked();
        return;
      }
      setDevices((prev) => prev.filter((item) => item.id !== dev.id));
      onToast('success', `Signed out device "${dev.device_name || 'Unknown device'}"`);
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setRevokingId(null);
    }
  }

  const deepLinkUrl = ticket ? `pico-agent://auth?ticket=${encodeURIComponent(ticket)}` : '';

  return (
    <div className="device-panel">
      {isTauri() ? (
        <div className="info-card">
          <h4>Cross-device session sync enabled on desktop</h4>
          <p className="muted">
             This desktop client shares all conversation history under the same account with the Web client. To sign out other browsers or desktop instances, revoke them individually in the device list below.
          </p>
        </div>
      ) : (
        <div className="info-card">
          <div className="section-row">
            <div>
              <h4>Passwordless login on desktop</h4>
              <p className="muted">Generate a single-use ticket valid for 60 seconds and launch the Tauri desktop client via a deep link.</p>
            </div>
            <button
              type="button"
              className="btn-primary"
              onClick={() => void generateTicket()}
              disabled={shareBusy}
            >
              {shareBusy ? 'Generating...' : 'Generate ticket and open'}
            </button>
          </div>
          {ticket && (
            <div className="ticket-box">
              <div className="ticket-meta">
                <span>Remaining validity: {remainingSec}s</span>
                <span className="muted">Single use only</span>
              </div>
              <div className="ticket-line">
                <code>{deepLinkUrl}</code>
                <button
                  type="button"
                  className="btn-secondary btn-sm"
                  onClick={() => void handleCopy('Deep link', deepLinkUrl)}
                >
                   Copy deep link
                </button>
              </div>
              <div className="ticket-line">
                <code>{ticket}</code>
                <button
                  type="button"
                  className="btn-secondary btn-sm"
                  onClick={() => void handleCopy('Ticket', ticket)}
                >
                   Copy ticket
                </button>
              </div>
            </div>
          )}
        </div>
      )}

      <div className="section-block">
        <div className="section-row">
          <h4>Signed-in devices</h4>
          <button
            type="button"
            className="btn-secondary btn-sm"
            onClick={() => void loadDevices()}
            disabled={loading}
          >
            {loading ? 'Refreshing...' : 'Refresh'}
          </button>
        </div>

        {error && <p className="alert alert-error">{error}</p>}

        {loading ? (
          <p className="muted">Loading device list...</p>
        ) : devices.length === 0 ? (
          <p className="muted">No active device records yet (signing in with username and password automatically binds the current device).</p>
        ) : (
          <ul className="device-list">
            {devices.map((dev) => {
              const isCurrent =
                (mySessionId !== undefined && dev.id === mySessionId) ||
                (Boolean(myDeviceId) && dev.device_id === myDeviceId);
              const confirming = confirmId === dev.id;
              return (
                <li key={dev.id} className="device-item">
                  <div className="device-info">
                    <div className="device-title">
                      <strong>{dev.device_name || 'Unknown device'}</strong>
                      {isCurrent && <span className="badge badge-accent">Current device</span>}
                    </div>
                    <div className="device-meta">
                      <span>ID: {dev.device_id.slice(0, 12)}…</span>
                      <span>Last active: {formatUnixTime(dev.last_used_at)}</span>
                      <span>Signed in at: {formatUnixTime(dev.created_at)}</span>
                    </div>
                  </div>
                  <div className="device-actions">
                    {isCurrent && confirming ? (
                      <>
                        <button
                          type="button"
                          className="btn-danger btn-sm"
                          disabled={revokingId === dev.id}
                          onClick={() => void revokeDevice(dev, true)}
                        >
                           Confirm sign-out
                        </button>
                        <button
                          type="button"
                          className="btn-secondary btn-sm"
                          onClick={() => setConfirmId(null)}
                        >
                           Cancel
                        </button>
                      </>
                    ) : (
                      <button
                        type="button"
                        className="btn-secondary btn-sm btn-danger-outline"
                        disabled={revokingId === dev.id}
                        onClick={() =>
                          isCurrent ? setConfirmId(dev.id) : void revokeDevice(dev, false)
                        }
                      >
                        {revokingId === dev.id ? 'Processing...' : 'Sign out'}
                      </button>
                    )}
                  </div>
                </li>
              );
            })}
          </ul>
        )}
      </div>
    </div>
  );
}

/** Legacy alias kept for compatibility. */
export const DeviceShare = DevicePanel;
