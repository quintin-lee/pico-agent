import { useState, type RefObject } from 'react';
import { invoke } from '@tauri-apps/api/core';
import { LOCAL_CONNECTION_ID, REMOTE_CONNECTION_ID, threadKey } from '../model/normalize';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { selectFilteredProjectGroups } from '../store/selectors';

interface Props {
  searchInputRef: RefObject<HTMLInputElement | null>;
  onOpenLogin: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function DesktopSidebar({
  searchInputRef,
  onOpenLogin,
  onToast,
}: Props) {
  const {
    state,
    dispatch,
    localSource,
    remoteSource,
    selectThread,
    createThreadInProject,
    refreshLocal,
  } = useDesktopStore();
  const [renamingProjId, setRenamingProjId] = useState<string | null>(null);
  const [projDraft, setProjDraft] = useState('');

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
      <div
        className="ds-sidebar-resizer"
        role="separator"
        aria-orientation="vertical"
        aria-label="Resize sidebar"
        onMouseDown={(e) => {
          e.preventDefault();
          const startX = e.clientX;
          const startW = state.prefs.sidebarWidth;
          const onMove = (ev: MouseEvent) => {
            const next = Math.min(420, Math.max(200, startW + ev.clientX - startX));
            dispatch({ type: 'ui/prefs', patch: { sidebarWidth: next } });
          };
          const onUp = () => {
            window.removeEventListener('mousemove', onMove);
            window.removeEventListener('mouseup', onUp);
            document.body.style.cursor = '';
            document.body.style.userSelect = '';
          };
          document.body.style.cursor = 'col-resize';
          document.body.style.userSelect = 'none';
          window.addEventListener('mousemove', onMove);
          window.addEventListener('mouseup', onUp);
        }}
      />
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
          <section key={project.id} className="ds-proj-group">
            <div className="ds-proj-head">
              {renamingProjId === project.id ? (
                <input
                  className="ds-title-input"
                  value={projDraft}
                  autoFocus
                  onChange={(e) => setProjDraft(e.target.value)}
                  onBlur={() => setRenamingProjId(null)}
                  onKeyDown={(e) => {
                    if (e.key === 'Escape') setRenamingProjId(null);
                    if (e.key === 'Enter' && projDraft.trim()) {
                      void localSource.renameProject(project.id, projDraft.trim()).then((p) => {
                        dispatch({ type: 'projects/upsert', project: p });
                      });
                      setRenamingProjId(null);
                    }
                  }}
                />
              ) : (
                <span
                  className="ds-proj-name"
                  title={project.path || 'Remote serve sessions'}
                  onDoubleClick={() => {
                    if (project.kind === 'local') {
                      setProjDraft(project.name);
                      setRenamingProjId(project.id);
                    }
                  }}
                >
                  {project.name}
                </span>
              )}
              <div className="ds-proj-head-btns">
                {project.kind === 'remote-serve' && remoteConn?.status === 'auth-required' && (
                  <button type="button" className="ds-mini-btn" onClick={onOpenLogin}>Sign in</button>
                )}
                <button
                  type="button"
                  className="ds-mini-btn"
                  title="New thread"
                  disabled={project.kind === 'local' ? localConn?.status !== 'ready' : remoteConn?.status === 'auth-required'}
                  onClick={() => void createThreadInProject(project.id)}
                >
                  +
                </button>
                {project.kind === 'local' && (
                  <button
                    type="button"
                    className="ds-mini-btn"
                    title="New thread in new worktree"
                    disabled={localConn?.status !== 'ready'}
                    onClick={() =>
                      void createThreadInProject(project.id, { createWorktree: true }).catch((err) =>
                        onToast('error', err instanceof Error ? err.message : 'Worktree thread failed'),
                      )
                    }
                  >
                    wt
                  </button>
                )}
                {project.kind === 'local' && (
                  <button
                    type="button"
                    className="ds-mini-btn"
                    title="Unregister project"
                    onClick={() => void handleRemoveProject(project.id)}
                  >
                    &times;
                  </button>
                )}
              </div>
            </div>

            {threads.length === 0 ? (
              <div className="ds-empty-row">No threads</div>
            ) : (
              threads.map((t) => {
                const k = threadKey(t.ref);
                const selected = state.selectedThreadKey === k && state.activeView === 'threads';
                return (
                  <div
                    key={k}
                    className={`ds-thread-row ${selected ? 'is-active' : ''}`}
                    onClick={() => void selectThread(t)}
                    role="button"
                    tabIndex={0}
                    onKeyDown={(e) => { if (e.key === 'Enter') void selectThread(t); }}
                  >
                    <span className={`ds-rt-dot ds-rt-${t.runtime}`} aria-label={t.runtime} />
                    <div className="ds-thread-row-text">
                      <div className="ds-thread-row-title">
                        {t.pinned ? '★ ' : ''}{t.worktreePath ? '[wt] ' : ''}{t.title}
                      </div>
                      {(t.gitBranch || t.model) && (
                        <div className="ds-thread-row-sub">
                          {[t.gitBranch, t.model].filter(Boolean).join(' · ')}
                        </div>
                      )}
                    </div>
                    <button
                      type="button"
                      className="ds-mini-btn ds-row-del"
                      title="Delete thread"
                      onClick={(e) => {
                        e.stopPropagation();
                        void handleDeleteThread(t.ref.connectionId, t.ref.threadId);
                      }}
                    >
                      &times;
                    </button>
                  </div>
                );
              })
            )}
          </section>
        ))}
      </div>

      <footer className="ds-sidebar-footer">
        <button type="button" className={`ds-nav-btn ${state.activeView === 'skills' ? 'is-active' : ''}`} onClick={() => dispatch({ type: 'ui/view', view: 'skills' })}>
          Skills &amp; Plugins
        </button>
        <button type="button" className={`ds-nav-btn ${state.activeView === 'automations' ? 'is-active' : ''}`} onClick={() => dispatch({ type: 'ui/view', view: 'automations' })}>
          Automations
        </button>
        <button type="button" className={`ds-nav-btn ${state.activeView === 'automation-inbox' ? 'is-active' : ''}`} onClick={() => dispatch({ type: 'ui/view', view: 'automation-inbox' })}>
          Inbox
        </button>
        <button type="button" className={`ds-nav-btn ${state.activeView === 'board' ? 'is-active' : ''}`} onClick={() => dispatch({ type: 'ui/view', view: 'board' })}>
          Board
        </button>
        <button type="button" className={`ds-nav-btn ${state.activeView === 'remote-automations' ? 'is-active' : ''}`} onClick={() => dispatch({ type: 'ui/view', view: 'remote-automations' })}>
          Cloud runs
        </button>
        <button type="button" className={`ds-nav-btn ${state.activeView === 'connections' ? 'is-active' : ''}`} onClick={() => dispatch({ type: 'ui/view', view: 'connections' })}>
          Connections ({localConn?.status}/{remoteConn?.status})
        </button>
        <button type="button" className={`ds-nav-btn ${state.activeView === 'settings' ? 'is-active' : ''}`} onClick={() => dispatch({ type: 'ui/view', view: 'settings' })}>
          Settings
        </button>
      </footer>
    </aside>
  );
}
