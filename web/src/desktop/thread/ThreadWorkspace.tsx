import { ProactiveSuggestionsBar } from '../ext/ProactiveSuggestionsBar';
import { LOCAL_CONNECTION_ID, REMOTE_CONNECTION_ID, threadKey } from '../model/normalize';
import { repoSource } from '../repo/repoSource';
import { TerminalDock } from '../repo/TerminalDock';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { selectActiveThread } from '../store/selectors';
import { ThreadComposer } from './ThreadComposer';
import { ThreadHeader } from './ThreadHeader';
import { ThreadTimeline } from './ThreadTimeline';
import { useTurnModels } from './useTurnModels';

interface Props {
  onOpenLogin: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function ThreadWorkspace({ onOpenLogin, onToast }: Props) {
  const {
    state,
    dispatch,
    localSource,
    remoteSource,
    startHost,
    selectThread,
    sendTurnToActive,
    cancelActiveTurn,
    refreshLocal,
    bumpRepoRefresh,
    insertIntoComposer,
  } = useDesktopStore();

  const thread = selectActiveThread(state);
  const localConn = state.connections[LOCAL_CONNECTION_ID];
  const remoteConn = state.connections[REMOTE_CONNECTION_ID];

  if (!thread) {
    return (
      <main className="ds-main ds-state-center">
        {localConn?.status === 'offline' ? (
          <div className="ds-empty-card">
            <h2>Local thread host disconnected</h2>
            <p className="ds-muted">{state.hostError || 'Unable to connect to the local thread host.'}</p>
            <button type="button" className="ds-btn ds-btn-primary" onClick={() => void startHost()}>
              Restart Host
            </button>
          </div>
        ) : (
          <div className="ds-empty-card">
            <h2>Select or create a thread</h2>
            <p className="ds-muted">Add a local project or sign in to your remote server from the sidebar.</p>
          </div>
        )}
      </main>
    );
  }

  const key = threadKey(thread.ref);
  const conn = state.connections[thread.ref.connectionId];
  const proj = state.projects[thread.projectId];
  const isLocal = thread.ref.connectionId === LOCAL_CONNECTION_ID;
  const messages = state.messagesByThread[key] ?? [];
  const loading = state.loadingThreadKey === key;
  const error = state.errorsByThread[key];
  const turnModels = useTurnModels(isLocal && localConn?.status === 'ready', isLocal ? thread.ref.threadId : null);

  if (!isLocal && remoteConn?.status === 'auth-required') {
    return (
      <main className="ds-main ds-state-center">
        <div className="ds-empty-card">
          <h2>Sign in required</h2>
          <p className="ds-muted">Your remote server session needs authentication.</p>
          <button type="button" className="ds-btn ds-btn-primary" onClick={onOpenLogin}>
            Sign In
          </button>
        </div>
      </main>
    );
  }

  const handleRename = async (name: string) => {
    try {
      if (isLocal) await localSource.renameThread(thread.ref.threadId, name);
      else await remoteSource.renameThread(thread.ref.threadId, name);
      dispatch({ type: 'threads/patch', key, patch: { title: name } });
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Rename failed');
    }
  };

  const handleTogglePin = async () => {
    const pinned = !thread.pinned;
    if (isLocal) {
      await localSource.setThreadMeta(thread.ref.threadId, { pinned });
      dispatch({ type: 'threads/patch', key, patch: { pinned } });
    } else {
      dispatch({ type: 'remoteEntry/set', key, patch: { pinned } });
    }
  };

  const handleFork = async () => {
    if (!isLocal) return;
    try {
      const forked = await localSource.forkThread(thread.ref.threadId);
      dispatch({ type: 'threads/upsert', thread: forked });
      await selectThread(forked);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Fork failed');
    }
  };

  const handleToggleArchive = async () => {
    const archived = !thread.archived;
    if (isLocal) {
      try {
        await localSource.archiveThread(thread.ref.threadId, archived);
        dispatch({ type: 'threads/patch', key, patch: { archived } });
        await refreshLocal();
      } catch (err) {
        onToast('error', err instanceof Error ? err.message : 'Archive failed');
      }
    } else {
      dispatch({ type: 'remoteEntry/set', key, patch: { archived } });
    }
  };

  const handleUndo = async () => {
    if (!isLocal) return;
    try {
      const res = await repoSource.undoThread(thread.ref.threadId);
      onToast('success', res.summary || `Restored ${res.restored} file(s)`);
      await selectThread(thread);
      bumpRepoRefresh();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Undo failed');
    }
  };

  const activeCwd = thread.cwd || proj?.path || '';

  return (
    <main className="ds-main">
      <ThreadHeader
        thread={thread}
        project={proj}
        connection={conn}
        isLocal={isLocal}
        cwd={activeCwd}
        rightPanelOpen={state.prefs.rightPanelOpen}
        terminalOpen={state.prefs.terminalOpen}
        onRename={(name) => void handleRename(name)}
        onTogglePin={() => void handleTogglePin()}
        onFork={() => void handleFork()}
        onToggleArchive={() => void handleToggleArchive()}
        onToggleRightPanel={() =>
          dispatch({ type: 'ui/prefs', patch: { rightPanelOpen: !state.prefs.rightPanelOpen } })
        }
        onOpenDiff={() =>
          dispatch({ type: 'ui/prefs', patch: { rightPanelOpen: true, rightPanelTab: 'diff' } })
        }
        onToggleTerminal={() =>
          dispatch({ type: 'ui/prefs', patch: { terminalOpen: !state.prefs.terminalOpen } })
        }
        onUndo={() => void handleUndo()}
        onToast={onToast}
      />
      <ThreadTimeline
        messages={messages}
        loading={loading}
        error={error}
        pendingApproval={state.pendingApprovals[key]}
        pendingInput={state.pendingInputs[key]}
        pendingElicitation={state.pendingElicitations[key]}
        onRetry={() => void selectThread(thread)}
        onApproval={(decision, feedback) => {
          const req = state.pendingApprovals[key];
          if (!req) return;
          dispatch({ type: 'approval/set', key, req: null });
          if (isLocal) void localSource.respondApproval(thread.ref.threadId, req.request_id, decision, feedback);
          else void remoteSource.respondApproval(thread.ref.threadId, req.request_id, decision, feedback);
        }}
        onInputSubmit={(answers, cancelled) => {
          const req = state.pendingInputs[key];
          if (!req || !isLocal) return;
          dispatch({ type: 'input/set', key, req: null });
          void localSource.respondUserInput(thread.ref.threadId, req.request_id, answers, cancelled);
        }}
        onElicitationSubmit={(action, content) => {
          const req = state.pendingElicitations[key];
          if (!req || !isLocal) return;
          dispatch({ type: 'elicit/set', key, req: null });
          void localSource.respondElicitation(thread.ref.threadId, req.request_id, action, content);
        }}
      />
      {isLocal && state.prefs.showSuggestions !== false && (
        <ProactiveSuggestionsBar
          projectId={thread.projectId}
          threadId={thread.ref.threadId}
          refreshTick={state.repoRefreshTick}
          onInsertPrompt={insertIntoComposer}
          onAction={(act) => {
            if (act === 'open-diff') dispatch({ type: 'ui/prefs', patch: { rightPanelOpen: true, rightPanelTab: 'diff' } });
            else if (act === 'open-memories') dispatch({ type: 'ui/prefs', patch: { rightPanelOpen: true, rightPanelTab: 'memories' } });
            else if (act === 'open-skills') dispatch({ type: 'ui/view', view: 'skills' });
            else if (act === 'open-settings-trust') dispatch({ type: 'ui/view', view: 'settings' });
          }}
          onDismiss={() => dispatch({ type: 'ui/prefs', patch: { showSuggestions: false } })}
        />
      )}
      <ThreadComposer
        threadKey={key}
        projectId={thread.projectId}
        isLocal={isLocal}
        runtime={thread.runtime}
        capabilities={conn?.capabilities ?? localSource.capabilities}
        disabled={isLocal && localConn?.status !== 'ready'}
        personality={state.prefs.turnPersonality ?? 'pragmatic'}
        webSearch={Boolean(state.prefs.turnWebSearch)}
        showSuggestions={state.prefs.showSuggestions !== false}
        models={turnModels.models}
        model={state.prefs.turnModel ?? turnModels.defaultModel}
        provider={state.prefs.turnProvider ?? turnModels.defaultProvider}
        reasoningEffort={state.prefs.turnEffort ?? turnModels.reasoningEffort}
        insertReq={state.composerInsert}
        onInsertConsumed={() => dispatch({ type: 'composer/insert', req: null })}
        onPersonalityChange={(p) => dispatch({ type: 'ui/prefs', patch: { turnPersonality: p } })}
        onWebSearchToggle={() => dispatch({ type: 'ui/prefs', patch: { turnWebSearch: !state.prefs.turnWebSearch } })}
        onSuggestionsToggle={() => dispatch({ type: 'ui/prefs', patch: { showSuggestions: state.prefs.showSuggestions === false } })}
        onModelChange={(model, provider) => dispatch({ type: 'ui/prefs', patch: { turnModel: model, turnProvider: provider } })}
        onReasoningEffortChange={(effort) => dispatch({ type: 'ui/prefs', patch: { turnEffort: effort } })}
        onSend={(inp) =>
          void sendTurnToActive(
            inp,
            isLocal
              ? {
                  personality: state.prefs.turnPersonality,
                  webSearch: typeof state.prefs.turnWebSearch === 'boolean' ? state.prefs.turnWebSearch : undefined,
                  model: state.prefs.turnModel || undefined,
                  provider: state.prefs.turnProvider || undefined,
                  reasoningEffort:
                    state.prefs.turnEffort && state.prefs.turnEffort !== 'auto'
                      ? state.prefs.turnEffort
                      : undefined,
                }
              : undefined,
          )
        }
        onSteer={(msg) => void localSource.steerTurn(thread.ref.threadId, msg)}
        onCancel={() => void cancelActiveTurn()}
      />
      {isLocal && state.prefs.terminalOpen && activeCwd && (
        <TerminalDock
          projectId={thread.projectId}
          threadId={thread.ref.threadId}
          cwd={activeCwd}
          onClose={() => dispatch({ type: 'ui/prefs', patch: { terminalOpen: false } })}
          onToast={onToast}
        />
      )}
    </main>
  );
}
