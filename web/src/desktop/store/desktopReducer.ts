import { LOCAL_CONNECTION_ID, threadKey } from '../model/normalize';
import type { Project, Thread, ThreadMessage } from '../model/types';
import {
  createInitialDesktopState,
  DEFAULT_UI_PREFS,
  type DesktopAction,
  type DesktopState,
  type DesktopUiPrefs,
  type DesktopView,
  type RightPanelTab,
} from './desktopState';

export {
  createInitialDesktopState,
  DEFAULT_UI_PREFS,
  type DesktopAction,
  type DesktopState,
  type DesktopUiPrefs,
  type DesktopView,
  type RightPanelTab,
};

function ensureStreamingAssistant(list: ThreadMessage[]): ThreadMessage[] {
  const last = list[list.length - 1];
  if (last && last.role === 'assistant' && last.streaming) {
    return list;
  }
  return [
    ...list,
    {
      id: `stream_${Date.now()}_${list.length}`,
      role: 'assistant',
      content: '',
      toolCalls: [],
      streaming: true,
    },
  ];
}

export function desktopReducer(state: DesktopState, action: DesktopAction): DesktopState {
  switch (action.type) {
    case 'conn/status': {
      const prev = state.connections[action.connectionId];
      if (!prev) return state;
      return {
        ...state,
        connections: {
          ...state.connections,
          [action.connectionId]: {
            ...prev,
            status: action.status,
            endpoint: action.endpoint ?? prev.endpoint,
          },
        },
      };
    }
    case 'host/warnings':
      return {
        ...state,
        hostWarnings: action.warnings,
        hostError: action.error !== undefined ? action.error : state.hostError,
      };
    case 'projects/replaceLocal': {
      const next: Record<string, Project> = {};
      for (const p of Object.values(state.projects)) {
        if (p.connectionId !== LOCAL_CONNECTION_ID) next[p.id] = p;
      }
      for (const p of action.projects) next[p.id] = p;
      return { ...state, projects: next };
    }
    case 'projects/upsert':
      return { ...state, projects: { ...state.projects, [action.project.id]: action.project } };
    case 'projects/remove': {
      const next = { ...state.projects };
      delete next[action.projectId];
      const nextThreads = { ...state.threads };
      for (const [k, t] of Object.entries(nextThreads)) {
        if (t.projectId === action.projectId) delete nextThreads[k];
      }
      const selCleared =
        state.selectedThreadKey && !nextThreads[state.selectedThreadKey]
          ? null
          : state.selectedThreadKey;
      return { ...state, projects: next, threads: nextThreads, selectedThreadKey: selCleared };
    }
    case 'sections/replace':
      return { ...state, sections: action.sections };
    case 'threads/replaceForConn': {
      const next: Record<string, Thread> = {};
      for (const [k, t] of Object.entries(state.threads)) {
        if (t.ref.connectionId !== action.connectionId) next[k] = t;
      }
      for (const t of action.threads) {
        const k = threadKey(t.ref);
        const prev = state.threads[k];
        const remoteMeta =
          action.connectionId !== LOCAL_CONNECTION_ID ? state.remoteEntries[k] : undefined;
        next[k] = {
          ...t,
          runtime: prev?.runtime ?? t.runtime,
          ...(remoteMeta
            ? {
                pinned: remoteMeta.pinned ?? t.pinned,
                sectionId: remoteMeta.sectionId !== undefined ? remoteMeta.sectionId : t.sectionId,
                archived: remoteMeta.archived ?? t.archived,
              }
            : {}),
        };
      }
      return { ...state, threads: next };
    }
    case 'threads/upsert': {
      const k = threadKey(action.thread.ref);
      return { ...state, threads: { ...state.threads, [k]: action.thread } };
    }
    case 'threads/patch': {
      const prev = state.threads[action.key];
      if (!prev) return state;
      return { ...state, threads: { ...state.threads, [action.key]: { ...prev, ...action.patch } } };
    }
    case 'threads/remove': {
      const next = { ...state.threads };
      delete next[action.key];
      const nextMsgs = { ...state.messagesByThread };
      delete nextMsgs[action.key];
      return {
        ...state,
        threads: next,
        messagesByThread: nextMsgs,
        selectedThreadKey: state.selectedThreadKey === action.key ? null : state.selectedThreadKey,
      };
    }
    case 'remoteEntry/set': {
      const prevEntry = state.remoteEntries[action.key] ?? {};
      const nextEntry = { ...prevEntry, ...action.patch };
      const prevThread = state.threads[action.key];
      return {
        ...state,
        remoteEntries: { ...state.remoteEntries, [action.key]: nextEntry },
        threads: prevThread
          ? {
              ...state.threads,
              [action.key]: {
                ...prevThread,
                pinned: nextEntry.pinned ?? prevThread.pinned,
                sectionId: nextEntry.sectionId !== undefined ? nextEntry.sectionId : prevThread.sectionId,
                archived: nextEntry.archived ?? prevThread.archived,
              },
            }
          : state.threads,
      };
    }
    case 'remoteEntries/reset':
      return { ...state, remoteEntries: {} };
    case 'messages/loading':
      return { ...state, loadingThreadKey: action.key };
    case 'messages/set':
      return {
        ...state,
        loadingThreadKey: state.loadingThreadKey === action.key ? null : state.loadingThreadKey,
        messagesByThread: { ...state.messagesByThread, [action.key]: action.messages },
      };
    case 'messages/appendUser': {
      const prev = state.messagesByThread[action.key] ?? [];
      return { ...state, messagesByThread: { ...state.messagesByThread, [action.key]: [...prev, action.message] } };
    }
    case 'messages/appendDelta': {
      const base = ensureStreamingAssistant(state.messagesByThread[action.key] ?? []);
      const last = base[base.length - 1];
      const updated: ThreadMessage =
        action.kind === 'thinking'
          ? { ...last, thinkingContent: (last.thinkingContent ?? '') + action.text }
          : { ...last, content: last.content + action.text };
      return { ...state, messagesByThread: { ...state.messagesByThread, [action.key]: [...base.slice(0, -1), updated] } };
    }
    case 'messages/toolCall': {
      const base = ensureStreamingAssistant(state.messagesByThread[action.key] ?? []);
      const last = base[base.length - 1];
      const tc = { id: action.id, name: action.name, arguments: action.args, status: 'running' as const };
      return {
        ...state,
        messagesByThread: { ...state.messagesByThread, [action.key]: [...base.slice(0, -1), { ...last, toolCalls: [...(last.toolCalls ?? []), tc] }] },
      };
    }
    case 'messages/toolResult': {
      const base = ensureStreamingAssistant(state.messagesByThread[action.key] ?? []);
      const last = base[base.length - 1];
      const calls = [...(last.toolCalls ?? [])];
      const idx = calls.findIndex((c) => c.id === action.id);
      if (idx >= 0) calls[idx] = { ...calls[idx], result: action.result, status: 'done' };
      else calls.push({ id: action.id || `tr_${calls.length}`, name: action.name, arguments: '', result: action.result, status: 'done' });
      return { ...state, messagesByThread: { ...state.messagesByThread, [action.key]: [...base.slice(0, -1), { ...last, toolCalls: calls }] } };
    }
    case 'messages/toolOutput': {
      const prev = state.messagesByThread[action.key] ?? [];
      if (prev.length === 0) return state;
      const last = prev[prev.length - 1];
      const calls = [...(last.toolCalls ?? [])];
      let idx = calls.findIndex((c) => c.id === action.id);
      if (idx === -1 && !action.id) {
        for (let i = calls.length - 1; i >= 0; i -= 1) {
          if (calls[i].status === 'running') { idx = i; break; }
        }
      }
      if (idx === -1) return state;
      calls[idx] = { ...calls[idx], output: (calls[idx].output || '') + action.chunk };
      return { ...state, messagesByThread: { ...state.messagesByThread, [action.key]: [...prev.slice(0, -1), { ...last, toolCalls: calls }] } };
    }
    case 'messages/finishTurn': {
      const prev = state.messagesByThread[action.key] ?? [];
      const nextMsgs = prev.map((m) => (m.streaming ? { ...m, streaming: false } : m));
      const prevT = state.threads[action.key];
      const nextApps = { ...state.pendingApprovals };
      const nextInps = { ...state.pendingInputs };
      const nextElics = { ...state.pendingElicitations };
      delete nextApps[action.key];
      delete nextInps[action.key];
      delete nextElics[action.key];
      return {
        ...state,
        messagesByThread: { ...state.messagesByThread, [action.key]: nextMsgs },
        pendingApprovals: nextApps,
        pendingInputs: nextInps,
        pendingElicitations: nextElics,
        repoRefreshTick: state.repoRefreshTick + 1,
        threads: prevT ? { ...state.threads, [action.key]: { ...prevT, runtime: action.runtime ?? 'idle' } } : state.threads,
      };
    }
    case 'messages/mergeDelta': {
      const prev = state.messagesByThread[action.key] ?? [];
      const known = new Set(prev.map((m) => m.id));
      const fresh = action.messages.filter((m) => !known.has(m.id));
      if (fresh.length === 0) return state;
      return { ...state, messagesByThread: { ...state.messagesByThread, [action.key]: [...prev, ...fresh] } };
    }
    case 'approval/set': {
      const next = { ...state.pendingApprovals };
      if (action.req) next[action.key] = action.req; else delete next[action.key];
      return { ...state, pendingApprovals: next };
    }
    case 'input/set': {
      const next = { ...state.pendingInputs };
      if (action.req) next[action.key] = action.req; else delete next[action.key];
      return { ...state, pendingInputs: next };
    }
    case 'elicit/set': {
      const next = { ...state.pendingElicitations };
      if (action.req) next[action.key] = action.req; else delete next[action.key];
      return { ...state, pendingElicitations: next };
    }
    case 'thread/error': {
      const next = { ...state.errorsByThread };
      if (action.error) next[action.key] = action.error; else delete next[action.key];
      return { ...state, errorsByThread: next };
    }
    case 'ui/selectThread':
      return {
        ...state,
        selectedThreadKey: action.key,
        selectedProjectId: action.projectId !== undefined ? action.projectId : state.selectedProjectId,
        activeView: 'threads',
      };
    case 'ui/view': return { ...state, activeView: action.view };
    case 'ui/search': return { ...state, searchQuery: action.query };
    case 'ui/showArchived': return { ...state, showArchived: action.show };
    case 'ui/prefs': return { ...state, prefs: { ...state.prefs, ...action.patch } };
    case 'repo/bumpRefresh': return { ...state, repoRefreshTick: state.repoRefreshTick + 1 };
    case 'composer/insert': return { ...state, composerInsert: action.req };
    default: return state;
  }
}
