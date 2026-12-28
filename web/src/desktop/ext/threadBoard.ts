import type { HostThreadRuntime } from '../../coding/appServerProtocol';
import type { SubagentInfo } from '../../coding/localAgentTypes';
import type { Thread } from '../model/types';

/**
 * Parallel work board logic.
 *
 * Two parallel-execution sources exist in the app:
 * 1. Thread host workers — every thread carries a `runtime` pushed via
 *    `thread/updated` events (`running` / `waiting-approval` / `waiting-input`).
 * 2. Subagents — spawned by any coding session; fetched via `subagent/list`
 *    on the local app-server connection (best-effort on the desktop shell).
 *
 * This module is pure logic so it can be unit-tested without React/Tauri.
 */

export type BoardFilter = 'active' | 'attention' | 'all';

export interface BoardThread {
  thread: Thread;
  projectPath: string;
  projectName: string;
  needsAttention: boolean;
}

export const BOARD_ACTIVE_RUNTIMES: HostThreadRuntime[] = [
  'running',
  'waiting-approval',
  'waiting-input',
];

export function isThreadActive(t: Thread): boolean {
  return BOARD_ACTIVE_RUNTIMES.includes(t.runtime);
}

export function threadNeedsAttention(t: Thread): boolean {
  return t.runtime === 'waiting-approval' || t.runtime === 'waiting-input' || t.runtime === 'error';
}

/** Map active local threads onto board rows enriched with project display names. */
export function buildBoard(
  threads: Record<string, Thread>,
  projects: Record<string, { name: string; path?: string }>,
): BoardThread[] {
  const rows: BoardThread[] = [];
  for (const t of Object.values(threads)) {
    if (!isThreadActive(t)) continue;
    const proj = projects[t.projectId];
    rows.push({
      thread: t,
      projectPath: proj?.path ?? '',
      projectName: proj?.name ?? t.projectId,
      needsAttention: threadNeedsAttention(t),
    });
  }
  rows.sort((a, b) => b.thread.updatedAt - a.thread.updatedAt);
  return rows;
}

export interface SubagentBoardEntry {
  agent: SubagentInfo;
  running: boolean;
}

/** Sort subagents running-first, then by start time (newest first). */
export function buildSubagentBoard(agents: SubagentInfo[]): SubagentBoardEntry[] {
  return agents
    .map((agent) => ({ agent, running: agent.status === 'running' }))
    .sort((a, b) => {
      if (a.running !== b.running) return a.running ? -1 : 1;
      return b.agent.started_at - a.agent.started_at;
    });
}

export interface BoardSummary {
  activeThreads: number;
  waitingThreads: number;
  errorThreads: number;
  runningSubagents: number;
}

export function boardSummary(
  board: BoardThread[],
  subagents: SubagentBoardEntry[],
): BoardSummary {
  return {
    activeThreads: board.filter((r) => r.thread.runtime === 'running').length,
    waitingThreads: board.filter(
      (r) => r.thread.runtime === 'waiting-approval' || r.thread.runtime === 'waiting-input',
    ).length,
    errorThreads: board.filter((r) => r.thread.runtime === 'error').length,
    runningSubagents: subagents.filter((s) => s.running).length,
  };
}

export function filterBoardRows(rows: BoardThread[], filter: BoardFilter): BoardThread[] {
  switch (filter) {
    case 'active':
      return rows.filter((r) => r.thread.runtime === 'running');
    case 'attention':
      return rows.filter((r) => r.needsAttention);
    default:
      return rows;
  }
}

export const RUNTIME_LABEL: Record<HostThreadRuntime, string> = {
  idle: 'idle',
  running: 'running',
  'waiting-approval': 'awaiting approval',
  'waiting-input': 'awaiting input',
  error: 'error',
};