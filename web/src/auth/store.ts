import { isTauri, tauriInvoke, tauriInvokeStrict } from '../platform';

export interface AuthTokens {
  token: string;
  refreshToken?: string;
  deviceId: string;
  deviceSessionId?: number;
}

const STORAGE_KEY = 'pico-agent-auth';
const DEVICE_KEY = 'pico-agent-device-id';

function randomId(): string {
  const bytes = new Uint8Array(16);
  crypto.getRandomValues(bytes);
  return Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join('');
}

export async function getDeviceId(): Promise<string> {
  if (isTauri()) {
    const id = await tauriInvoke<string>('get_device_id');
    if (id) return id;
  }
  let id = localStorage.getItem(DEVICE_KEY);
  if (!id) {
    id = randomId();
    localStorage.setItem(DEVICE_KEY, id);
  }
  return id;
}

export async function loadAuth(): Promise<AuthTokens | null> {
  if (isTauri()) {
    const raw = await tauriInvoke<string | null>('auth_load');
    if (!raw) return null;
    try {
      return JSON.parse(raw) as AuthTokens;
    } catch {
      return null;
    }
  }
  const raw = localStorage.getItem(STORAGE_KEY);
  if (!raw) return null;
  try {
    return JSON.parse(raw) as AuthTokens;
  } catch {
    return null;
  }
}

export async function saveAuth(value: AuthTokens): Promise<void> {
  const raw = JSON.stringify(value);
  if (isTauri()) {
    await tauriInvokeStrict<void>('auth_store', { value: raw });
    return;
  }
  localStorage.setItem(STORAGE_KEY, raw);
}

export async function clearAuth(): Promise<void> {
  if (isTauri()) {
    await tauriInvoke('auth_clear');
    return;
  }
  localStorage.removeItem(STORAGE_KEY);
}
