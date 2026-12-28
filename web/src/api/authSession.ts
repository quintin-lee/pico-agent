import { clearAuth, loadAuth, saveAuth, type AuthTokens } from '../auth/store';
import type { Envelope } from './types';
import { getApiBaseUrl } from './clientConfig';

/**
 * Auth/session state for the API client: token store, refresh-on-401 logic and
 * the unauthorized listener registry. Extracted from client.ts to keep the
 * main client under the file-size threshold.
 */

export class ApiError extends Error {
  constructor(
    public code: number,
    message: string,
  ) {
    super(message);
    this.name = 'ApiError';
  }
}

let tokens: AuthTokens | null = null;
let refreshInFlight: Promise<boolean> | null = null;
const unauthorizedListeners = new Set<(reason: string) => void>();

export function onUnauthorized(listener: (reason: string) => void): () => void {
  unauthorizedListeners.add(listener);
  return () => {
    unauthorizedListeners.delete(listener);
  };
}

function notifyUnauthorized(reason: string): void {
  for (const listener of unauthorizedListeners) {
    listener(reason);
  }
}

export async function initClient(): Promise<AuthTokens | null> {
  tokens = await loadAuth();
  return tokens;
}

export function currentTokens(): AuthTokens | null {
  return tokens;
}

export async function setTokens(next: AuthTokens | null): Promise<void> {
  tokens = next;
  if (next) await saveAuth(next);
  else await clearAuth();
}

export async function refreshTokens(): Promise<boolean> {
  if (!tokens?.refreshToken) return false;
  if (!refreshInFlight) {
    const snapshot = tokens;
    refreshInFlight = (async () => {
      try {
        const res = await fetch(`${getApiBaseUrl()}/api/auth/refresh`, {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({
            device_id: snapshot.deviceId,
            refresh_token: snapshot.refreshToken,
          }),
        });
        const json = (await res.json()) as Envelope<{
          token: string;
          refresh_token?: string;
          device_session_id?: number;
        }>;
        if (json.code !== 0 || !json.data?.token) return false;
        // Guard against logout or account switch while refresh was in flight.
        if (
          !tokens ||
          tokens.refreshToken !== snapshot.refreshToken ||
          tokens.deviceId !== snapshot.deviceId
        ) {
          return false;
        }
        tokens = {
          ...tokens,
          token: json.data.token,
          refreshToken: json.data.refresh_token ?? tokens.refreshToken,
          deviceSessionId: json.data.device_session_id ?? tokens.deviceSessionId,
        };
        await saveAuth(tokens);
        return true;
      } catch {
        return false;
      }
    })().finally(() => {
      refreshInFlight = null;
    });
  }
  return refreshInFlight;
}

export async function handleExpiredSession(): Promise<void> {
  await setTokens(null);
  notifyUnauthorized('Login expired; please log in again');
}

export function authHeaders(extra?: HeadersInit): Headers {
  const headers = new Headers(extra);
  if (!headers.has('Content-Type')) {
    headers.set('Content-Type', 'application/json');
  }
  if (tokens?.token) {
    headers.set('Authorization', `Bearer ${tokens.token}`);
  }
  return headers;
}