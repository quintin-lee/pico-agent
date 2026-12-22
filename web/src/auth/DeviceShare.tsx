import { useState } from 'react';
import { api } from '../api/client';

/** Generate a one-time ticket and hand it to the desktop app via deep link. */
export function DeviceShare() {
  const [ticket, setTicket] = useState<string | null>(null);
  const [error, setError] = useState('');

  async function share() {
    setError('');
    try {
      const data = await api<{ ticket: string; expires_in: number }>('/api/auth/device-ticket', {
        method: 'POST',
      });
      setTicket(data.ticket);
      const url = `pico-agent://auth?ticket=${encodeURIComponent(data.ticket)}`;
      window.location.href = url;
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    }
  }

  return (
    <div className="device-share">
      <button onClick={share}>在桌面端登录</button>
      {ticket && (
        <p className="hint">
          若桌面端未自动打开，请手动打开：
          <br />
          <code>pico-agent://auth?ticket={ticket}</code>
          <br />
          票据 60 秒内有效且仅能使用一次。
        </p>
      )}
      {error && <p className="error">{error}</p>}
    </div>
  );
}
