import { useState } from 'react';
import type { Connection, Project, Thread } from '../model/types';
import { EditorMenuButton } from '../repo/EditorMenuButton';

interface Props {
  thread: Thread;
  project?: Project;
  connection?: Connection;
  isLocal: boolean;
  cwd: string;
  rightPanelOpen: boolean;
  terminalOpen: boolean;
  onRename: (name: string) => void;
  onTogglePin: () => void;
  onFork: () => void;
  onToggleArchive: () => void;
  onToggleRightPanel: () => void;
  onOpenDiff: () => void;
  onToggleTerminal: () => void;
  onUndo: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function ThreadHeader({
  thread,
  project,
  connection,
  isLocal,
  cwd,
  rightPanelOpen,
  terminalOpen,
  onRename,
  onTogglePin,
  onFork,
  onToggleArchive,
  onToggleRightPanel,
  onOpenDiff,
  onToggleTerminal,
  onUndo,
  onToast,
}: Props) {
  const [editing, setEditing] = useState(false);
  const [draft, setDraft] = useState(thread.title);
  const canFork = Boolean(connection?.capabilities.fork);
  const wtBase = thread.worktreePath ? thread.worktreePath.split('/').pop() : '';

  const commit = () => {
    const trimmed = draft.trim();
    setEditing(false);
    if (trimmed && trimmed !== thread.title) onRename(trimmed);
  };

  return (
    <header className="ds-thread-header">
      <div className="ds-thread-header-left">
        <span className="ds-project-crumb">{project?.name ?? 'Workspace'}</span>
        <span className="ds-crumb-sep">/</span>
        {editing ? (
          <input
            className="ds-title-input"
            value={draft}
            autoFocus
            onChange={(e) => setDraft(e.target.value)}
            onBlur={commit}
            onKeyDown={(e) => {
              if (e.key === 'Enter') commit();
              if (e.key === 'Escape') setEditing(false);
            }}
          />
        ) : (
          <button
            type="button"
            className="ds-title-btn"
            onClick={() => {
              setDraft(thread.title);
              setEditing(true);
            }}
            title="Click to rename thread"
          >
            {thread.title}
          </button>
        )}
        {wtBase && (
          <span className="ds-meta-chip ds-chip-accent" title={thread.worktreePath}>
            wt:{wtBase}
          </span>
        )}
        <span className={`ds-runtime-pill ds-rt-${thread.runtime}`}>{thread.runtime}</span>
      </div>
      <div className="ds-thread-header-actions">
        {isLocal && cwd && <EditorMenuButton targetPath={cwd} compact onToast={onToast} />}
        {isLocal && (
          <>
            <button type="button" className="ds-icon-btn" onClick={onUndo} title="Undo last file-editing turn">
              Undo
            </button>
            <button
              type="button"
              className={`ds-icon-btn ${terminalOpen ? 'is-active' : ''}`}
              onClick={onToggleTerminal}
              title="Toggle terminal (Ctrl+`)"
            >
              Term
            </button>
            <button type="button" className="ds-icon-btn" onClick={onOpenDiff} title="Open Diff panel">
              Diff
            </button>
          </>
        )}
        <button type="button" className="ds-icon-btn" onClick={onTogglePin} title={thread.pinned ? 'Unpin' : 'Pin'}>
          {thread.pinned ? 'Unpin' : 'Pin'}
        </button>
        <button
          type="button"
          className="ds-icon-btn"
          onClick={onFork}
          disabled={!canFork}
          title={canFork ? 'Fork thread' : 'Fork not supported on this connection'}
        >
          Fork
        </button>
        <button type="button" className="ds-icon-btn" onClick={onToggleArchive}>
          {thread.archived ? 'Unarchive' : 'Archive'}
        </button>
        <button type="button" className="ds-icon-btn" onClick={onToggleRightPanel}>
          {rightPanelOpen ? 'Hide' : 'Panel'}
        </button>
      </div>
    </header>
  );
}
