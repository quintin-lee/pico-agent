import { useCallback, useEffect, useRef, type Dispatch, type MutableRefObject, type SetStateAction } from 'react';
import { listen } from '@tauri-apps/api/event';
import { api, initClient, onUnauthorized, setTokens } from './api/client';
import type {
  Message,
  Session,
  SyncStatus,
  TokenResponse,
  UserProfile,
} from './api/types';
import { getDeviceId } from './auth/store';
import type { ToastType } from './components/Toast';
import {
  applyTheme,
  getDesktopInfo,
  isTauri,
  platformName,
  tauriInvoke,
  type ThemeMode,
} from './platform';
import { SyncPoller } from './sync/poller';

export function sortSessions(list: Session[]): Session[] {
  return [...list].sort((a, b) => {
    const cmp = (b.updated_at || '').localeCompare(a.updated_at || '');
    return cmp !== 0 ? cmp : b.id - a.id;
  });
}

interface UseAppBootstrapOptions {
  theme: ThemeMode;
  clearWorkspaceState: () => void;
  setAuthed: Dispatch<SetStateAction<boolean>>;
  setReady: Dispatch<SetStateAction<boolean>>;
  setLoginNotice: Dispatch<SetStateAction<string>>;
  pushToast: (type: ToastType, text: string) => void;
}

export function useAppBootstrap({
  theme,
  clearWorkspaceState,
  setAuthed,
  setReady,
  setLoginNotice,
  pushToast,
}: UseAppBootstrapOptions) {
  const redeemedTicketsRef = useRef(new Set<string>());
  const initialThemeRef = useRef(theme);

  const exchangeTicket = useCallback(
    async (ticket: string) => {
      const clean = ticket.trim();
      if (!clean || redeemedTicketsRef.current.has(clean)) return;
      redeemedTicketsRef.current.add(clean);
      try {
        await getDesktopInfo();
        const deviceId = await getDeviceId();
        const result = await api<TokenResponse>(
          '/api/auth/device-ticket/exchange',
          {
            method: 'POST',
            body: JSON.stringify({
              ticket: clean,
              device_id: deviceId,
              device_name: platformName(),
              platform: isTauri() ? 'desktop' : 'web',
            }),
          },
          false,
          false,
        );
        await setTokens({
          token: result.token,
          refreshToken: result.refresh_token,
          deviceSessionId: result.device_session_id,
          deviceId,
        });
        setLoginNotice('');
        setAuthed(true);
        pushToast('success', 'Passwordless login completed via login ticket');
      } catch (err) {
        redeemedTicketsRef.current.delete(clean);
        const msg = err instanceof Error ? err.message : String(err);
        pushToast('error', `Ticket login failed: ${msg}`);
        throw err;
      }
    },
    [pushToast, setAuthed, setLoginNotice],
  );

  // Startup: theme, desktop info, persisted auth, unauthorized hook, deep-link listener.
  useEffect(() => {
    applyTheme(initialThemeRef.current);
    let alive = true;

    const offUnauthorized = onUnauthorized((reason) => {
      clearWorkspaceState();
      setLoginNotice(reason);
    });

    void (async () => {
      const tokens = await initClient();
      await getDesktopInfo(true);
      if (!alive) return;
      setAuthed(Boolean(tokens?.token));
      setReady(true);

      if (isTauri()) {
        const pending = await tauriInvoke<string | null>('take_pending_ticket');
        if (alive && pending) {
          void exchangeTicket(pending).catch(() => undefined);
        }
      }
    })();

    let unlisten: (() => void) | undefined;
    if (isTauri()) {
      void listen<string>('auth-ticket', () => {
        void (async () => {
          const pending = await tauriInvoke<string | null>('take_pending_ticket');
          if (alive && pending) {
            void exchangeTicket(pending).catch(() => undefined);
          }
        })();
      }).then((fn) => {
        if (!alive) {
          fn();
          return;
        }
        unlisten = fn;
      });
    }

    return () => {
      alive = false;
      offUnauthorized();
      unlisten?.();
    };
  }, [clearWorkspaceState, exchangeTicket, setAuthed, setLoginNotice, setReady]);

  return { exchangeTicket };
}

