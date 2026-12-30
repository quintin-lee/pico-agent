import { useCallback, useEffect, useMemo, useState } from 'react';
import { MemoriesPanel } from '../ext/MemoriesPanel';
import { LOCAL_CONNECTION_ID } from '../model/normalize';
import { CheckpointsPanel } from '../repo/CheckpointsPanel';
import { DiffReviewPanel } from '../repo/DiffReviewPanel';
import { FilesPanel } from '../repo/FilesPanel';
import { PrReviewPanel } from '../repo/PrReviewPanel';
import { WorktreesPanel } from '../repo/WorktreesPanel';
import type { RightPanelTab } from '../store/desktopState';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { selectActiveThread } from '../store/selectors';

interface Props {
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

const LOCAL_TABS: Array<{ id: RightPanelTab; label: string }> = [
  { id: 'diff', label: 'Diff' },
  { id: 'files', label: 'Files' },
  { id: 'worktrees', label: 'WT' },
  { id: 'checkpoints', label: 'Undo' },
  { id: 'prs', label: 'PRs' },
  { id: 'memories', label: 'Mem' },
  { id: 'info', label: 'Info' },
];

export function ContextPanel({ onToast }: Props) {
  const { state, dispatch } = useDesktopStore();
  const thread = selectActiveThread(state);
  const activeThreadId = thread?.ref.threadId;
  const activeProjectId = thread?.projectId;
  const [focusDiffPath, setFocusDiffPath] = useState<string | null>(null);
  const fileTarget = useMemo(
    () => ({ threadId: activeThreadId, projectId: activeProjectId }),
    [activeThreadId, activeProjectId],
  );
  useEffect(() => {
    setFocusDiffPath(null);
  }, [activeThreadId, activeProjectId]);
  const handleViewDiff = useCallback(
    (path: string) => {
      setFocusDiffPath(path);
      dispatch({ type: 'ui/prefs', patch: { rightPanelTab: 'diff' } });
    },
    [dispatch],
  );
  const handleFocusHandled = useCallback(() => {
    setFocusDiffPath(null);
  }, []);

  if (!state.prefs.rightPanelOpen) return null;

  const project = thread ? state.projects[thread.projectId] : undefined;
  const isLocal = thread?.ref.connectionId === LOCAL_CONNECTION_ID;
  const cwd = thread?.cwd || project?.path || '';
  const isWorktree = Boolean(thread?.worktreePath || (project?.path && cwd && cwd !== project.path));
  const activeTab: RightPanelTab = isLocal ? state.prefs.rightPanelTab : 'info';

  return (
    <aside
      className="ds-right-panel"
      style={{ width: `${state.prefs.rightPanelWidth}px` }}
      aria-label="Context panel"
    >
      <div className="ds-right-head">
        {isLocal ? (
          <div className="ds-right-tabs">
            {LOCAL_TABS.map((t) => (
              <button
                key={t.id}
                type="button"
                className={`ds-right-tab ${activeTab === t.id ? 'is-active' : ''}`}
                onClick={() => dispatch({ type: 'ui/prefs', patch: { rightPanelTab: t.id } })}
              >
                {t.label}
              </button>
            ))}
          </div>
        ) : (
          <span>Context</span>
        )}
        <button
          type="button"
          className="ds-icon-btn"
          onClick={() => dispatch({ type: 'ui/prefs', patch: { rightPanelOpen: false } })}
        >
          &times;
        </button>
      </div>

      <div className="ds-right-body">
        {!thread && (
          <p className="ds-muted">Select a local thread to review diffs, manage worktrees, rewind checkpoints, or review PRs.</p>
        )}

        {thread && isLocal && activeTab === 'diff' && (
          <DiffReviewPanel
            threadId={thread.ref.threadId}
            projectId={thread.projectId}
            cwd={cwd}
            isWorktree={isWorktree}
            focusPath={focusDiffPath}
            onFocusPathHandled={handleFocusHandled}
            onToast={onToast}
          />
        )}
        {thread && isLocal && activeTab === 'files' && (
          <FilesPanel
            target={fileTarget}
            cwd={cwd}
            threadId={thread.ref.threadId}
            onToast={onToast}
            onViewDiff={handleViewDiff}
          />
        )}
        {thread && isLocal && activeTab === 'worktrees' && (
          <WorktreesPanel
            threadId={thread.ref.threadId}
            projectId={thread.projectId}
            cwd={cwd}
            isWorktree={isWorktree}
            onToast={onToast}
          />
        )}
        {thread && isLocal && activeTab === 'checkpoints' && (
          <CheckpointsPanel threadId={thread.ref.threadId} onToast={onToast} />
        )}
        {thread && isLocal && activeTab === 'prs' && (
          <PrReviewPanel
            projectId={thread.projectId}
            threadId={thread.ref.threadId}
            onToast={onToast}
          />
        )}
        {thread && isLocal && activeTab === 'memories' && (
          <MemoriesPanel
            projectId={thread.projectId}
            threadId={thread.ref.threadId}
            onToast={onToast}
          />
        )}

        {thread && activeTab === 'info' && (
          <dl className="ds-kv-list">
            <dt>Connection</dt><dd>{thread.ref.connectionId}</dd>
            <dt>Thread ID</dt><dd className="ds-mono">{thread.ref.threadId}</dd>
            <dt>Project</dt><dd>{project?.name ?? '-'}</dd>
            {cwd && (<><dt>CWD</dt><dd className="ds-mono">{cwd}</dd></>)}
            {thread.worktreePath && (<><dt>Worktree</dt><dd className="ds-mono">{thread.worktreePath}</dd></>)}
            {thread.gitBranch && (<><dt>Branch</dt><dd>{thread.gitBranch}</dd></>)}
            {thread.gitCommit && (<><dt>Commit</dt><dd className="ds-mono">{thread.gitCommit}</dd></>)}
            <dt>Runtime</dt><dd>{thread.runtime}</dd>
            {thread.model && (<><dt>Model</dt><dd>{thread.model}</dd></>)}
            {thread.sandboxMode && (<><dt>Sandbox</dt><dd>{thread.sandboxMode}</dd></>)}
            {thread.approvalPolicy && (<><dt>Approval</dt><dd>{thread.approvalPolicy}</dd></>)}
            {thread.messageCount !== undefined && (<><dt>Messages</dt><dd>{thread.messageCount}</dd></>)}
            {thread.totalTokens !== undefined && (<><dt>Tokens</dt><dd>{thread.totalTokens}</dd></>)}
          </dl>
        )}

        {state.hostWarnings.length > 0 && (
          <div className="ds-warnings-box">
            <div className="ds-card-title">Host Warnings ({state.hostWarnings.length})</div>
            <ul>
              {state.hostWarnings.map((w, i) => (
                <li key={i}>{w}</li>
              ))}
            </ul>
          </div>
        )}
      </div>
    </aside>
  );
}
