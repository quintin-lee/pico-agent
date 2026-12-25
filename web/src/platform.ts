/** Platform adapter: the same React bundle runs in a browser and in Tauri. */
import { invoke } from '@tauri-apps/api/core';

declare global {
  interface Window {
    __TAURI_INTERNALS__?: unknown;
    __TAURI__?: unknown;
  }
}

export interface DesktopInfo {
  os: string;
  arch: string;
  version: string;
  storage: string;
}

export type ThemeMode = 'system' | 'light' | 'dark';

const THEME_KEY = 'pico-agent-theme';
let cachedDesktopInfo: DesktopInfo | null = null;

export function isTauri(): boolean {
  return '__TAURI_INTERNALS__' in window || '__TAURI__' in window;
}

/** Returns null when unavailable (e.g. running in a browser or command failure). */
export async function tauriInvoke<T>(
  cmd: string,
  args?: Record<string, unknown>,
): Promise<T | null> {
  if (!isTauri()) {
    return null;
  }
  try {
    return await invoke<T>(cmd, args);
  } catch {
    return null;
  }
}

/** Invokes a Tauri command and throws the real backend/Rust error on failure. */
export async function tauriInvokeStrict<T>(
  cmd: string,
  args?: Record<string, unknown>,
): Promise<T> {
  if (!isTauri()) {
    throw new Error('This action is only available in the Tauri desktop app');
  }
  try {
    return await invoke<T>(cmd, args);
  } catch (err) {
    throw new Error(err instanceof Error ? err.message : String(err));
  }
}

export async function getDesktopInfo(forceRefresh = false): Promise<DesktopInfo | null> {
  if (!isTauri()) return null;
  if (cachedDesktopInfo && !forceRefresh) return cachedDesktopInfo;
  const info = await tauriInvoke<DesktopInfo>('get_desktop_info');
  if (info) cachedDesktopInfo = info;
  return info;
}

function formatOsLabel(os: string): string {
  const lower = os.toLowerCase();
  if (lower.includes('darwin') || lower.includes('macos')) return 'macOS';
  if (lower.includes('win')) return 'Windows';
  if (lower.includes('linux')) return 'Linux';
  return os;
}

export function platformName(): string {
  if (isTauri()) {
    if (cachedDesktopInfo?.os) {
      return `Desktop (${formatOsLabel(cachedDesktopInfo.os)})`;
    }
    return 'Desktop';
  }
  const ua = navigator.userAgent;
  if (/Macintosh|Mac OS X/.test(ua)) return 'Web (macOS)';
  if (/Windows/.test(ua)) return 'Web (Windows)';
  if (/Linux/.test(ua)) return 'Web (Linux)';
  return 'Web';
}

export async function copyText(text: string): Promise<boolean> {
  try {
    if (navigator.clipboard?.writeText) {
      await navigator.clipboard.writeText(text);
      return true;
    }
  } catch {
    // Fall back to execCommand below.
  }
  try {
    const ta = document.createElement('textarea');
    ta.value = text;
    ta.setAttribute('readonly', '');
    ta.style.position = 'fixed';
    ta.style.opacity = '0';
    ta.style.pointerEvents = 'none';
    document.body.appendChild(ta);
    ta.select();
    const ok = document.execCommand('copy');
    document.body.removeChild(ta);
    return ok;
  } catch {
    return false;
  }
}

export function loadTheme(): ThemeMode {
  try {
    const raw = localStorage.getItem(THEME_KEY);
    if (raw === 'light' || raw === 'dark' || raw === 'system') {
      return raw;
    }
  } catch {
    // Ignore storage errors.
  }
  return 'system';
}

export function applyTheme(mode: ThemeMode): void {
  const root = document.documentElement;
  if (mode === 'light' || mode === 'dark') {
    root.dataset.theme = mode;
  } else {
    delete root.dataset.theme;
  }
}

export function saveTheme(mode: ThemeMode): void {
  try {
    localStorage.setItem(THEME_KEY, mode);
  } catch {
    // Ignore storage errors.
  }
  applyTheme(mode);
}
