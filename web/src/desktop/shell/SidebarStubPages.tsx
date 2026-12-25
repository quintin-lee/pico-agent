import { api, setTokens } from '../../api/client';
import { LOCAL_CONNECTION_ID, REMOTE_CONNECTION_ID } from '../model/normalize';
import { useDesktopStore } from '../store/DesktopStoreProvider';

interface Props {
  onOpenLogin: () => void;
  onOpenSettings: () => void;
  onOpenLegacy: () => void;
}

export function SidebarStubPages({ onOpenLogin, onOpenSettings, onOpenLegacy }: Props) {
  const { state, dispatch, startHost, refreshRemote } = useDesktopStore();
  const localConn = state.connections[LOCAL_CONNECTION_ID];
  const remoteConn = state.connections[REMOTE_CONNECTION_ID];

  if (state.activeView === 'connections') {
    return (
      <main className="ds-main ds-stub-page">
        <h2>Connections</h2>
        <div className="ds-conn-card">
          <div>
            <strong>Local Thread Host</strong>
            <div className="ds-muted">Status: {localConn?.status}</div>
            {state.hostError && <div className="ds-error-text">{state.hostError}</div>}
          </div>
          <button type="button" className="ds-btn ds-btn-primary" onClick={() => void startHost()}>
            Restart Host
          </button>
        </div>
        <div className="ds-conn-card">
          <div>
            <strong>Remote Server (serve)</strong>
            <div className="ds-muted">
              Status: {remoteConn?.status} {remoteConn?.endpoint ? `· ${remoteConn.endpoint}` : ''}
            </div>
          </div>
          <div className="ds-card-actions">
            {remoteConn?.status === 'auth-required' ? (
              <button type="button" className="ds-btn ds-btn-primary" onClick={onOpenLogin}>Sign In</button>
            ) : (
              <>
                <button type="button" className="ds-btn" onClick={refreshRemote}>Reconnect</button>
                <button
                  type="button"
                  className="ds-btn ds-btn-danger"
                  onClick={() => {
                    void api('/api/auth/logout', { method: 'POST' }).catch(() => undefined);
                    void setTokens(null).then(() => {
                      dispatch({ type: 'remoteEntries/reset' });
                      dispatch({ type: 'conn/status', connectionId: REMOTE_CONNECTION_ID, status: 'auth-required' });
                    });
                  }}
                >
                  Sign Out
                </button>
              </>
            )}
          </div>
        </div>
      </main>
    );
  }

  if (state.activeView === 'settings') {
    return (
      <main className="ds-main ds-stub-page">
        <h2>Settings</h2>
        <p className="ds-muted">Basic settings and theme options are available in the settings dialog.</p>
        <button type="button" className="ds-btn ds-btn-primary" onClick={onOpenSettings}>
          Open Settings Modal
        </button>
      </main>
    );
  }

  return (
    <main className="ds-main ds-stub-page">
      <h2>{state.activeView === 'skills' ? 'Skills' : 'Automations'}</h2>
      <p className="ds-muted">
        Full {state.activeView} management arrives in a follow-up phase. You can access existing tools from Legacy Workspace.
      </p>
      <button type="button" className="ds-btn" onClick={onOpenLegacy}>
        Open Legacy Workspace
      </button>
    </main>
  );
}
