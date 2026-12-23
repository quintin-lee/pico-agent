import { useCallback, useEffect, useRef, useState } from 'react';
import { listen } from '@tauri-apps/api/event';
import {
  api,
  currentTokens,
  initClient,
  onUnauthorized,
  setTokens,
} from './api/client';
import type {
  AiSettings,
  Message,
  ProviderModels,
  Session,
  SyncStatus,
  TokenResponse,
  UserProfile,
} from './api/types';
import { Login } from './auth/Login';
import { getDeviceId } from './auth/store';
import { Chat } from './chat/Chat';
import { SessionList } from './chat/SessionList';
import { CodingWorkbench } from './coding/CodingWorkbench';
import { SettingsModal } from './components/SettingsModal';
import { ToastStack, type ToastItem, type ToastType } from './components/Toast';
import {
  applyTheme,
  getDesktopInfo,
  isTauri,
  loadTheme,
  platformName,
  tauriInvoke,
  type ThemeMode,
} from './platform';
import { SyncPoller } from './sync/poller';

function sortSessions(list: Session[]): Session[] {
  return [...list].sort((a, b) => {
    const cmp = (b.updated_at || '').localeCompare(a.updated_at || '');
    return cmp !== 0 ? cmp : b.id - a.id;
  });
}

let toastSeq = 1;

