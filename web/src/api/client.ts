import type { ChatStreamEvent, CloudAutomationEvent, Envelope } from './types';
import { getApiBaseUrl } from './clientConfig';
import {
  ApiError,
  authHeaders,
  currentTokens,
  handleExpiredSession,
  refreshTokens,
} from './authSession';

export { ApiError } from './authSession';
export {
  currentTokens,
  handleExpiredSession,
  initClient,
  onUnauthorized,
  setTokens,
} from './authSession';
export { getDefaultApiBaseUrl, getApiBaseUrl, setApiBaseUrl } from './clientConfig';

export async function checkServerHealth(
  baseUrl?: string,
): Promise<{ ok: boolean; latencyMs: number; service?: string; error?: string }> {
  const target = baseUrl !== undefined ? baseUrl.replace(/\/+$/, '') : getApiBaseUrl();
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

/** JSON API call with one automatic token refresh on 401 / code 1001. */
export async function api<T>(
  path: string,
  init?: RequestInit,
  allowRetry = true,
  withAuth = true,
): Promise<T> {
  const sentToken = withAuth ? currentTokens()?.token : undefined;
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
    if (!currentTokens()?.token) {
      throw new ApiError(401, 'Login expired; please log in again');
    }
    const nowToken = currentTokens()!.token;
    if (allowRetry && nowToken !== sentToken) {
      return api<T>(path, init, false, withAuth);
    }
    if (allowRetry && (await refreshTokens())) {
      return api<T>(path, init, false, withAuth);
    }
    if (currentTokens()?.token === sentToken) {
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
    if (!currentTokens()?.token) {
      throw new ApiError(1001, json.message || 'Login expired; please log in again');
    }
    const nowToken = currentTokens()!.token;
    if (allowRetry && nowToken !== sentToken) {
      return api<T>(path, init, false, withAuth);
    }
    if (allowRetry && (await refreshTokens())) {
      return api<T>(path, init, false, withAuth);
    }
    if (currentTokens()?.token === sentToken) {
      await handleExpiredSession();
    }
    throw new ApiError(1001, json.message || 'Login expired; please log in again');
  }
  if (!res.ok || json.code !== 0) {
    throw new ApiError(json.code || res.status, json.message || `HTTP ${res.status}`);
  }
  return json.data;
}

/** Shared SSE frame reader: yields {event, data} pairs from a fetch body. */
async function* readSseFrames(
  res: Response,
): AsyncGenerator<{ event?: string; data: string }> {
  const reader = res.body!.getReader();
  const decoder = new TextDecoder();
  let buffer = '';
  let event: string | undefined;
  let data = '';

  const emit = function* (): Generator<{ event?: string; data: string }> {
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

  const sentToken = currentTokens()?.token;
  let retryToken: string | undefined;
  const retryWithRefresh = async (): Promise<Response> => {
    if (!currentTokens()?.token) throw new ApiError(401, 'Login expired; please log in again');
    if (currentTokens()!.token === sentToken && !(await refreshTokens())) {
      if (currentTokens()?.token === sentToken) await handleExpiredSession();
      throw new ApiError(401, 'Login expired; please log in again');
    }
    retryToken = currentTokens()?.token;
    return doFetch();
  };
  let res = await doFetch();
  if (res.status === 401 && sentToken) {
    res = await retryWithRefresh();
    if (res.status === 401) {
      if (retryToken && currentTokens()?.token === retryToken) await handleExpiredSession();
      throw new ApiError(401, 'Login expired; please log in again');
    }
  }
  if ((res.headers.get('content-type') || '').includes('application/json')) {
    let json: Envelope<unknown>;
    try { json = (await res.json()) as Envelope<unknown>; }
    catch { throw new ApiError(res.status, `chat failed: HTTP ${res.status}`); }
    if (json.code === 1001 && sentToken && !retryToken) {
      res = await retryWithRefresh();
      const retryCt = res.headers.get('content-type') || '';
      if (res.status === 401 || retryCt.includes('application/json')) {
        if (res.status === 401) {
          if (retryToken && currentTokens()?.token === retryToken) await handleExpiredSession();
          throw new ApiError(401, 'Login expired; please log in again');
        }
        /* Re-read the retried response body: reusing the stale `json` from the
         * original (pre-refresh) response would surface an outdated error and
         * leave the new body unconsumed. */
        let retryJson: Envelope<unknown>;
        try { retryJson = (await res.json()) as Envelope<unknown>; }
        catch { throw new ApiError(res.status, `chat failed: HTTP ${res.status}`); }
        throw new ApiError(retryJson.code || res.status || 500, retryJson.message || `HTTP ${res.status}`);
      }
    } else {
      throw new ApiError(json.code || res.status || 500, json.message || `HTTP ${res.status}`);
    }
  }

  if (!res.ok || !res.body) {
    const fallbackText = await res.text().catch(() => '');
    throw new ApiError(res.status, fallbackText || `chat failed: HTTP ${res.status}`);
  }

  yield* readSseFrames(res);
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

  for await (const frame of readSseFrames(res)) {
    if (!frame.event) continue;
    let parsed: Record<string, unknown> = {};
    try {
      parsed = JSON.parse(frame.data) as Record<string, unknown>;
    } catch {
      parsed = {};
    }
    yield {
      event: frame.event,
      automation_id: String(parsed.automation_id ?? ''),
      session_id: typeof parsed.session_id === 'number' ? parsed.session_id : null,
      error: typeof parsed.error === 'string' ? parsed.error : null,
      started_at: typeof parsed.started_at === 'number' ? parsed.started_at : undefined,
      finished_at: typeof parsed.finished_at === 'number' ? parsed.finished_at : undefined,
    };
  }
}

export async function listRunners(): Promise<import('./types').RunnerInfo[]> {
  return api<import('./types').RunnerInfo[]>('/api/runners');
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