import { useCallback, useEffect, useRef, useState } from 'react';
import { applyTheme, loadTheme, type ThemeMode } from '../../platform';
import { Login } from '../../auth/Login';
import { CodingWorkbench } from '../../coding/CodingWorkbench';
import { SettingsModal } from '../../components/SettingsModal';
import { ToastStack, type ToastItem, type ToastType } from '../../components/Toast';
import { AutomationsView } from '../ext/AutomationsView';
import { SettingsCenterView } from '../ext/SettingsCenterView';
import { SkillsPluginsView } from '../ext/SkillsPluginsView';
import { DesktopStoreProvider, useDesktopStore } from '../store/DesktopStoreProvider';
import { ThreadWorkspace } from '../thread/ThreadWorkspace';
import { ContextPanel } from './ContextPanel';
import { DesktopSidebar } from './DesktopSidebar';
import { SidebarStubPages } from './SidebarStubPages';

let toastSeq = 1;

function DesktopShellInner() {
  const { state, dispatch, localSource, startHost, refreshLocal, refreshRemote, createThreadInProject } = useDesktopStore();
  const [theme, setTheme] = useState<ThemeMode>(() => loadTheme());
  const [legacyOpen, setLegacyOpen] = useState(false);
  const [loginOpen, setLoginOpen] = useState(false);
  const [settingsOpen, setSettingsOpen] = useState(false);
  const [toasts, setToasts] = useState<ToastItem[]>([]);
  const searchInputRef = useRef<HTMLInputElement | null>(null);

  const pushToast = useCallback((type: ToastType, text: string) => {
    const id = toastSeq++;
    setToasts((prev) => [...prev.slice(-3), { id, type, text }]);
    window.setTimeout(() => setToasts((prev) => prev.filter((x) => x.id !== id)), 3500);
  }, []);

  useEffect(() => { applyTheme(theme); }, [theme]);

  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      const mod = e.ctrlKey || e.metaKey;
      if (mod && e.key.toLowerCase() === 'b') {
        e.preventDefault();
        dispatch({ type: 'ui/prefs', patch: { sidebarCollapsed: !state.prefs.sidebarCollapsed } });
      } else if (mod && e.key.toLowerCase() === 'k') {
        e.preventDefault();
        searchInputRef.current?.focus();
      } else if (mod && e.key.toLowerCase() === 'n') {
        if (state.selectedProjectId) {
          e.preventDefault();
          void createThreadInProject(state.selectedProjectId);
        }
      } else if (mod && e.key === '`') {
        e.preventDefault();
        dispatch({ type: 'ui/prefs', patch: { terminalOpen: !state.prefs.terminalOpen } });
      } else if (e.key === 'Escape') {
        setLoginOpen(false);
        setSettingsOpen(false);
      }
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [createThreadInProject, dispatch, state.prefs.sidebarCollapsed, state.prefs.terminalOpen, state.selectedProjectId]);

  const handleOpenLegacy = useCallback(async () => {
    const anyRunning = Object.values(state.threads).some(
      (t) =>
        t.runtime === 'running' ||
        t.runtime === 'waiting-approval' ||
        t.runtime === 'waiting-input',
    );
    if (anyRunning) {
      pushToast('error', 'Stop running turns before opening Legacy Workspace');
      return;
    }
    try {
      await localSource.stop();
    } catch {
      // ignore if already stopped
    }
    setLegacyOpen(true);
  }, [localSource, pushToast, state.threads]);

  const handleCloseLegacy = useCallback(async () => {
    setLegacyOpen(false);
    await startHost();
    await refreshLocal().catch(() => undefined);
  }, [refreshLocal, startHost]);

  if (legacyOpen) {
    return (
      <>
        <CodingWorkbench onBackToCloud={() => void handleCloseLegacy()} onToast={pushToast} />
        <ToastStack items={toasts} onDismiss={(id) => setToasts((p) => p.filter((t) => t.id !== id))} />
      </>
    );
  }

  return (
    <div className="desktop-shell">
      <DesktopSidebar
        searchInputRef={searchInputRef}
        onOpenLegacy={() => void handleOpenLegacy()}
        onOpenLogin={() => setLoginOpen(true)}
        onToast={pushToast}
      />
      {state.activeView === 'threads' ? (
        <ThreadWorkspace onOpenLogin={() => setLoginOpen(true)} onToast={pushToast} />
      ) : state.activeView === 'skills' ? (
        <SkillsPluginsView onToast={pushToast} />
      ) : state.activeView === 'automations' ? (
        <AutomationsView onToast={pushToast} />
      ) : state.activeView === 'settings' ? (
        <SettingsCenterView
          theme={theme}
          onThemeChange={setTheme}
          onOpenCloudSettings={() => setSettingsOpen(true)}
          onToast={pushToast}
        />
      ) : (
        <SidebarStubPages
          onOpenLogin={() => setLoginOpen(true)}
          onOpenSettings={() => setSettingsOpen(true)}
          onOpenLegacy={() => void handleOpenLegacy()}
        />
      )}
      <ContextPanel onToast={pushToast} />

      {loginOpen && (
        <div className="ds-modal-backdrop" onClick={() => setLoginOpen(false)}>
          <div className="ds-modal" onClick={(e) => e.stopPropagation()}>
            <Login
              notice=""
              onLogin={() => {
                setLoginOpen(false);
                refreshRemote();
              }}
              onExchangeTicket={async () => {
                setLoginOpen(false);
                refreshRemote();
              }}
            />
          </div>
        </div>
      )}

      {settingsOpen && (
        <SettingsModal
          user={null}
          theme={theme}
          onThemeChange={setTheme}
          onServerOriginChanged={async () => {
            refreshRemote();
          }}
          onAiSettingsSaved={async () => undefined}
          onClose={() => setSettingsOpen(false)}
          onLogoutCurrent={async () => {
            setSettingsOpen(false);
          }}
          onLogoutAll={async () => {
            setSettingsOpen(false);
          }}
          onToast={pushToast}
        />
      )}

      <ToastStack items={toasts} onDismiss={(id) => setToasts((p) => p.filter((t) => t.id !== id))} />
    </div>
  );
}

export function DesktopApp() {
  return (
    <DesktopStoreProvider>
      <DesktopShellInner />
    </DesktopStoreProvider>
  );
}
