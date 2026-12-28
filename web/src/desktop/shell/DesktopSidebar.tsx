import { type RefObject } from 'react';
import { invoke } from '@tauri-apps/api/core';
import { LOCAL_CONNECTION_ID, REMOTE_CONNECTION_ID, threadKey } from '../model/normalize';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { selectFilteredProjectGroups } from '../store/selectors';
import { SIDEBAR_NAV } from './sidebarNav';
import { SidebarProjectGroup } from './SidebarProjectGroup';
import { SidebarResizer } from './SidebarResizer';

interface Props {
  searchInputRef: RefObject<HTMLInputElement | null>;
  onOpenLogin: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function DesktopSidebar({ searchInputRef, onOpenLogin, onToast }: Props) {
  const {
    state, dispatch, localSource, remoteSource,
    selectThread, createThreadInProject, refreshLocal,
  } = useDesktopStore();

  const groups = selectFilteredProjectGroups(state);
  const localConn = state.connections[LOCAL_CONNECTION_ID];
  const remoteConn = state.connections[REMOTE_CONNECTION_ID];

  const handleAddProject = async () => {
    try {
      const picked = await invoke<string | null>('pick_workspace_dir');
      if (!picked) return;
      const proj = await localSource.addProject(picked);
      dispatch({ type: 'projects/upsert', project: proj });
      onToast('success', `Added project ${proj.name}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to add project');
    }
  };

  const handleRemoveProject = async (projectId: string) => {
    try {
      await localSource.removeProject(projectId);
      dispatch({ type: 'projects/remove', projectId });
      onToast('info', 'Project unregistered (sessions preserved)');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Cannot remove project');
    }
  };

  const handleDeleteThread = async (connId: string, tid: string) => {
    const key = threadKey({ connectionId: connId, threadId: tid });
    try {
      if (connId === LOCAL_CONNECTION_ID) await localSource.deleteThread(tid);
      else await remoteSource.deleteThread(tid);
      dispatch({ type: 'threads/remove', key });
      if (connId === LOCAL_CONNECTION_ID) await refreshLocal();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Delete failed');
    }
  };

  if (state.prefs.sidebarCollapsed) {
    return (
      <aside className="ds-sidebar ds-sidebar-collapsed">
        <button
          type="button"
          className="ds-icon-btn"
          title="Expand sidebar (Ctrl+B)"
          onClick={() => dispatch({ type: 'ui/prefs', patch: { sidebarCollapsed: false } })}
        >
          &raquo;
        </button>
      </aside>
    );
  }

  return (
    <aside
      className="ds-sidebar"
      style={{ width: `${state.prefs.sidebarWidth}px` }}
      aria-label="Workspace sidebar"
    >
      <SidebarResizer width={state.prefs.sidebarWidth} dispatch={dispatch} />
      <div className="ds-sidebar-top">
        <div className="ds-brand-row">
          <span className="ds-brand">pico-agent</span>
          <button
            type="button"
            className="ds-icon-btn"
            title="Collapse sidebar (Ctrl+B)"
            onClick={() => dispatch({ type: 'ui/prefs', patch: { sidebarCollapsed: true } })}
          >
            &laquo;
          </button>
        </div>
        <div className="ds-sidebar-actions">
          <button type="button" className="ds-btn ds-btn-primary ds-flex-1" onClick={() => void handleAddProject()}>
            + Project
          </button>
          <button
            type="button"
            className="ds-btn"
            onClick={() => dispatch({ type: 'ui/showArchived', show: !state.showArchived })}
            title="Toggle archived threads"
          >
            {state.showArchived ? 'Active' : 'Archived'}
          </button>
        </div>
        <input
          ref={searchInputRef}
          className="ds-search-input"
          type="search"
          value={state.searchQuery}
          onChange={(e) => dispatch({ type: 'ui/search', query: e.target.value })}
          placeholder="Search threads... (Ctrl+K)"
        />
      </div>

      <div className="ds-sidebar-scroll">
        {groups.map(({ project, threads }) => (
          <SidebarProjectGroup
            key={project.id}
            project={project}
            threads={threads}
            selectedThreadKey={state.selectedThreadKey}
            activeView={state.activeView}
            showArchived={state.showArchived}
            localReady={localConn?.status === 'ready'}
            remoteAuthRequired={remoteConn?.status === 'auth-required'}
            onOpenLogin={onOpenLogin}
            onSelectThread={(t) => void selectThread(t)}
            onCreateThread={(id, opts) => createThreadInProject(id, opts)}
            onRemoveProject={(id) => void handleRemoveProject(id)}
            onDeleteThread={(connId, tid) => void handleDeleteThread(connId, tid)}
            onRenameProject={(id, name) => {
              void localSource.renameProject(id, name).then((p) => {
                dispatch({ type: 'projects/upsert', project: p });
              });
            }}
            onError={(msg) => onToast('error', msg)}
          />
        ))}
      </div>

      <footer className="ds-sidebar-footer">
        {SIDEBAR_NAV.map((entry) => (
          <button
            key={entry.view}
            type="button"
            className={`ds-nav-btn ${state.activeView === entry.view ? 'is-active' : ''}`}
            onClick={() => dispatch({ type: 'ui/view', view: entry.view })}
          >
            {entry.label(localConn?.status, remoteConn?.status)}
          </button>
        ))}
      </footer>
    </aside>
  );
}