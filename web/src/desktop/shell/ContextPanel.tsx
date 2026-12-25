import { useDesktopStore } from '../store/DesktopStoreProvider';
import { selectActiveThread } from '../store/selectors';

export function ContextPanel() {
  const { state, dispatch } = useDesktopStore();
  if (!state.prefs.rightPanelOpen) return null;

  const thread = selectActiveThread(state);
  const project = thread ? state.projects[thread.projectId] : undefined;

  return (
    <aside
      className="ds-right-panel"
      style={{ width: `${state.prefs.rightPanelWidth}px` }}
      aria-label="Context panel"
    >
      <div className="ds-right-head">
        <span>Context</span>
        <button
          type="button"
          className="ds-icon-btn"
          onClick={() => dispatch({ type: 'ui/prefs', patch: { rightPanelOpen: false } })}
        >
          &times;
        </button>
      </div>
      <div className="ds-right-body">
        {thread ? (
          <dl className="ds-kv-list">
            <dt>Connection</dt><dd>{thread.ref.connectionId}</dd>
            <dt>Thread ID</dt><dd className="ds-mono">{thread.ref.threadId}</dd>
            <dt>Project</dt><dd>{project?.name ?? '-'}</dd>
            {project?.path && (<><dt>Path</dt><dd className="ds-mono">{project.path}</dd></>)}
            {thread.gitBranch && (<><dt>Branch</dt><dd>{thread.gitBranch}</dd></>)}
            {thread.gitCommit && (<><dt>Commit</dt><dd className="ds-mono">{thread.gitCommit}</dd></>)}
            <dt>Runtime</dt><dd>{thread.runtime}</dd>
            {thread.model && (<><dt>Model</dt><dd>{thread.model}</dd></>)}
            {thread.sandboxMode && (<><dt>Sandbox</dt><dd>{thread.sandboxMode}</dd></>)}
            {thread.approvalPolicy && (<><dt>Approval</dt><dd>{thread.approvalPolicy}</dd></>)}
            {thread.messageCount !== undefined && (<><dt>Messages</dt><dd>{thread.messageCount}</dd></>)}
            {thread.totalTokens !== undefined && (<><dt>Tokens</dt><dd>{thread.totalTokens}</dd></>)}
          </dl>
        ) : (
          <p className="ds-muted">Select a thread to view details. Diff, Files, and Terminal panels arrive in Phase 2+.</p>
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
