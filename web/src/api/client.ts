import { clearAuth, loadAuth, saveAuth, type AuthTokens } from '../auth/store';
import type { ChatStreamEvent, CloudAutomationEvent, Envelope, RunnerInfo } from './types';

const ENV_API_BASE = import.meta.env.VITE_API_BASE_URL;
// "/" (or empty) means same-origin, e.g. behind the bundled nginx reverse proxy.
const DEFAULT_API_BASE = (ENV_API_BASE === '/' || ENV_API_BASE === ''
  ? typeof window !== 'undefined'
    ? window.location.origin
    : ''
  : ENV_API_BASE || 'http://localhost:8080'
).replace(/\/+$/, '');
const API_BASE_KEY = 'pico-agent-api-base';

export function getDefaultApiBaseUrl(): string {
  return DEFAULT_API_BASE;
}

function normalizeBaseUrl(raw: string): string {
  const trimmed = raw.trim().replace(/\/+$/, '');
  if (!trimmed) return DEFAULT_API_BASE;
  if (/^https?:\/\//i.test(trimmed)) return trimmed;
  return `http://${trimmed}`;
}

export function getApiBaseUrl(): string {
  try {
    const saved = localStorage.getItem(API_BASE_KEY);
    if (saved && saved.trim()) {
      return normalizeBaseUrl(saved);
    }
  } catch {
    // Ignore storage errors.
  }
  return DEFAULT_API_BASE;
}

export function setApiBaseUrl(url: string): string {
  const trimmed = url.trim();
  if (!trimmed) {
    try {
      localStorage.removeItem(API_BASE_KEY);
    } catch {
      // Ignore storage errors.
    }
    return DEFAULT_API_BASE;
  }
  const normalized = normalizeBaseUrl(trimmed);
  try {
    localStorage.setItem(API_BASE_KEY, normalized);
  } catch {
    // Ignore storage errors.
  }
  return normalized;
}

export async function checkServerHealth(
  baseUrl?: string,
): Promise<{ ok: boolean; latencyMs: number; service?: string; error?: string }> {
  const target = baseUrl !== undefined ? normalizeBaseUrl(baseUrl) : getApiBaseUrl();
  const started = performance.now();
  const controller = new AbortController();
  const timer = window.setTimeout(() => controller.abort(), 5000);
  try {
    const res = await fetch(`${target}/healthz`, {
      method: 'GET',
      signal: controller.signal,
    });
    const latencyMs = Math.max(1, Math.round(performance.now() - started));
    if (!res.ok) {
      return { ok: false, latencyMs, error: `HTTP ${res.status}` };
    }
    const json = (await res.json().catch(() => ({}))) as { status?: string; service?: string };
    if (json.status === 'up' || json.service) {
      return { ok: true, latencyMs, service: json.service };
    }
    return { ok: true, latencyMs };
  } catch (err) {
    const latencyMs = Math.round(performance.now() - started);
    if (err instanceof DOMException && err.name === 'AbortError') {
      return { ok: false, latencyMs, error: 'Connection timed out (5s)' };
    }
    return { ok: false, latencyMs, error: err instanceof Error ? err.message : 'Cannot connect to server' };
  } finally {
    window.clearTimeout(timer);
  }
}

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

async function refreshTokens(): Promise<boolean> {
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

async function handleExpiredSession(): Promise<void> {
  await setTokens(null);
  notifyUnauthorized('Login expired; please log in again');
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

/** JSON API call with one automatic token refresh on 401 / code 1001. */
export async function api<T>(
  path: string,
  init?: RequestInit,
  allowRetry = true,
  withAuth = true,
): Promise<T> {
  const sentToken = withAuth ? tokens?.token : undefined;
  const headers = withAuth
    ? authHeaders(init?.headers)
    : (() => {
        const h = new Headers(init?.headers);
        if (!h.has('Content-Type')) {
          h.set('Content-Type', 'application/json');
        }
        return h;
      })();
  const res = await fetch(`${getApiBaseUrl()}${path}`, {
    ...init,
    headers,
  });

  if (res.status === 401 && sentToken) {
    if (!tokens?.token) {
      throw new ApiError(401, 'Login expired; please log in again');
    }
    if (allowRetry && tokens.token !== sentToken) {
      return api<T>(path, init, false, withAuth);
    }
    if (allowRetry && (await refreshTokens())) {
      return api<T>(path, init, false, withAuth);
    }
    if (tokens?.token === sentToken) {
      await handleExpiredSession();
    }
    throw new ApiError(401, 'Login expired; please log in again');
  }

  let json: Envelope<T>;
  try {
    json = (await res.json()) as Envelope<T>;
  } catch {
    throw new ApiError(res.status, `HTTP ${res.status}`);
  }
  if (json.code === 1001 && sentToken) {
    if (!tokens?.token) {
      throw new ApiError(1001, json.message || 'Login expired; please log in again');
    }
    if (allowRetry && tokens.token !== sentToken) {
      return api<T>(path, init, false, withAuth);
    }
    if (allowRetry && (await refreshTokens())) {
      return api<T>(path, init, false, withAuth);
    }
    if (tokens?.token === sentToken) {
      await handleExpiredSession();
    }
    throw new ApiError(1001, json.message || 'Login expired; please log in again');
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
    fetch(`${getApiBaseUrl()}/api/ai/chat`, {
      method: 'POST',
      headers: authHeaders(),
      body: JSON.stringify(body),
      signal,
    });

  const sentToken = tokens?.token;
  let retryToken: string | undefined;
  const retryWithRefresh = async (): Promise<Response> => {
    if (!tokens?.token) throw new ApiError(401, 'Login expired; please log in again');
    if (tokens.token === sentToken && !(await refreshTokens())) {
      if (tokens?.token === sentToken) await handleExpiredSession();
      throw new ApiError(401, 'Login expired; please log in again');
    }
    retryToken = tokens?.token;
    return doFetch();
  };
  let res = await doFetch();
  if (res.status === 401 && sentToken) {
    res = await retryWithRefresh();
    if (res.status === 401) {
      if (retryToken && tokens?.token === retryToken) await handleExpiredSession();
      throw new ApiError(401, 'Login expired; please log in again');
    }
  }
  if ((res.headers.get('content-type') || '').includes('application/json')) {
    let json: Envelope<unknown>;
    try { json = (await res.json()) as Envelope<unknown>; }
    catch { throw new ApiError(res.status, `chat failed: HTTP ${res.status}`); }
    if (json.code === 1001 && sentToken && !retryToken) {
      res = await retryWithRefresh();
      if (res.status === 401 || (res.headers.get('content-type') || '').includes('application/json')) {
        if (retryToken && tokens?.token === retryToken) await handleExpiredSession();
        throw new ApiError(1001, json.message || 'Login expired; please log in again');
      }
    } else {
      throw new ApiError(json.code || res.status || 500, json.message || `HTTP ${res.status}`);
    }
  }

  if (!res.ok || !res.body) {
    const fallbackText = await res.text().catch(() => '');
    throw new ApiError(res.status, fallbackText || `chat failed: HTTP ${res.status}`);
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

  try {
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
        } else if (line.startsWith(':')) {
          // SSE comment / heartbeat frame.
          continue;
        } else if (line.startsWith('event:')) {
          event = line.slice(6).trim();
        } else if (line.startsWith('data:')) {
          data += (data ? '\n' : '') + line.slice(5).trimStart();
        }
      }
    }
    if (buffer.trim().startsWith('data:')) {
      data += (data ? '\n' : '') + buffer.trim().slice(5).trimStart();
    }
    yield* emit();
  } finally {
    await reader.cancel().catch(() => {});
    reader.releaseLock();
  }
}

/**
 * Cloud-automation run event stream (SSE). EventSource cannot send an
 * Authorization header, so we read the response body manually and yield
 * parsed run lifecycle frames (run/started, run/finished, run/failed).
 */
export async function* cloudAutomationEvents(
  signal?: AbortSignal,
): AsyncGenerator<CloudAutomationEvent> {
  const res = await fetch(`${getApiBaseUrl()}/api/ai/automations/events`, {
    method: 'GET',
    headers: authHeaders(),
    signal,
  });
  if (!res.ok || !res.body) {
    const fallbackText = await res.text().catch(() => '');
    throw new ApiError(res.status, fallbackText || `events failed: HTTP ${res.status}`);
  }

  const reader = res.body.getReader();
  const decoder = new TextDecoder();
  let buffer = '';
  let event: string | undefined;
  let data = '';

  const emit = function* (): Generator<CloudAutomationEvent> {
    if (data.length > 0 && event) {
      let parsed: Record<string, unknown> = {};
      try {
        parsed = JSON.parse(data) as Record<string, unknown>;
      } catch {
        parsed = {};
      }
      yield {
        event,
        automation_id: String(parsed.automation_id ?? ''),
        session_id: typeof parsed.session_id === 'number' ? parsed.session_id : null,
        error: typeof parsed.error === 'string' ? parsed.error : null,
        started_at: typeof parsed.started_at === 'number' ? parsed.started_at : undefined,
        finished_at: typeof parsed.finished_at === 'number' ? parsed.finished_at : undefined,
      };
    }
    event = undefined;
    data = '';
  };

  try {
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
        } else if (line.startsWith(':')) {
          // SSE comment / heartbeat frame.
          continue;
        } else if (line.startsWith('event:')) {
          event = line.slice(6).trim();
        } else if (line.startsWith('data:')) {
          data += (data ? '\n' : '') + line.slice(5).trimStart();
        }
      }
    }
    if (buffer.trim().startsWith('data:')) {
      data += (data ? '\n' : '') + buffer.trim().slice(5).trimStart();
    }
    yield* emit();
  } finally {
    await reader.cancel().catch(() => {});
    reader.releaseLock();
  }
}

export async function listRunners(): Promise<RunnerInfo[]> {
  return api<RunnerInfo[]>('/api/runners');
}

export async function deleteRunner(runnerId: string): Promise<void> {
  await api(`/api/runners/${encodeURIComponent(runnerId)}`, { method: 'DELETE' });
}

export async function respondApproval(
  requestId: string,
  decision: 'allow_once' | 'allow_session' | 'deny',
  feedback = '',
): Promise<void> {
  await api(`/api/ai/approvals/${encodeURIComponent(requestId)}/respond`, {
    method: 'POST',
    body: JSON.stringify({ decision, feedback }),
  });
}
