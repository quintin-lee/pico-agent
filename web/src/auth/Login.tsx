import { useState, type FormEvent } from 'react';
import {
  api,
  checkServerHealth,
  getApiBaseUrl,
  setApiBaseUrl,
  setTokens,
} from '../api/client';
import type { TokenResponse } from '../api/types';
import { getDeviceId } from './store';
import { isTauri, platformName } from '../platform';

interface Props {
  onLogin: () => void;
  onExchangeTicket: (ticket: string) => Promise<void>;
  notice?: string;
}

function extractTicket(raw: string): string {
  const trimmed = raw.trim();
  if (!trimmed) return '';
  if (/^pico-agent:\/\//i.test(trimmed)) {
    const withoutHash = trimmed.split('#')[0];
    const query = withoutHash.split('?')[1] ?? '';
    for (const pair of query.split('&')) {
      const idx = pair.indexOf('=');
      if (idx === -1) continue;
      const key = pair.slice(0, idx);
      const val = pair.slice(idx + 1);
      if (key === 'ticket') {
        try {
          return decodeURIComponent(val).trim();
        } catch {
          return val.trim();
        }
      }
    }
    return '';
  }
  return trimmed;
}

export function Login({ onLogin, onExchangeTicket, notice }: Props) {
  const [mode, setMode] = useState<'login' | 'register'>('login');
  const [username, setUsername] = useState('');
  const [password, setPassword] = useState('');
  const [confirmPassword, setConfirmPassword] = useState('');
  const [code, setCode] = useState('');
  const [tempToken, setTempToken] = useState<string | null>(null);
  const [error, setError] = useState('');
  const [busy, setBusy] = useState(false);

  const [showServer, setShowServer] = useState(false);
  const [serverUrl, setServerUrl] = useState(() => getApiBaseUrl());
  const [healthStatus, setHealthStatus] = useState<{
    ok: boolean;
    text: string;
  } | null>(null);
  const [checkingHealth, setCheckingHealth] = useState(false);

  const [showTicket, setShowTicket] = useState(false);
  const [ticketInput, setTicketInput] = useState('');

  async function testConnection() {
    setCheckingHealth(true);
    setHealthStatus(null);
    const normalized = setApiBaseUrl(serverUrl);
    setServerUrl(normalized);
    const result = await checkServerHealth(normalized);
    if (result.ok) {
      setHealthStatus({ ok: true, text: `OK · ${result.latencyMs}ms` });
    } else {
      setHealthStatus({ ok: false, text: result.error || 'Connection failed' });
    }
    setCheckingHealth(false);
  }

  async function submit(e: FormEvent) {
    e.preventDefault();
    setError('');

    const normalizedUrl = setApiBaseUrl(serverUrl);
    setServerUrl(normalizedUrl);

    if (!tempToken) {
      if (mode === 'register') {
        if (username.trim().length < 2) {
          setError('Username must be at least 2 characters');
          return;
        }
        if (password.length < 6) {
          setError('Password must be at least 6 characters');
          return;
        }
        if (password !== confirmPassword) {
          setError('The two passwords do not match');
          return;
        }
      } else if (!username.trim() || !password) {
        setError('Please enter a username and password');
        return;
      }
    }

    setBusy(true);
    try {
      const deviceId = await getDeviceId();
      let result: TokenResponse;
      if (tempToken) {
        result = await api<TokenResponse>(
          '/api/auth/2fa/verify-login',
          {
            method: 'POST',
            body: JSON.stringify({
              temp_token: tempToken,
              code: code.trim(),
              device_id: deviceId,
              device_name: platformName(),
            }),
          },
          false,
          false,
        );
      } else if (mode === 'register') {
        result = await api<TokenResponse>(
          '/api/auth/register',
          {
            method: 'POST',
            body: JSON.stringify({
              username: username.trim(),
              password,
              device_id: deviceId,
              device_name: platformName(),
            }),
          },
          false,
          false,
        );
      } else {
        result = await api<TokenResponse>(
          '/api/auth/login',
          {
            method: 'POST',
            body: JSON.stringify({
              username: username.trim(),
              password,
              device_id: deviceId,
              device_name: platformName(),
            }),
          },
          false,
          false,
        );
      }

      if (result.require_2fa && result.temp_token) {
        setTempToken(result.temp_token);
        setCode('');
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

  async function redeemTicket(e: FormEvent) {
    e.preventDefault();
    setError('');
    const ticket = extractTicket(ticketInput);
    if (!ticket) {
      setError('Please enter a valid login ticket or pico-agent:// deep link');
      return;
    }
    setApiBaseUrl(serverUrl);
    setBusy(true);
    try {
      await onExchangeTicket(ticket);
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setBusy(false);
    }
  }

  return (
    <div className="login-page">
      <div className="login-card">
        <div className="login-brand">
          <div className="brand-mark" aria-hidden="true">
            <svg viewBox="0 0 64 64" width="36" height="36">
              <defs>
                <linearGradient id="login-bg" x1="0" y1="0" x2="1" y2="1">
                  <stop offset="0%" stopColor="#4f46e5" />
                  <stop offset="100%" stopColor="#2563eb" />
                </linearGradient>
              </defs>
              <rect x="2" y="2" width="60" height="60" rx="16" fill="url(#login-bg)" />
              <path
                d="M32 13l4.6 13.4L50 31l-13.4 4.6L32 49l-4.6-13.4L14 31l13.4-4.6L32 13z"
                fill="#fff"
              />
              <circle cx="46" cy="18" r="3" fill="#c7d2fe" />
            </svg>
          </div>
          <div>
            <h1>pico-agent</h1>
            <p className="login-subtitle">Cross-device synced AI chat and agent workspace</p>
          </div>
        </div>

        {notice && <p className="alert alert-info">{notice}</p>}

        {!tempToken && (
          <div className="segmented" role="tablist" aria-label="Login method">
            <button
              type="button"
              role="tab"
              aria-selected={mode === 'login'}
              className={mode === 'login' ? 'active' : ''}
              onClick={() => {
                setMode('login');
                setError('');
              }}
            >
               Log in
            </button>
            <button
              type="button"
              role="tab"
              aria-selected={mode === 'register'}
              className={mode === 'register' ? 'active' : ''}
              onClick={() => {
                setMode('register');
                setError('');
              }}
            >
               Create account
            </button>
          </div>
        )}

        <form onSubmit={submit} className="login-form">
          {tempToken ? (
            <>
              <label className="field">
                <span>Two-factor code (TOTP or backup code)</span>
                <input
                  value={code}
                  onChange={(e) => setCode(e.target.value)}
                  placeholder="Please enter the 6-digit verification code"
                  autoFocus
                  autoComplete="one-time-code"
                />
              </label>
              <button
                type="button"
                className="btn-link"
                onClick={() => {
                  setTempToken(null);
                  setCode('');
                  setError('');
                }}
              >
                ← Back to login
              </button>
            </>
          ) : (
            <>
              <label className="field">
                <span>Username</span>
                <input
                  value={username}
                  onChange={(e) => setUsername(e.target.value)}
                  placeholder="Please enter a username"
                  autoFocus
                  autoComplete="username"
                />
              </label>
              <label className="field">
                <span>Password</span>
                <input
                  type="password"
                  value={password}
                  onChange={(e) => setPassword(e.target.value)}
                  placeholder={mode === 'register' ? 'At least 6 characters' : 'Please enter a password'}
                  autoComplete={mode === 'register' ? 'new-password' : 'current-password'}
                />
              </label>
              {mode === 'register' && (
                <label className="field">
                  <span>Confirm password</span>
                  <input
                    type="password"
                    value={confirmPassword}
                    onChange={(e) => setConfirmPassword(e.target.value)}
                    placeholder="Re-enter password"
                    autoComplete="new-password"
                  />
                </label>
              )}
            </>
          )}

          {error && <p className="alert alert-error">{error}</p>}

          <button type="submit" className="btn-primary btn-block" disabled={busy}>
            {busy
              ? 'Please wait...'
              : tempToken
                ? 'Verify and log in'
                : mode === 'register'
                  ? 'Create account and enter'
                  : 'Log in'}
          </button>
        </form>

        <div className="login-extras">
          <button
            type="button"
            className="disclosure-toggle"
            onClick={() => setShowServer((v) => !v)}
          >
            <span>Server URL</span>
            <span className="muted-mono">{showServer ? 'Collapse' : serverUrl}</span>
          </button>
          {showServer && (
            <div className="disclosure-body">
              <div className="inline-row">
                <input
                  value={serverUrl}
                  onChange={(e) => setServerUrl(e.target.value)}
                  onBlur={() => setServerUrl(setApiBaseUrl(serverUrl))}
                  placeholder="http://localhost:8080"
                />
                <button
                  type="button"
                  className="btn-secondary"
                  onClick={() => void testConnection()}
                  disabled={checkingHealth}
                >
                  {checkingHealth ? 'Testing...' : 'Test connection'}
                </button>
              </div>
              {healthStatus && (
                <p className={`status-pill ${healthStatus.ok ? 'ok' : 'fail'}`}>
                  {healthStatus.text}
                </p>
              )}
            </div>
          )}

          {isTauri() && (
            <>
              <button
                type="button"
                className="disclosure-toggle"
                onClick={() => setShowTicket((v) => !v)}
              >
                <span>Passwordless login with browser ticket</span>
                <span className="muted-mono">{showTicket ? 'Collapse' : 'Expand'}</span>
              </button>
              {showTicket && (
                <form onSubmit={redeemTicket} className="disclosure-body">
                  <input
                    value={ticketInput}
                    onChange={(e) => setTicketInput(e.target.value)}
                    placeholder="Paste pico-agent://auth?ticket=... or a ticket"
                  />
                  <button
                    type="submit"
                    className="btn-secondary btn-block"
                    disabled={busy || !ticketInput.trim()}
                  >
                     Exchange ticket and log in
                  </button>
                </form>
              )}
            </>
          )}
        </div>
      </div>
    </div>
  );
}
