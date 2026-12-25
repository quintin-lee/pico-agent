import { invoke } from '@tauri-apps/api/core';
import { normalizeHostThread } from '../model/normalize';
import { hostRpc } from '../sources/hostBridge';
import type {
  CheckpointsResponse,
  EditorInfo,
  GitDiffMode,
  GitDiffResponse,
  HandoffResponse,
  PrCheckoutResponse,
  PrReviewEvent,
  PrStatusResponse,
  PrViewResponse,
  RewindResponse,
  TerminalInfo,
  WorktreeInfo,
} from './repoTypes';

export interface RepoTarget {
  projectId?: string;
  threadId?: string;
  cwd?: string;
}

export const repoSource = {
  gitDiff(target: RepoTarget, mode: GitDiffMode = 'working'): Promise<GitDiffResponse> {
    return hostRpc<GitDiffResponse>('workspace/git/diff', { ...target, mode });
  },
  gitStage(target: RepoTarget, path: string, unstage = false): Promise<{ ok: boolean }> {
    return hostRpc('workspace/git/stage', { ...target, path, unstage });
  },
  gitDiscard(target: RepoTarget, path: string): Promise<{ ok: boolean }> {
    return hostRpc('workspace/git/discard', { ...target, path });
  },

  async listWorktrees(target: RepoTarget): Promise<WorktreeInfo[]> {
    const res = await hostRpc<{ worktrees: WorktreeInfo[] }>('workspace/worktree/list', { ...target });
    return Array.isArray(res.worktrees) ? res.worktrees : [];
  },
  async createWorktree(target: RepoTarget, name?: string, baseRef?: string): Promise<WorktreeInfo> {
    const res = await hostRpc<{ worktree: WorktreeInfo }>('workspace/worktree/create', {
      ...target,
      name: name || undefined,
      baseRef: baseRef || undefined,
    });
    return res.worktree;
  },
  applyWorktree(target: RepoTarget, nameOrPath?: string, dryRun = false): Promise<{ ok: boolean; dryRun: boolean }> {
    return hostRpc('workspace/worktree/apply', { ...target, name: nameOrPath, dryRun });
  },
  mergeWorktree(
    target: RepoTarget,
    opts: { name?: string; squash?: boolean; message?: string; deleteAfter?: boolean },
  ): Promise<{ ok: boolean }> {
    return hostRpc('workspace/worktree/merge', { ...target, ...opts });
  },
  removeWorktree(
    target: RepoTarget,
    name: string,
    opts?: { force?: boolean; deleteBranch?: boolean },
  ): Promise<{ ok: boolean }> {
    return hostRpc('workspace/worktree/remove', { ...target, name, ...opts });
  },
  cleanWorktrees(projectId: string, force = false): Promise<{ ok: boolean; removed: number }> {
    return hostRpc('workspace/worktree/clean', { projectId, force });
  },

  async handoff(params: {
    threadId: string;
    mode: 'to-worktree' | 'apply-to-main' | 'merge-to-main';
    name?: string;
    baseRef?: string;
    carryChanges?: boolean;
    dryRun?: boolean;
    squash?: boolean;
    message?: string;
    deleteAfter?: boolean;
  }): Promise<HandoffResponse> {
    const res = await hostRpc<Record<string, unknown>>('thread/handoff', params);
    return {
      mode: (res.mode as HandoffResponse['mode']) ?? params.mode,
      carriedChanges: Boolean(res.carriedChanges),
      ok: typeof res.ok === 'boolean' ? res.ok : undefined,
      dryRun: typeof res.dryRun === 'boolean' ? res.dryRun : undefined,
      worktree: res.worktree as WorktreeInfo | undefined,
      thread: res.thread ? normalizeHostThread(res.thread as Record<string, unknown>) : undefined,
    };
  },

  listCheckpoints(threadId: string): Promise<CheckpointsResponse> {
    return hostRpc<CheckpointsResponse>('thread/checkpoints', { threadId });
  },
  undoThread(threadId: string): Promise<RewindResponse> {
    return hostRpc<RewindResponse>('thread/undo', { threadId });
  },
  rewindThread(threadId: string, targetCount: number): Promise<RewindResponse> {
    return hostRpc<RewindResponse>('thread/rewind', { threadId, targetCount });
  },

  startTerminal(
    target: RepoTarget,
    opts?: { title?: string; command?: string; cols?: number; rows?: number },
  ): Promise<{ terminal: TerminalInfo; initialOutput: string }> {
    return hostRpc('workspace/terminal/start', { ...target, ...opts });
  },
  writeTerminal(terminalId: string, data: string): Promise<{ ok: boolean; output: string; running: boolean; exitCode: number }> {
    return hostRpc('workspace/terminal/write', { terminalId, data });
  },
  resizeTerminal(terminalId: string, cols: number, rows: number): Promise<{ ok: boolean }> {
    return hostRpc('workspace/terminal/resize', { terminalId, cols, rows });
  },
  terminateTerminal(terminalId: string, signal: 'TERM' | 'INT' | 'KILL' = 'TERM'): Promise<{ ok: boolean; exitCode: number }> {
    return hostRpc('workspace/terminal/terminate', { terminalId, signal });
  },
  async listTerminals(projectId?: string): Promise<TerminalInfo[]> {
    const res = await hostRpc<{ terminals: TerminalInfo[] }>('workspace/terminal/list', { projectId });
    return Array.isArray(res.terminals) ? res.terminals : [];
  },

  prStatus(target: RepoTarget): Promise<PrStatusResponse> {
    return hostRpc<PrStatusResponse>('workspace/pr/status', { ...target });
  },
  prView(target: RepoTarget, number: number): Promise<PrViewResponse> {
    return hostRpc<PrViewResponse>('workspace/pr/view', { ...target, number });
  },
  prComment(target: RepoTarget, number: number, body: string): Promise<{ ok: boolean }> {
    return hostRpc('workspace/pr/comment', { ...target, number, body });
  },
  prReview(target: RepoTarget, number: number, event: PrReviewEvent, body?: string): Promise<{ ok: boolean }> {
    return hostRpc('workspace/pr/review', { ...target, number, event, body });
  },
  async prCheckout(
    target: RepoTarget,
    number: number,
    inWorktree = true,
    createThread = true,
  ): Promise<PrCheckoutResponse> {
    const res = await hostRpc<Record<string, unknown>>('workspace/pr/checkout', {
      ...target,
      number,
      inWorktree,
      createThread,
    });
    return {
      ok: Boolean(res.ok),
      inWorktree: Boolean(res.inWorktree),
      worktree: res.worktree as WorktreeInfo | undefined,
      thread: res.thread ? normalizeHostThread(res.thread as Record<string, unknown>) : undefined,
    };
  },

  listEditors(): Promise<EditorInfo[]> {
    return invoke<EditorInfo[]>('list_available_editors');
  },
  openInEditor(path: string, editor?: string, line?: number, col?: number): Promise<string> {
    return invoke<string>('open_in_editor', { path, editor, line, col });
  },
};
