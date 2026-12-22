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
  if (!unixSec) return '未知';
  const diff = Math.floor(Date.now() / 1000) - unixSec;
  if (diff < 60) return '刚刚';
  if (diff < 3600) return `${Math.floor(diff / 60)} 分钟前`;
  if (diff < 86400) return `${Math.floor(diff / 3600)} 小时前`;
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
      onToast('success', '已生成一次性登录票据');
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setShareBusy(false);
    }
  }

  async function handleCopy(label: string, text: string) {
    const ok = await copyText(text);
    onToast(ok ? 'success' : 'error', ok ? `已复制${label}` : '复制失败');
  }

  async function revokeDevice(dev: DeviceSession, isCurrent: boolean) {
    setRevokingId(dev.id);
    setError('');
    try {
      await api(`/api/auth/devices/${dev.id}`, { method: 'DELETE' });
      setConfirmId(null);
      if (isCurrent) {
        onToast('info', '当前设备已下线');
        await onCurrentDeviceRevoked();
        return;
      }
      setDevices((prev) => prev.filter((item) => item.id !== dev.id));
      onToast('success', `已下线设备「${dev.device_name || '未知设备'}」`);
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
          <h4>桌面端已启用跨端会话同步</h4>
          <p className="muted">
            当前桌面端与 Web 端共享同一账号下的全部对话历史。若需下线其他浏览器或桌面实例，可在下方设备列表中单独吊销。
          </p>
        </div>
      ) : (
        <div className="info-card">
          <div className="section-row">
            <div>
              <h4>在桌面端免密登录</h4>
              <p className="muted">生成 60 秒单次有效票据，并通过深链唤起 Tauri 桌面客户端。</p>
            </div>
            <button
              type="button"
              className="btn-primary"
              onClick={() => void generateTicket()}
              disabled={shareBusy}
            >
              {shareBusy ? '生成中...' : '生成票据并打开'}
            </button>
          </div>
          {ticket && (
            <div className="ticket-box">
              <div className="ticket-meta">
                <span>剩余有效期：{remainingSec}s</span>
                <span className="muted">仅可使用一次</span>
              </div>
              <div className="ticket-line">
                <code>{deepLinkUrl}</code>
                <button
                  type="button"
                  className="btn-secondary btn-sm"
                  onClick={() => void handleCopy('深链', deepLinkUrl)}
                >
                  复制深链
                </button>
              </div>
              <div className="ticket-line">
                <code>{ticket}</code>
                <button
                  type="button"
                  className="btn-secondary btn-sm"
                  onClick={() => void handleCopy('票据', ticket)}
                >
                  复制票据
                </button>
              </div>
            </div>
          )}
        </div>
      )}

      <div className="section-block">
        <div className="section-row">
          <h4>已登录设备</h4>
          <button
            type="button"
            className="btn-secondary btn-sm"
            onClick={() => void loadDevices()}
            disabled={loading}
          >
            {loading ? '刷新中...' : '刷新'}
          </button>
        </div>

        {error && <p className="alert alert-error">{error}</p>}

        {loading ? (
          <p className="muted">正在加载设备列表...</p>
        ) : devices.length === 0 ? (
          <p className="muted">暂无活跃设备记录（使用账号密码登录时会自动绑定当前设备）。</p>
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
                      <strong>{dev.device_name || '未知设备'}</strong>
                      {isCurrent && <span className="badge badge-accent">当前设备</span>}
                    </div>
                    <div className="device-meta">
                      <span>ID: {dev.device_id.slice(0, 12)}…</span>
                      <span>最近活跃：{formatUnixTime(dev.last_used_at)}</span>
                      <span>登录于：{formatUnixTime(dev.created_at)}</span>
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
                          确认退出
                        </button>
                        <button
                          type="button"
                          className="btn-secondary btn-sm"
                          onClick={() => setConfirmId(null)}
                        >
                          取消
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
                        {revokingId === dev.id ? '处理中...' : '下线'}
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