export default function App() {
  const [ready, setReady] = useState(false);
  const [authed, setAuthed] = useState(false);
  const [loginNotice, setLoginNotice] = useState('');
  const [theme, setTheme] = useState<ThemeMode>(() => loadTheme());

  const [user, setUser] = useState<UserProfile | null>(null);
  const [providers, setProviders] = useState<ProviderModels[]>([]);
  const [defaultProvider, setDefaultProvider] = useState('');
  const [defaultModel, setDefaultModel] = useState('');

  const [sessions, setSessions] = useState<Session[]>([]);
  const [selectedId, setSelectedId] = useState<number | null>(null);
  const [external, setExternal] = useState<Message[]>([]);
  const [syncStatus, setSyncStatus] = useState<SyncStatus>('idle');

  const [sidebarOpen, setSidebarOpen] = useState(() => window.innerWidth >= 768);
  const [settingsOpen, setSettingsOpen] = useState(false);
  const [localMode, setLocalMode] = useState(false);
  const [toasts, setToasts] = useState<ToastItem[]>([]);

  const selectedRef = useRef<number | null>(null);
  const pollerRef = useRef<SyncPoller | null>(null);
  const redeemedTicketsRef = useRef(new Set<string>());

  const pushToast = useCallback((type: ToastType, text: string) => {
    const id = toastSeq++;
    setToasts((prev) => [...prev.slice(-3), { id, type, text }]);
    window.setTimeout(() => {
      setToasts((prev) => prev.filter((item) => item.id !== id));
    }, 3500);
  }, []);

  const clearWorkspaceState = useCallback(() => {
    pollerRef.current?.stop();
    pollerRef.current = null;
    setAuthed(false);
    setUser(null);
    setSessions([]);
    setSelectedId(null);
    setExternal([]);
    setSettingsOpen(false);
    setSyncStatus('idle');
  }, []);

  const loadAiMetadata = useCallback(async () => {
    const [modelsRes, settingsRes] = await Promise.allSettled([
      api<ProviderModels[]>('/api/ai/models'),
      api<AiSettings>('/api/settings/ai'),
    ]);
    if (modelsRes.status === 'fulfilled' && Array.isArray(modelsRes.value)) {
      setProviders(modelsRes.value);
    }
    if (settingsRes.status === 'fulfilled' && settingsRes.value) {
      setDefaultProvider(settingsRes.value.default_provider || '');
      setDefaultModel(settingsRes.value.default_model || '');
    }
  }, []);

  const exchangeTicket = useCallback(
    async (ticket: string) => {
      const clean = ticket.trim();
      if (!clean || redeemedTicketsRef.current.has(clean)) return;
      redeemedTicketsRef.current.add(clean);
      try {
        await getDesktopInfo();
        const deviceId = await getDeviceId();
        const result = await api<TokenResponse>('/api/auth/device-ticket/exchange', {
          method: 'POST',
          body: JSON.stringify({
            ticket: clean,
            device_id: deviceId,
            device_name: platformName(),
            platform: isTauri() ? 'desktop' : 'web',
          }),
        });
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
    [pushToast],
  );

  // Startup: theme, desktop info, persisted auth, unauthorized hook, deep-link listener.
  useEffect(() => {
    applyTheme(theme);
    let alive = true;

    const offUnauthorized = onUnauthorized((reason) => {
      clearWorkspaceState();
      setLoginNotice(reason);
    });

    void (async () => {
      await getDesktopInfo();
      const tokens = await initClient();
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
      void listen<string>('auth-ticket', (event) => {
        void exchangeTicket(event.payload).catch(() => undefined);
      }).then((fn) => {
        unlisten = fn;
      });
    }

    return () => {
      alive = false;
      offUnauthorized();
      unlisten?.();
    };
  }, [clearWorkspaceState, exchangeTicket]);

  useEffect(() => {
    selectedRef.current = selectedId;
    pollerRef.current?.setActiveSession(selectedId);
  }, [selectedId]);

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
        if (cur !== null && list.length > 0 && !list.some((s) => s.id === cur)) {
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
  }, [authed, loadAiMetadata, pushToast]);

  // Global keyboard shortcuts: Ctrl/Cmd+N (new chat), Ctrl/Cmd+B (toggle sidebar).
  useEffect(() => {
    if (!authed) return;
    function onKeyDown(e: KeyboardEvent) {
      if ((e.ctrlKey || e.metaKey) && !e.shiftKey && !e.altKey) {
        const key = e.key.toLowerCase();
        if (key === 'n') {
          e.preventDefault();
          setExternal([]);
          setSelectedId(null);
        } else if (key === 'b') {
          e.preventDefault();
          setSidebarOpen((v) => !v);
        }
      }
    }
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, [authed]);

  async function handleLogoutCurrent() {
    const devSessionId = currentTokens()?.deviceSessionId;
    if (devSessionId) {
      await api(`/api/auth/devices/${devSessionId}`, { method: 'DELETE' }).catch(() => undefined);
    }
    await setTokens(null);
    clearWorkspaceState();
    setLoginNotice('');
    pushToast('info', 'Signed out of the current device');
  }

  async function handleLogoutAll() {
    await api('/api/auth/logout', { method: 'POST' }).catch(() => undefined);
    await setTokens(null);
    clearWorkspaceState();
    setLoginNotice('');
    pushToast('info', 'Signed out of all devices');
  }

  if (!ready) {
    return (
      <div className="splash">
        <div className="spinner" aria-hidden="true" />
        <span>Starting pico-agent...</span>
      </div>
    );
  }

  if (localMode && isTauri()) {
    return (
      <>
        <CodingWorkbench
          onBackToCloud={() => setLocalMode(false)}
          onToast={pushToast}
        />
        <ToastStack
          items={toasts}
          onDismiss={(id) => setToasts((prev) => prev.filter((t) => t.id !== id))}
        />
      </>
    );
  }

  if (!authed) {
    return (
      <>
        {isTauri() && (
          <div className="local-entry-banner">
            <span>The desktop app can open the local coding workspace directly (no cloud login required)</span>
            <button
              type="button"
              className="btn-primary btn-sm"
              onClick={() => setLocalMode(true)}
            >
               Open local workspace
            </button>
          </div>
        )}
        <Login
          notice={loginNotice}
          onLogin={() => {
            setLoginNotice('');
            setAuthed(true);
          }}
          onExchangeTicket={exchangeTicket}
        />
        <ToastStack
          items={toasts}
          onDismiss={(id) => setToasts((prev) => prev.filter((t) => t.id !== id))}
        />
      </>
    );
  }

  const selectedSession = sessions.find((s) => s.id === selectedId) ?? null;

  return (
    <div className={`workspace ${sidebarOpen ? 'sidebar-open' : 'sidebar-closed'}`}>
      {sidebarOpen && (
        <div
          className="sidebar-backdrop"
          aria-hidden="true"
          onClick={() => setSidebarOpen(false)}
        />
      )}

      <SessionList
        sessions={sessions}
        selectedId={selectedId}
        user={user}
        syncStatus={syncStatus}
        onSelect={(id) => {
          setExternal([]);
          setSelectedId(id);
          if (window.innerWidth < 768) setSidebarOpen(false);
        }}
        onNewChat={() => {
          setExternal([]);
          setSelectedId(null);
          if (window.innerWidth < 768) setSidebarOpen(false);
        }}
        onRenamed={(id, title) => {
          setSessions((prev) => prev.map((s) => (s.id === id ? { ...s, title } : s)));
        }}
        onDeleted={(id) => {
          setSessions((prev) => prev.filter((s) => s.id !== id));
          if (selectedId === id) {
            setExternal([]);
            setSelectedId(null);
          }
        }}
        onManualSync={() => {
          void pollerRef.current?.triggerNow(true);
        }}
        onOpenSettings={() => setSettingsOpen(true)}
        onCloseSidebar={() => setSidebarOpen(false)}
        onToast={pushToast}
      />

      {isTauri() && (
        <button
          type="button"
          className="floating-wb-switch btn-secondary btn-sm"
          onClick={() => setLocalMode(true)}
        >
           Local workspace
        </button>
      )}

      <Chat
        session={selectedSession}
        externalMessages={external}
        providers={providers}
        defaultProvider={defaultProvider}
        defaultModel={defaultModel}
        onSessionCreated={(s) => {
          setSessions((prev) => sortSessions([s, ...prev.filter((item) => item.id !== s.id)]));
          setExternal([]);
          setSelectedId(s.id);
        }}
        onSessionUpdated={() => {
          void pollerRef.current?.triggerNow(true);
        }}
        onMessagesHydrated={(sid, lastId) => {
          pollerRef.current?.noteMessageId(sid, lastId);
        }}
        onToggleSidebar={() => setSidebarOpen((v) => !v)}
        onToast={pushToast}
      />

      {settingsOpen && (
        <SettingsModal
          user={user}
          theme={theme}
          onThemeChange={setTheme}
          onClose={() => setSettingsOpen(false)}
          onLogoutCurrent={handleLogoutCurrent}
          onLogoutAll={handleLogoutAll}
          onAiSettingsSaved={loadAiMetadata}
          onToast={pushToast}
        />
      )}

      <ToastStack
        items={toasts}
        onDismiss={(id) => setToasts((prev) => prev.filter((t) => t.id !== id))}
      />
    </div>
  );
}
