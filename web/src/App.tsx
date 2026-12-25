import { useCallback, useRef, useState } from 'react';
import {
  api,
  currentTokens,
  setTokens,
} from './api/client';
import type {
  AiSettings,
  Message,
  ProviderModels,
  Session,
  SyncStatus,
  UserProfile,
} from './api/types';
import {
  sortSessions,
  useAppBootstrap,
  useAppShortcuts,
  useAppSync,
} from './AppHooks';
import { Login } from './auth/Login';
import { Chat } from './chat/Chat';
import { SessionList } from './chat/SessionList';
import { CodingWorkbench } from './coding/CodingWorkbench';
import { SettingsModal } from './components/SettingsModal';
import { ToastStack, type ToastItem, type ToastType } from './components/Toast';
import {
  isTauri,
  loadTheme,
  type ThemeMode,
} from './platform';
import type { SyncPoller } from './sync/poller';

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

  const { exchangeTicket } = useAppBootstrap({
    theme,
    clearWorkspaceState,
    setAuthed,
    setReady,
    setLoginNotice,
    pushToast,
  });

  useAppSync({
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
  });

  const handleShortcutNewChat = useCallback(() => {
    setExternal([]);
    setSelectedId(null);
  }, []);

  const handleShortcutToggleSidebar = useCallback(() => {
    setSidebarOpen((v) => !v);
  }, []);

  useAppShortcuts({
    authed,
    onNewChat: handleShortcutNewChat,
    onToggleSidebar: handleShortcutToggleSidebar,
  });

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
        onExternalConsumed={() => setExternal([])}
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
          onServerOriginChanged={async () => {
            await setTokens(null);
            clearWorkspaceState();
            setLoginNotice('Server URL changed; please log in again');
          }}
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
