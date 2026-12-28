import {
  LOCAL_CAPABILITIES,
  LOCAL_CONNECTION_ID,
  normalizeHostMessage,
  normalizeHostThread,
} from '../model/normalize';
import type {
  Project,
  Section,
  Thread,
  ThreadMessage,
  ThreadSource,
  TurnInputPart,
  TurnStartOptions,
} from '../model/types';
import {
  hostRpc,
  hostStart,
  hostStop,
  listenHostEvents,
  type HostEventPayload,
} from './hostBridge';
import type { UnlistenFn } from '@tauri-apps/api/event';

export class LocalHostSource implements ThreadSource {
  readonly connectionId = LOCAL_CONNECTION_ID;
  readonly kind = 'local' as const;
  readonly capabilities = LOCAL_CAPABILITIES;

  private unlisten: UnlistenFn | null = null;
  private generation = 0;
  private eventSubs = new Set<(ev: HostEventPayload) => void>();

  subscribeHostEvents(fn: (ev: HostEventPayload) => void): () => void {
    this.eventSubs.add(fn);
    return () => {
      this.eventSubs.delete(fn);
    };
  }

  async start(onEvent: (ev: HostEventPayload) => void): Promise<{
    home: string;
    warnings: string[];
  }> {
    const gen = ++this.generation;
    const info = await hostStart();
    if (this.unlisten) {
      this.unlisten();
      this.unlisten = null;
    }
    const unlisten = await listenHostEvents((ev) => {
      if (this.generation !== gen) return;
      onEvent(ev);
      for (const sub of this.eventSubs) sub(ev);
    });
    if (this.generation !== gen) {
      unlisten();
    } else {
      this.unlisten = unlisten;
    }
    return {
      home: typeof info.home === 'string' ? info.home : '',
      warnings: Array.isArray(info.catalogWarnings)
        ? info.catalogWarnings.map(String)
        : [],
    };
  }

  async stop(): Promise<void> {
    this.generation += 1;
    if (this.unlisten) {
      this.unlisten();
      this.unlisten = null;
    }
    await hostStop();
  }

  async listProjects(): Promise<Project[]> {
    const res = await hostRpc<{ projects: Project[] }>('workspace/project/list');
    return Array.isArray(res.projects) ? res.projects : [];
  }

  async addProject(path: string, name?: string): Promise<Project> {
    const res = await hostRpc<{ project: Project }>('workspace/project/add', {
      path,
      name: name || undefined,
    });
    return res.project;
  }

  async renameProject(projectId: string, name: string): Promise<Project> {
    const res = await hostRpc<{ project: Project }>('workspace/project/rename', {
      projectId,
      name,
    });
    return res.project;
  }

  async removeProject(projectId: string): Promise<void> {
    await hostRpc('workspace/project/remove', { projectId });
  }

  async listSections(): Promise<Section[]> {
    const res = await hostRpc<{ data: Section[] }>('threadSection/list');
    return Array.isArray(res.data) ? res.data : [];
  }

  async createSection(name: string): Promise<Section> {
    const res = await hostRpc<{ section: Section }>('threadSection/create', { name });
    return res.section;
  }

  async moveThreadToSection(
    threadId: string,
    sectionId: string | null,
    beforeThreadId?: string | null,
  ): Promise<void> {
    await hostRpc('thread/section/move', {
      threadId,
      sectionId,
      beforeThreadId: beforeThreadId ?? null,
    });
  }

  async listThreads(params?: {
    projectId?: string;
    searchTerm?: string;
    archived?: boolean;
  }): Promise<Thread[]> {
    const res = await hostRpc<{ data: Array<Record<string, unknown>> }>('thread/list', {
      connectionId: LOCAL_CONNECTION_ID,
      projectId: params?.projectId,
      searchTerm: params?.searchTerm,
      archived: params?.archived ?? false,
      limit: 500,
    });
    return Array.isArray(res.data) ? res.data.map(normalizeHostThread) : [];
  }

  async readThread(threadId: string): Promise<{ thread: Thread; messages: ThreadMessage[] }> {
    const res = await hostRpc<{
      thread: Record<string, unknown>;
      turns?: Array<Record<string, unknown>>;
    }>('thread/read', { threadId, includeTurns: true });
    const thread = normalizeHostThread(res.thread ?? { ref: { connectionId: LOCAL_CONNECTION_ID, threadId } });
    const messages = Array.isArray(res.turns) ? res.turns.map(normalizeHostMessage) : [];
    return { thread, messages };
  }

  async startThread(params: {
    projectId?: string;
    cwd?: string;
    title?: string;
    createWorktree?: boolean;
    worktreeName?: string;
    baseRef?: string;
  }): Promise<Thread> {
    const res = await hostRpc<{ thread: Record<string, unknown> }>('thread/start', params);
    return normalizeHostThread(res.thread);
  }

  async renameThread(threadId: string, name: string): Promise<void> {
    await hostRpc('thread/name/set', { threadId, name });
  }

  async forkThread(threadId: string, name?: string): Promise<Thread> {
    const res = await hostRpc<{ thread: Record<string, unknown> }>('thread/fork', {
      threadId,
      name,
    });
    return normalizeHostThread(res.thread);
  }

  async archiveThread(threadId: string, archive: boolean): Promise<void> {
    await hostRpc(archive ? 'thread/archive' : 'thread/unarchive', { threadId });
  }

  async deleteThread(threadId: string): Promise<void> {
    await hostRpc('thread/delete', { threadId });
  }

  async setThreadMeta(
    threadId: string,
    patch: { pinned?: boolean; sectionId?: string | null; archived?: boolean; lastViewedAt?: number },
  ): Promise<void> {
    await hostRpc('workspace/threadMeta/set', {
      connectionId: LOCAL_CONNECTION_ID,
      threadId,
      ...patch,
    });
  }

  async sendTurn(
    threadId: string,
    input: TurnInputPart[],
    opts?: TurnStartOptions,
  ): Promise<void> {
    const params: Record<string, unknown> = {
      threadId,
      input,
    };
    if (opts?.model) params.model = opts.model;
    if (opts?.provider) params.provider = opts.provider;
    /* app-server turn/start parses snake_case reasoning_effort (see
     * app_server_turn.c); sending camelCase silently dropped the setting. */
    if (opts?.reasoningEffort) params.reasoning_effort = opts.reasoningEffort;
    if (opts?.personality) params.personality = opts.personality;
    if (typeof opts?.webSearch === 'boolean') params.webSearch = opts.webSearch;
    await hostRpc('turn/start', params);
  }

  async steerTurn(threadId: string, message: string): Promise<void> {
    await hostRpc('turn/steer', { threadId, message });
  }

  async cancelTurn(threadId: string): Promise<void> {
    await hostRpc('turn/interrupt', { threadId });
  }

  async respondApproval(
    threadId: string,
    requestId: string,
    decision: 'deny' | 'allow_once' | 'allow_session',
    feedback?: string,
  ): Promise<void> {
    await hostRpc('approval/respond', {
      threadId,
      request_id: requestId,
      decision,
      feedback,
    });
  }

  async respondUserInput(
    threadId: string,
    requestId: string,
    answers: Record<string, string>,
    cancelled = false,
  ): Promise<void> {
    await hostRpc('input/respond', {
      threadId,
      request_id: requestId,
      answers,
      cancelled,
    });
  }

  async respondElicitation(
    threadId: string,
    requestId: string,
    action: 'accept' | 'decline' | 'cancel',
    content?: unknown,
  ): Promise<void> {
    await hostRpc('elicitation/respond', {
      threadId,
      request_id: requestId,
      action,
      content,
    });
  }
}
