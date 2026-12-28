import { useState } from 'react';
import { threadKey } from '../model/normalize';
import type { Thread, Project } from '../model/types';

interface Props {
  project: Project;
  threads: Thread[];
  selectedThreadKey: string | null;
  activeView: string;
  showArchived: boolean;
  localReady: boolean;
  remoteAuthRequired: boolean;
  onOpenLogin: () => void;
  onSelectThread: (thread: Thread) => void;
  onCreateThread: (projectId: string, opts?: { createWorktree?: boolean }) => Promise<void>;
  onRemoveProject: (projectId: string) => void;
  onDeleteThread: (connId: string, threadId: string) => void;
  onRenameProject: (projectId: string, name: string) => void;
  onError: (message: string) => void;
}

/**
 * One collapsible project group in the sidebar: header actions (new thread /
 * worktree / unregister / rename) plus the thread rows.
 */
export function SidebarProjectGroup({
  project,
  threads,
  selectedThreadKey,
  activeView,
  localReady,
  remoteAuthRequired,
  onOpenLogin,
  onSelectThread,
  onCreateThread,
  onRemoveProject,
  onDeleteThread,
  onRenameProject,
  onError,
}: Props) {
  const [renaming, setRenaming] = useState(false);
  const [draft, setDraft] = useState(project.name);

  return (
    <section className="ds-proj-group">
      <div className="ds-proj-head">
        {renaming ? (
          <input
            className="ds-title-input"
            value={draft}
            autoFocus
            onChange={(e) => setDraft(e.target.value)}
            onBlur={() => setRenaming(false)}
            onKeyDown={(e) => {
              if (e.key === 'Escape') setRenaming(false);
              if (e.key === 'Enter' && draft.trim()) {
                onRenameProject(project.id, draft.trim());
                setRenaming(false);
              }
            }}
          />
        ) : (
          <span
            className="ds-proj-name"
            title={project.path || 'Remote serve sessions'}
            onDoubleClick={() => {
              if (project.kind === 'local') {
                setDraft(project.name);
                setRenaming(true);
              }
            }}
          >
            {project.name}
          </span>
        )}
        <div className="ds-proj-head-btns">
          {project.kind === 'remote-serve' && remoteAuthRequired && (
            <button type="button" className="ds-mini-btn" onClick={onOpenLogin}>Sign in</button>
          )}
          <button
            type="button"
            className="ds-mini-btn"
            title="New thread"
            disabled={project.kind === 'local' ? !localReady : remoteAuthRequired}
            onClick={() => void onCreateThread(project.id)}
          >
            +
          </button>
          {project.kind === 'local' && (
            <button
              type="button"
              className="ds-mini-btn"
              title="New thread in new worktree"
              disabled={!localReady}
              onClick={() =>
                void onCreateThread(project.id, { createWorktree: true }).catch((err) =>
                  onError(err instanceof Error ? err.message : 'Worktree thread failed'),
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
              onClick={() => onRemoveProject(project.id)}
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
          const selected = selectedThreadKey === k && activeView === 'threads';
          return (
            <div
              key={k}
              className={`ds-thread-row ${selected ? 'is-active' : ''}`}
              onClick={() => onSelectThread(t)}
              role="button"
              tabIndex={0}
              onKeyDown={(e) => { if (e.key === 'Enter') onSelectThread(t); }}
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
                  onDeleteThread(t.ref.connectionId, t.ref.threadId);
                }}
              >
                &times;
              </button>
            </div>
          );
        })
      )}
    </section>
  );
}