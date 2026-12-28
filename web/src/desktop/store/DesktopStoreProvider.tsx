import {
  createContext,
  useCallback,
  useContext,
  useEffect,
  useMemo,
  useReducer,
  useRef,
  type ReactNode,
} from 'react';
import { getApiBaseUrl, initClient, onUnauthorized } from '../../api/client';
import { LOCAL_CONNECTION_ID, REMOTE_CONNECTION_ID, threadKey } from '../model/normalize';
import type { Thread, TurnInputPart, TurnStartOptions } from '../model/types';
import { LocalHostSource } from '../sources/localHostSource';
import { RemoteServeSource } from '../sources/remoteServeSource';
import type { HostEventPayload } from '../sources/hostBridge';
import { loadUiPrefs, saveUiPrefs } from './desktopPrefs';
import { reduceHostEvent } from './hostEventReducer';
import { useRemoteAutomationBridge, type RemoteAutomationsApi } from './remoteAutomationBridge';
import {
  createInitialDesktopState,
  desktopReducer,
  type DesktopAction,
  type DesktopState,
} from './desktopReducer';

export interface CreateThreadOpts {
  createWorktree?: boolean;
  worktreeName?: string;
  baseRef?: string;
  cwd?: string;
}

export interface DesktopContextValue {
  state: DesktopState;
  dispatch: React.Dispatch<DesktopAction>;
  localSource: LocalHostSource;
  remoteSource: RemoteServeSource;
  startHost: () => Promise<void>;
  refreshLocal: () => Promise<void>;
  refreshRemote: () => void;
  selectThread: (thread: Thread | null) => Promise<void>;
  createThreadInProject: (projectId: string, opts?: CreateThreadOpts) => Promise<void>;
  sendTurnToActive: (input: TurnInputPart[], opts?: TurnStartOptions) => Promise<void>;
  cancelActiveTurn: () => Promise<void>;
  bumpRepoRefresh: () => void;
  insertIntoComposer: (text: string) => void;
  /** Cloud automation store + mutators owned by the shared engine host. */
  remoteAutomations: RemoteAutomationsApi;
}

const DesktopContext = createContext<DesktopContextValue | null>(null);

