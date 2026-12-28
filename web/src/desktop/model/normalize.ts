import type { Message, Session } from '../../api/types';
import type {
  Connection,
  ConnectionCapabilities,
  Project,
  Thread,
  ThreadEntry,
  ThreadMessage,
  ThreadRef,
} from './types';

export const LOCAL_CONNECTION_ID = 'local';
export const REMOTE_CONNECTION_ID = 'remote-serve';
export const REMOTE_SYNTHETIC_PROJECT_ID = `conn:${REMOTE_CONNECTION_ID}`;

export const LOCAL_CAPABILITIES: ConnectionCapabilities = {
  threads: true,
  files: false,
  worktrees: true,
  skills: true,
  automations: true,
  steer: true,
  fork: true,
  userInput: true,
  approval: true,
  localImage: true,
};

export const REMOTE_SERVE_CAPABILITIES: ConnectionCapabilities = {
  threads: true,
  files: false,
  worktrees: false,
  skills: false,
  automations: false,
  steer: false,
  fork: false,
  userInput: false,
  approval: true,
  localImage: false,
};

export function createLocalConnection(
  status: Connection['status'] = 'connecting',
): Connection {
  return {
    id: LOCAL_CONNECTION_ID,
    kind: 'local',
    label: 'Local Computer',
    status,
    capabilities: { ...LOCAL_CAPABILITIES },
  };
}

export function createRemoteConnection(
  endpoint: string,
  status: Connection['status'] = 'offline',
): Connection {
  return {
    id: REMOTE_CONNECTION_ID,
    kind: 'remote-serve',
    label: 'Remote Server',
    endpoint,
    status,
    capabilities: { ...REMOTE_SERVE_CAPABILITIES },
  };
}

export function createRemoteProject(connectionId = REMOTE_CONNECTION_ID): Project {
  return {
    id: `conn:${connectionId}`,
    connectionId,
    kind: 'remote-serve',
    name: 'Cloud Chats',
    addedAt: 0,
    lastOpenedAt: 0,
    sortOrder: 9999,
  };
}

export function threadKey(ref: ThreadRef): string {
  return `${ref.connectionId}:${ref.threadId}`;
}

export function parseServeTimestamp(ts?: string): number {
  if (!ts) return 0;
  const parsed = Date.parse(ts.replace(' ', 'T') + (ts.endsWith('Z') ? '' : 'Z'));
  return Number.isFinite(parsed) ? Math.floor(parsed / 1000) : 0;
}

export function normalizeHostThread(raw: Record<string, unknown>): Thread {
  const refRaw = (raw.ref as Record<string, unknown> | undefined) ?? {};
  const connectionId = String(refRaw.connectionId || LOCAL_CONNECTION_ID);
  const tid = String(refRaw.threadId || raw.id || '');
  const updatedAt = Number(raw.updatedAt ?? raw.updated_at ?? 0) || 0;
  const createdAt = Number(raw.createdAt ?? raw.created_at ?? updatedAt) || updatedAt;
  const titleStr = typeof raw.title === 'string' && raw.title.trim() ? raw.title.trim() : 'New thread';
  return {
    ref: { connectionId, threadId: tid },
    projectId: String(raw.projectId || ''),
    cwd: typeof raw.cwd === 'string' && raw.cwd ? raw.cwd : undefined,
    worktreePath: typeof raw.worktreePath === 'string' && raw.worktreePath ? raw.worktreePath : undefined,
    title: titleStr,
    preview: typeof raw.preview === 'string' ? raw.preview : undefined,
    createdAt,
    updatedAt,
    gitBranch: typeof raw.gitBranch === 'string' ? raw.gitBranch : undefined,
    gitCommit: typeof raw.gitCommit === 'string' ? raw.gitCommit : undefined,
    forkedFrom: typeof raw.forkedFrom === 'string' ? raw.forkedFrom : undefined,
    model: typeof raw.model === 'string' ? raw.model : undefined,
    provider: typeof raw.provider === 'string' ? raw.provider : undefined,
    sandboxMode: typeof raw.sandboxMode === 'string'
      ? (raw.sandboxMode as Thread['sandboxMode'])
      : undefined,
    approvalPolicy: typeof raw.approvalPolicy === 'string'
      ? (raw.approvalPolicy as Thread['approvalPolicy'])
      : undefined,
    pinned: Boolean(raw.pinned),
    sectionId: typeof raw.sectionId === 'string' ? raw.sectionId : null,
    archived: Boolean(raw.archived),
    lastViewedAt: typeof raw.lastViewedAt === 'number' ? raw.lastViewedAt : undefined,
    runtime: (typeof raw.runtime === 'string' ? raw.runtime : 'idle') as Thread['runtime'],
    messageCount: typeof raw.messageCount === 'number' ? raw.messageCount : undefined,
    totalTokens: typeof raw.totalTokens === 'number' ? raw.totalTokens : undefined,
  };
}

export function normalizeHostMessage(raw: Record<string, unknown>, idx: number): ThreadMessage {
  const roleRaw = String(raw.role || 'assistant');
  const role: ThreadMessage['role'] =
    roleRaw === 'user' || roleRaw === 'assistant' || roleRaw === 'system' || roleRaw === 'tool'
      ? roleRaw
      : 'assistant';
  const contentRaw = raw.content;
  const content =
    typeof contentRaw === 'string'
      ? contentRaw
      : contentRaw != null
        ? JSON.stringify(contentRaw)
        : '';
  return {
    id: String(raw.id || `msg_${idx}`),
    role,
    content,
    thinkingContent: typeof raw.thinking_content === 'string'
      ? raw.thinking_content
      : typeof raw.thinkingContent === 'string'
        ? raw.thinkingContent
        : undefined,
    model: typeof raw.model === 'string' ? raw.model : undefined,
  };
}

export function normalizeRemoteSession(
  s: Session,
  entry?: Partial<ThreadEntry>,
  connectionId = REMOTE_CONNECTION_ID,
): Thread {
  const createdAt = parseServeTimestamp(s.created_at);
  const updatedAt = parseServeTimestamp(s.updated_at) || createdAt;
  return {
    ref: { connectionId, threadId: String(s.id) },
    projectId: `conn:${connectionId}`,
    title: s.title?.trim() || 'New chat',
    createdAt,
    updatedAt,
    model: s.model || undefined,
    provider: s.provider || undefined,
    pinned: Boolean(entry?.pinned),
    sectionId: entry?.sectionId ?? null,
    archived: Boolean(entry?.archived),
    lastViewedAt: entry?.lastViewedAt,
    runtime: 'idle',
  };
}

export function normalizeRemoteMessage(m: Message): ThreadMessage {
  const toolCalls = Array.isArray(m._toolCalls)
    ? m._toolCalls.map((t) => ({
        id: t.id,
        name: t.name,
        arguments: t.arguments,
        result: t.result,
        output: t.output,
        status: t.status ?? 'done',
      }))
    : undefined;
  return {
    id: String(m.id || m._clientKey || `rm_${Math.random().toString(36).slice(2)}`),
    role: m.role,
    content: m.content || '',
    thinkingContent: m.thinking_content || undefined,
    toolCalls,
    model: m.model || undefined,
    createdAt: parseServeTimestamp(m.created_at),
    streaming: Boolean(m._streaming),
  };
}

export function sortThreads(threads: Thread[]): Thread[] {
  return [...threads].sort((a, b) => {
    if (a.pinned !== b.pinned) return a.pinned ? -1 : 1;
    if (a.updatedAt !== b.updatedAt) return b.updatedAt - a.updatedAt;
    return b.ref.threadId.localeCompare(a.ref.threadId);
  });
}