interface UseAppSyncOptions {
  authed: boolean;
  selectedId: number | null;
  selectedRef: MutableRefObject<number | null>;
  pollerRef: MutableRefObject<SyncPoller | null>;
  loadAiMetadata: () => Promise<void>;
  setUser: Dispatch<SetStateAction<UserProfile | null>>;
  setSessions: Dispatch<SetStateAction<Session[]>>;
  setSelectedId: Dispatch<SetStateAction<number | null>>;
  setExternal: Dispatch<SetStateAction<Message[]>>;
  setSyncStatus: Dispatch<SetStateAction<SyncStatus>>;
  pushToast: (type: ToastType, text: string) => void;
}

export function useAppSync({
  authed,
  selectedId,
  selectedRef,
  pollerRef,
  loadAiMetadata,
  setUser,
  setSessions,
  setSelectedId,
  setExternal,
  setSyncStatus,
  pushToast,
}: UseAppSyncOptions) {
  useEffect(() => {
    selectedRef.current = selectedId;
    pollerRef.current?.setActiveSession(selectedId);
  }, [pollerRef, selectedId, selectedRef]);

  // Authenticated lifecycle: fetch profile, AI metadata, and start sync poller.
  useEffect(() => {
    if (!authed) return;
    let alive = true;

    void api<UserProfile>('/api/auth/me')
      .then((profile) => {
        if (alive) setUser(profile);
      })
      .catch(() => undefined);

    void loadAiMetadata();

    const poller = new SyncPoller({
      onSessionsDelta: (delta) => {
        setSessions((prev) => {
          const map = new Map(prev.map((s) => [s.id, s]));
          for (const s of delta) map.set(s.id, s);
          return sortSessions([...map.values()]);
        });
      },
      onSessionsReplaced: (list) => {
        setSessions(sortSessions(list));
        const cur = selectedRef.current;
        if (cur !== null && !list.some((s) => s.id === cur)) {
          setSelectedId(null);
          setExternal([]);
          pushToast('info', 'Current session was deleted on another device');
        }
      },
      onMessages: (sessionId, messages) => {
        if (sessionId === selectedRef.current) {
          setExternal((prev) => [...prev, ...messages]);
        }
      },
      onStatus: setSyncStatus,
    });
    pollerRef.current = poller;
    poller.setActiveSession(selectedRef.current);
    poller.start();

    return () => {
      alive = false;
      poller.stop();
      if (pollerRef.current === poller) pollerRef.current = null;
    };
  }, [
    authed,
    loadAiMetadata,
    pollerRef,
    pushToast,
    selectedRef,
    setExternal,
    setSelectedId,
    setSessions,
    setSyncStatus,
    setUser,
  ]);
}

interface UseAppShortcutsOptions {
  authed: boolean;
  onNewChat: () => void;
  onToggleSidebar: () => void;
}

// Global keyboard shortcuts: Ctrl/Cmd+N (new chat), Ctrl/Cmd+B (toggle sidebar).
export function useAppShortcuts({
  authed,
  onNewChat,
  onToggleSidebar,
}: UseAppShortcutsOptions) {
  useEffect(() => {
    if (!authed) return;
    function onKeyDown(e: KeyboardEvent) {
      if ((e.ctrlKey || e.metaKey) && !e.shiftKey && !e.altKey) {
        const key = e.key.toLowerCase();
        if (key === 'n') {
          e.preventDefault();
          onNewChat();
        } else if (key === 'b') {
          e.preventDefault();
          onToggleSidebar();
        }
      }
    }
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, [authed, onNewChat, onToggleSidebar]);
}