export function DesktopStoreProvider({ children }: { children: ReactNode }) {
  const [state, dispatch] = useReducer(
    desktopReducer,
    undefined,
    () => createInitialDesktopState(getApiBaseUrl(), loadUiPrefs()),
  );
  const stateRef = useRef(state);
  stateRef.current = state;

  const localSource = useMemo(() => new LocalHostSource(), []);
  const remoteSource = useMemo(
    () =>
      new RemoteServeSource({
        onStatus: (status) =>
          dispatch({ type: 'conn/status', connectionId: REMOTE_CONNECTION_ID, status, endpoint: getApiBaseUrl() }),
        onSessionsReplaced: (threads) =>
          dispatch({ type: 'threads/replaceForConn', connectionId: REMOTE_CONNECTION_ID, threads }),
        onSessionsDelta: (delta) => {
          for (const t of delta) dispatch({ type: 'threads/upsert', thread: t });
        },
        onMessagesDelta: (tid, msgs) =>
          dispatch({ type: 'messages/mergeDelta', key: threadKey({ connectionId: REMOTE_CONNECTION_ID, threadId: tid }), messages: msgs }),
        onStreamEvent: (tid, ev) => {
          const key = threadKey({ connectionId: REMOTE_CONNECTION_ID, threadId: tid });
          if (ev.kind === 'delta') dispatch({ type: 'messages/appendDelta', key, kind: 'delta', text: ev.text });
          else if (ev.kind === 'thinking') dispatch({ type: 'messages/appendDelta', key, kind: 'thinking', text: ev.text });
          else if (ev.kind === 'tool_call') dispatch({ type: 'messages/toolCall', key, id: ev.id, name: ev.name, args: ev.args });
          else if (ev.kind === 'tool_result') dispatch({ type: 'messages/toolResult', key, id: ev.id, name: ev.name, result: ev.result });
          else if (ev.kind === 'approval') dispatch({ type: 'approval/set', key, req: { ...ev.req, threadKey: key, threadId: tid } });
          else if (ev.kind === 'error') dispatch({ type: 'thread/error', key, error: ev.message });
          else if (ev.kind === 'done') dispatch({ type: 'messages/finishTurn', key, runtime: 'idle' });
        },
      }),
    [],
  );

  const handleHostEvent = useCallback((ev: HostEventPayload) => {
    reduceHostEvent(ev, stateRef.current, dispatch);
  }, []);

  const refreshLocal = useCallback(async () => {
    const [projects, sections, threads, archived] = await Promise.all([
      localSource.listProjects(),
      localSource.listSections().catch(() => []),
      localSource.listThreads({ archived: false }),
      localSource.listThreads({ archived: true }).catch(() => []),
    ]);
    dispatch({ type: 'projects/replaceLocal', projects });
    dispatch({ type: 'sections/replace', sections });
    dispatch({ type: 'threads/replaceForConn', connectionId: LOCAL_CONNECTION_ID, threads: [...threads, ...archived] });
  }, [localSource]);

  const startHost = useCallback(async () => {
    dispatch({ type: 'conn/status', connectionId: LOCAL_CONNECTION_ID, status: 'connecting' });
    dispatch({ type: 'host/warnings', warnings: [], error: null });
    try {
      const info = await localSource.start(handleHostEvent);
      dispatch({ type: 'host/warnings', warnings: info.warnings, error: null });
      dispatch({ type: 'conn/status', connectionId: LOCAL_CONNECTION_ID, status: 'ready' });
      await refreshLocal();
    } catch (err) {
      dispatch({ type: 'conn/status', connectionId: LOCAL_CONNECTION_ID, status: 'offline' });
      dispatch({ type: 'host/warnings', warnings: [], error: err instanceof Error ? err.message : String(err) });
    }
  }, [handleHostEvent, localSource, refreshLocal]);

  const refreshRemote = useCallback(() => {
    dispatch({ type: 'remoteEntries/reset' });
    remoteSource.start();
  }, [remoteSource]);

  useEffect(() => {
    let alive = true;
    const unsubUnauthorized = onUnauthorized(() => {
      if (!alive) return;
      dispatch({ type: 'conn/status', connectionId: REMOTE_CONNECTION_ID, status: 'auth-required' });
    });
    void startHost();
    void initClient().then(() => {
      if (alive) remoteSource.start();
    });
    return () => {
      alive = false;
      unsubUnauthorized();
      remoteSource.stop();
      void localSource.stop();
    };
  }, [localSource, remoteSource, startHost]);

  useEffect(() => {
    saveUiPrefs({
      ...state.prefs,
      lastProjectId: state.selectedProjectId ?? undefined,
      lastThreadKey: state.selectedThreadKey ?? undefined,
    });
  }, [state.prefs, state.selectedProjectId, state.selectedThreadKey]);

  const selectThread = useCallback(async (thread: Thread | null) => {
    if (!thread) {
      remoteSource.setActiveThread(null);
      dispatch({ type: 'ui/selectThread', key: null });
      return;
    }
    const key = threadKey(thread.ref);
    dispatch({ type: 'ui/selectThread', key, projectId: thread.projectId });
    dispatch({ type: 'messages/loading', key });
    try {
      if (thread.ref.connectionId === LOCAL_CONNECTION_ID) {
        remoteSource.setActiveThread(null);
        const { thread: fresh, messages } = await localSource.readThread(thread.ref.threadId);
        dispatch({ type: 'threads/upsert', thread: fresh });
        dispatch({ type: 'messages/set', key, messages });
      } else {
        remoteSource.setActiveThread(thread.ref.threadId);
        const { messages } = await remoteSource.readThread(thread.ref.threadId);
        dispatch({ type: 'messages/set', key, messages });
      }
    } catch (err) {
      dispatch({ type: 'messages/loading', key: null });
      if (!(err instanceof DOMException && err.name === 'AbortError')) {
        dispatch({ type: 'thread/error', key, error: err instanceof Error ? err.message : String(err) });
      }
    }
  }, [localSource, remoteSource]);

  const insertSeqRef = useRef(1);
  const bumpRepoRefresh = useCallback(() => dispatch({ type: 'repo/bumpRefresh' }), []);
  const insertIntoComposer = useCallback((text: string) => {
    const key = stateRef.current.selectedThreadKey;
    if (!key || !text.trim()) return;
    dispatch({ type: 'composer/insert', req: { threadKey: key, seq: insertSeqRef.current++, text } });
  }, []);

  const createThreadInProject = useCallback(async (projectId: string, opts?: CreateThreadOpts) => {
    const proj = stateRef.current.projects[projectId];
    if (!proj) return;
    if (proj.kind === 'local') {
      const t = await localSource.startThread({
        projectId,
        cwd: opts?.cwd,
        createWorktree: opts?.createWorktree,
        worktreeName: opts?.worktreeName,
        baseRef: opts?.baseRef,
      });
      dispatch({ type: 'threads/upsert', thread: t });
      await selectThread(t);
    } else {
      const t = await remoteSource.startThread({});
      dispatch({ type: 'threads/upsert', thread: t });
      await selectThread(t);
    }
  }, [localSource, remoteSource, selectThread]);

  const sendTurnToActive = useCallback(async (input: TurnInputPart[], opts?: TurnStartOptions) => {
    const key = stateRef.current.selectedThreadKey;
    const t = key ? stateRef.current.threads[key] : null;
    if (!key || !t) return;
    const text = input.filter((p) => p.type === 'text').map((p) => p.text).join('\n');
    const imgs = input.filter((p) => p.type === 'localImage').map((p) => `[image: ${p.path}]`).join(' ');
    dispatch({ type: 'thread/error', key, error: null });
    dispatch({
      type: 'messages/appendUser',
      key,
      message: { id: `u_${Date.now()}`, role: 'user', content: [text, imgs].filter(Boolean).join('\n') },
    });
    dispatch({ type: 'threads/patch', key, patch: { runtime: 'running' } });
    try {
      if (t.ref.connectionId === LOCAL_CONNECTION_ID) {
        await localSource.sendTurn(t.ref.threadId, input, opts);
      } else {
        await remoteSource.sendTurn(t.ref.threadId, input);
      }
    } catch (err) {
      dispatch({ type: 'thread/error', key, error: err instanceof Error ? err.message : String(err) });
      dispatch({ type: 'threads/patch', key, patch: { runtime: 'error' } });
    }
  }, [localSource, remoteSource]);

  const cancelActiveTurn = useCallback(async () => {
    const key = stateRef.current.selectedThreadKey;
    const t = key ? stateRef.current.threads[key] : null;
    if (!key || !t) return;
    if (t.ref.connectionId === LOCAL_CONNECTION_ID) await localSource.cancelTurn(t.ref.threadId);
    else await remoteSource.cancelTurn(t.ref.threadId);
  }, [localSource, remoteSource]);

  const remoteAutomations = useRemoteAutomationBridge();

  const value = useMemo<DesktopContextValue>(() => ({
    state, dispatch, localSource, remoteSource, startHost, refreshLocal, refreshRemote,
    selectThread, createThreadInProject, sendTurnToActive, cancelActiveTurn,
    bumpRepoRefresh, insertIntoComposer, remoteAutomations,
  }), [state, localSource, remoteSource, startHost, refreshLocal, refreshRemote,
    selectThread, createThreadInProject, sendTurnToActive, cancelActiveTurn,
    bumpRepoRefresh, insertIntoComposer, remoteAutomations]);

  return <DesktopContext.Provider value={value}>{children}</DesktopContext.Provider>;
}

export function useDesktopStore(): DesktopContextValue {
  const ctx = useContext(DesktopContext);
  if (!ctx) throw new Error('useDesktopStore must be used inside DesktopStoreProvider');
  return ctx;
}
