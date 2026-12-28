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