import { useState, type FormEvent } from 'react';
import { api, setTokens } from '../api/client';
import type { TokenResponse } from '../api/types';
import { getDeviceId } from './store';
import { platformName } from '../platform';

export function Login({ onLogin }: { onLogin: () => void }) {
  const [username, setUsername] = useState('');
  const [password, setPassword] = useState('');
  const [code, setCode] = useState('');
  const [tempToken, setTempToken] = useState<string | null>(null);
  const [error, setError] = useState('');
  const [busy, setBusy] = useState(false);

  async function submit(e: FormEvent) {
    e.preventDefault();
    setBusy(true);
    setError('');
    try {
      const deviceId = await getDeviceId();
      let result: TokenResponse;
      if (tempToken) {
        result = await api<TokenResponse>('/api/auth/2fa/verify-login', {
          method: 'POST',
          body: JSON.stringify({ temp_token: tempToken, code }),
        });
      } else {
        result = await api<TokenResponse>('/api/auth/login', {
          method: 'POST',
          body: JSON.stringify({
            username,
            password,
            device_id: deviceId,
            device_name: platformName(),
          }),
        });
      }

      if (result.require_2fa && result.temp_token) {
        setTempToken(result.temp_token);
        return;
      }

      await setTokens({
        token: result.token,
        refreshToken: result.refresh_token,
        deviceSessionId: result.device_session_id,
        deviceId,
      });
      onLogin();
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setBusy(false);
    }
  }

  return (
    <div className="login">
      <h1>pico-agent</h1>
      <form onSubmit={submit}>
        {tempToken ? (
          <label>
            两步验证码
            <input value={code} onChange={(e) => setCode(e.target.value)} autoFocus />
          </label>
        ) : (
          <>
            <label>
              用户名
              <input value={username} onChange={(e) => setUsername(e.target.value)} autoFocus />
            </label>
            <label>
              密码
              <input
                type="password"
                value={password}
                onChange={(e) => setPassword(e.target.value)}
              />
            </label>
          </>
        )}
        {error && <p className="error">{error}</p>}
        <button type="submit" disabled={busy}>
          {busy ? '请稍候...' : tempToken ? '验证并登录' : '登录'}
        </button>
      </form>
    </div>
  );
}
