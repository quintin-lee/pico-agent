import { clearAuth, loadAuth, saveAuth, type AuthTokens } from '../auth/store';
import type { ChatStreamEvent, Envelope } from './types';

const BASE = import.meta.env.VITE_API_BASE_URL || 'http://localhost:8080';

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

async function refreshTokens(): Promise<boolean> {
  if (!tokens?.refreshToken) return false;
  if (!refreshInFlight) {
    refreshInFlight = (async () => {
      try {
        const res = await fetch(`${BASE}/api/auth/refresh`, {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({
            device_id: tokens!.deviceId,
            refresh_token: tokens!.refreshToken,
          }),
        });
        const json = (await res.json()) as Envelope<{
          token: string;
          refresh_token?: string;
          device_session_id?: number;
        }>;
        if (json.code !== 0 || !json.data?.token) return false;
        tokens = {
          ...tokens!,
          token: json.data.token,
          refreshToken: json.data.refresh_token ?? tokens!.refreshToken,
          deviceSessionId: json.data.device_session_id ?? tokens!.deviceSessionId,
        };
        await saveAuth(tokens!);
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

function authHeaders(extra?: HeadersInit): Headers {
  const headers = new Headers(extra);
  if (!headers.has('Content-Type')) {
    headers.set('Content-Type', 'application/json');
  }
  if (tokens?.token) {
    headers.set('Authorization', `Bearer ${tokens.token}`);
  }
  return headers;
}

/** JSON API call with one automatic refresh on 401. */
export async function api<T>(path: string, init?: RequestInit, allowRetry = true): Promise<T> {
  const res = await fetch(`${BASE}${path}`, { ...init, headers: authHeaders(init?.headers) });

  if (res.status === 401 && allowRetry && (await refreshTokens())) {
    return api<T>(path, init, false);
  }

  let json: Envelope<T>;
  try {
    json = (await res.json()) as Envelope<T>;
  } catch {
    throw new ApiError(res.status, `HTTP ${res.status}`);
  }
  if (!res.ok || json.code !== 0) {
    throw new ApiError(json.code || res.status, json.message || `HTTP ${res.status}`);
  }
  return json.data;
}

/**
 * SSE chat stream. EventSource cannot send an Authorization header, so we read
 * the response body manually and yield parsed `event:` / `data:` frames.
 */
export async function* chatStream(
  body: Record<string, unknown>,
  signal?: AbortSignal,
): AsyncGenerator<ChatStreamEvent> {
  const doFetch = () =>
    fetch(`${BASE}/api/ai/chat`, {
      method: 'POST',
      headers: authHeaders(),
      body: JSON.stringify(body),
      signal,
    });

  let res = await doFetch();
  if (res.status === 401 && (await refreshTokens())) {
    res = await doFetch();
  }
  if (!res.ok || !res.body) {
    throw new ApiError(res.status, `chat failed: HTTP ${res.status}`);
  }

  const reader = res.body.getReader();
  const decoder = new TextDecoder();
  let buffer = '';
  let event: string | undefined;
  let data = '';

  const emit = function* (): Generator<ChatStreamEvent> {
    if (data.length > 0) {
      yield { event, data };
    }
    event = undefined;
    data = '';
  };

  while (true) {
    const { done, value } = await reader.read();
    if (done) break;
    buffer += decoder.decode(value, { stream: true });
    let nl: number;
    while ((nl = buffer.indexOf('\n')) !== -1) {
      const line = buffer.slice(0, nl).replace(/\r$/, '');
      buffer = buffer.slice(nl + 1);
      if (line === '') {
        yield* emit();
      } else if (line.startsWith('event:')) {
        event = line.slice(6).trim();
      } else if (line.startsWith('data:')) {
        data += (data ? '\n' : '') + line.slice(5).trimStart();
      }
    }
  }
  yield* emit();
}
