import {
  createLocalConnection,
  createRemoteConnection,
  createRemoteProject,
  REMOTE_CONNECTION_ID,
  LOCAL_CONNECTION_ID,
} from '../model/normalize';
import type {
  Connection,
  PendingApproval,
  PendingElicitation,
  PendingUserInput,
  Project,
  Section,
  Thread,
  ThreadEntry,
  ThreadMessage,
  ThreadRuntime,
} from '../model/types';

export type DesktopView = 'threads' | 'skills' | 'automations' | 'automation-inbox' | 'remote-automations' | 'board' | 'connections' | 'settings';
export type RightPanelTab = 'diff' | 'worktrees' | 'checkpoints' | 'prs' | 'memories' | 'files' | 'info';

export interface DesktopUiPrefs {
  sidebarWidth: number;
  sidebarCollapsed: boolean;
  rightPanelOpen: boolean;
  rightPanelWidth: number;
  rightPanelTab: RightPanelTab;
  terminalOpen: boolean;
  preferredEditor?: string;
  turnPersonality?: 'pragmatic' | 'friendly' | 'terse';
  turnWebSearch?: boolean;
  turnModel?: string;
  turnProvider?: string;
  turnEffort?: string;
  showSuggestions?: boolean;
  lastProjectId?: string;
  lastThreadKey?: string;
}

export interface ComposerInsertReq {
  threadKey: string;
  seq: number;
  text: string;
}

export interface DesktopState {
  connections: Record<string, Connection>;
  projects: Record<string, Project>;
  threads: Record<string, Thread>;
  /** Strictly in-memory UI metadata for remote connections; never persisted. */
  remoteEntries: Record<string, Partial<ThreadEntry>>;
  sections: Section[];
  messagesByThread: Record<string, ThreadMessage[]>;
  loadingThreadKey: string | null;
  pendingApprovals: Record<string, PendingApproval>;
  pendingInputs: Record<string, PendingUserInput>;
  pendingElicitations: Record<string, PendingElicitation>;
  errorsByThread: Record<string, string>;
  hostWarnings: string[];
  hostError: string | null;
  selectedThreadKey: string | null;
  selectedProjectId: string | null;
  activeView: DesktopView;
  searchQuery: string;
  showArchived: boolean;
  repoRefreshTick: number;
  composerInsert: ComposerInsertReq | null;
  prefs: DesktopUiPrefs;
}

export const DEFAULT_UI_PREFS: DesktopUiPrefs = {
  sidebarWidth: 272,
  sidebarCollapsed: false,
  rightPanelOpen: true,
  rightPanelWidth: 380,
  rightPanelTab: 'diff',
  terminalOpen: false,
  showSuggestions: true,
};

export function createInitialDesktopState(
  remoteEndpoint = '',
  prefs: DesktopUiPrefs = DEFAULT_UI_PREFS,
): DesktopState {
  const remoteProj = createRemoteProject(REMOTE_CONNECTION_ID);
  return {
    connections: {
      [LOCAL_CONNECTION_ID]: createLocalConnection('connecting'),
      [REMOTE_CONNECTION_ID]: createRemoteConnection(remoteEndpoint, 'offline'),
    },
    projects: {
      [remoteProj.id]: remoteProj,
    },
    threads: {},
    remoteEntries: {},
    sections: [],
    messagesByThread: {},
    loadingThreadKey: null,
    pendingApprovals: {},
    pendingInputs: {},
    pendingElicitations: {},
    errorsByThread: {},
    hostWarnings: [],
    hostError: null,
    selectedThreadKey: prefs.lastThreadKey ?? null,
    selectedProjectId: prefs.lastProjectId ?? null,
    activeView: 'threads',
    searchQuery: '',
    showArchived: false,
    repoRefreshTick: 0,
    composerInsert: null,
    prefs,
  };
}

export type DesktopAction =
  | { type: 'conn/status'; connectionId: string; status: Connection['status']; endpoint?: string }
  | { type: 'host/warnings'; warnings: string[]; error?: string | null }
  | { type: 'projects/replaceLocal'; projects: Project[] }
  | { type: 'projects/upsert'; project: Project }
  | { type: 'projects/remove'; projectId: string }
  | { type: 'sections/replace'; sections: Section[] }
  | { type: 'threads/replaceForConn'; connectionId: string; threads: Thread[] }
  | { type: 'threads/upsert'; thread: Thread }
  | { type: 'threads/patch'; key: string; patch: Partial<Thread> }
  | { type: 'threads/remove'; key: string }
  | { type: 'remoteEntry/set'; key: string; patch: Partial<ThreadEntry> }
  | { type: 'remoteEntries/reset' }
  | { type: 'messages/loading'; key: string | null }
  | { type: 'messages/set'; key: string; messages: ThreadMessage[] }
  | { type: 'messages/appendUser'; key: string; message: ThreadMessage }
  | { type: 'messages/appendDelta'; key: string; kind: 'delta' | 'thinking'; text: string }
  | { type: 'messages/toolCall'; key: string; id: string; name: string; args: string }
  | { type: 'messages/toolResult'; key: string; id: string; name: string; result: string }
  | { type: 'messages/toolOutput'; key: string; id: string; chunk: string }
  | { type: 'messages/finishTurn'; key: string; runtime?: ThreadRuntime }
  | { type: 'messages/mergeDelta'; key: string; messages: ThreadMessage[] }
  | { type: 'approval/set'; key: string; req: PendingApproval | null }
  | { type: 'input/set'; key: string; req: PendingUserInput | null }
  | { type: 'elicit/set'; key: string; req: PendingElicitation | null }
  | { type: 'thread/error'; key: string; error: string | null }
  | { type: 'ui/selectThread'; key: string | null; projectId?: string | null }
  | { type: 'ui/view'; view: DesktopView }
  | { type: 'ui/search'; query: string }
  | { type: 'ui/showArchived'; show: boolean }
  | { type: 'ui/prefs'; patch: Partial<DesktopUiPrefs> }
  | { type: 'repo/bumpRefresh' }
  | { type: 'composer/insert'; req: ComposerInsertReq | null };
