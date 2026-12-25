import { useState } from 'react';
import type { Connection, Project, Thread } from '../model/types';

interface Props {
  thread: Thread;
  project?: Project;
  connection?: Connection;
  rightPanelOpen: boolean;
  onRename: (name: string) => void;
  onTogglePin: () => void;
  onFork: () => void;
  onToggleArchive: () => void;
  onToggleRightPanel: () => void;
}

export function ThreadHeader({
  thread,
  project,
  connection,
  rightPanelOpen,
  onRename,
  onTogglePin,
  onFork,
  onToggleArchive,
  onToggleRightPanel,
}: Props) {
  const [editing, setEditing] = useState(false);
  const [draft, setDraft] = useState(thread.title);
  const canFork = Boolean(connection?.capabilities.fork);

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
        <span className={`ds-runtime-pill ds-rt-${thread.runtime}`}>{thread.runtime}</span>
      </div>
      <div className="ds-thread-header-actions">
        {thread.model && <span className="ds-meta-chip">{thread.model}</span>}
        {thread.sandboxMode && <span className="ds-meta-chip">{thread.sandboxMode}</span>}
        {thread.approvalPolicy && <span className="ds-meta-chip">{thread.approvalPolicy}</span>}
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
          {rightPanelOpen ? 'Hide info' : 'Info'}
        </button>
      </div>
    </header>
  );
}
