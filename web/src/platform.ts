/** Platform adapter: the same React bundle runs in a browser and in Tauri. */

declare global {
  interface Window {
    __TAURI_INTERNALS__?: unknown;
    __TAURI__?: unknown;
  }
}

export function isTauri(): boolean {
  return '__TAURI_INTERNALS__' in window || '__TAURI__' in window;
}

/** Returns null when the command is unavailable (e.g. running in a browser). */
export async function tauriInvoke<T>(
  cmd: string,
  args?: Record<string, unknown>,
): Promise<T | null> {
  if (!isTauri()) {
    return null;
  }
  try {
    const tauri = (window as Window & {
      __TAURI__?: { invoke?: (c: string, a?: Record<string, unknown>) => Promise<T> };
    }).__TAURI__;
    if (tauri?.invoke) {
      return await tauri.invoke(cmd, args);
    }
    // Tauri v2 exposes invoke under core when the API package is used.
    const internals = (window as Window & {
      __TAURI_INTERNALS__?: { invoke?: (c: string, a?: Record<string, unknown>) => Promise<T> };
    }).__TAURI_INTERNALS__;
    return internals?.invoke ? await internals.invoke(cmd, args) : null;
  } catch {
    return null;
  }
}

export function platformName(): string {
  if (isTauri()) {
    return 'Desktop';
  }
  const ua = navigator.userAgent;
  if (/Macintosh|Mac OS X/.test(ua)) return 'Web (macOS)';
  if (/Windows/.test(ua)) return 'Web (Windows)';
  if (/Linux/.test(ua)) return 'Web (Linux)';
  return 'Web';
}
