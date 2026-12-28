import { describe, expect, it } from 'vitest';

import {
  boardSummary,
  buildBoard,
  buildSubagentBoard,
  filterBoardRows,
  isThreadActive,
  threadNeedsAttention,
} from '../threadBoard';
import type { Thread } from '../../model/types';
import type { SubagentInfo } from '../../../coding/localAgentTypes';

function thread(id: string, overrides: Partial<Thread> = {}): Thread {
  return {
    ref: { connectionId: 'local', threadId: id },
    projectId: 'proj_1',
    title: `T-${id}`,
    createdAt: 0,
    updatedAt: 1_000,
    pinned: false,
    archived: false,
    runtime: 'idle',
    ...overrides,
  };
}

function agent(id: string, overrides: Partial<SubagentInfo> = {}): SubagentInfo {
  return {
    agent_id: id, role: 'explore', status: 'running', mode: 'read-only',
    task_preview: 'task', depth: 0, max_turns: 10, turns_completed: 1,
    iterations: 1, tool_calls: 2, total_tokens: 100, started_at: 500, finished_at: 0,
    ...overrides,
  };
}

const projects = {
  proj_1: { name: 'Alpha', path: '/tmp/alpha' },
  proj_2: { name: 'Beta' },
};

describe('threadBoard', () => {
  it('classifies active and attention runtimes', () => {
    expect(isThreadActive(thread('t1', { runtime: 'running' }))).toBe(true);
    expect(isThreadActive(thread('t2', { runtime: 'waiting-approval' }))).toBe(true);
    expect(isThreadActive(thread('t3', { runtime: 'idle' }))).toBe(false);
    expect(threadNeedsAttention(thread('t4', { runtime: 'waiting-input' }))).toBe(true);
    expect(threadNeedsAttention(thread('t5', { runtime: 'error' }))).toBe(true);
    expect(threadNeedsAttention(thread('t6', { runtime: 'running' }))).toBe(false);
  });

  it('builds board rows for active threads only, newest first, with project labels', () => {
    const threads: Record<string, Thread> = {
      a: thread('a', { runtime: 'running', updatedAt: 1_000 }),
      b: thread('b', { runtime: 'waiting-approval', updatedAt: 3_000, projectId: 'proj_2' }),
      c: thread('c', { runtime: 'idle', updatedAt: 9_000 }),
    };
    const board = buildBoard(threads, projects);
    expect(board.map((r) => r.thread.ref.threadId)).toEqual(['b', 'a']);
    expect(board[0].projectName).toBe('Beta');
    expect(board[0].needsAttention).toBe(true);
    expect(board[1].projectPath).toBe('/tmp/alpha');
  });

  it('falls back to project id when the project is unknown', () => {
    const board = buildBoard({ x: thread('x', { runtime: 'running', projectId: 'gone' }) }, projects);
    expect(board[0].projectName).toBe('gone');
    expect(board[0].projectPath).toBe('');
  });

  it('sorts subagents running-first then newest', () => {
    const board = buildSubagentBoard([
      agent('old_done', { status: 'completed', started_at: 9_000 }),
      agent('new_run', { started_at: 8_000 }),
      agent('old_run', { started_at: 1_000 }),
    ]);
    expect(board.map((e) => e.agent.agent_id)).toEqual(['new_run', 'old_run', 'old_done']);
  });

  it('summarizes board state', () => {
    // 'error' alone is not an active runtime, so error threads surface on the
    // board only when paired with an active one (e.g. an errored turn slot).
    const board = buildBoard(
      {
        a: thread('a', { runtime: 'running' }),
        b: thread('b', { runtime: 'waiting-approval' }),
        c: thread('c', { runtime: 'waiting-input' }),
        d: thread('d', { runtime: 'idle' }),
      },
      projects,
    );
    expect(boardSummary(board, [])).toEqual({
      activeThreads: 1, waitingThreads: 2, errorThreads: 0, runningSubagents: 0,
    });
    const subs = buildSubagentBoard([agent('s1'), agent('s2', { status: 'failed' })]);
    expect(boardSummary(board, subs)).toEqual({
      activeThreads: 1, waitingThreads: 2, errorThreads: 0, runningSubagents: 1,
    });
  });

  it('filters board rows', () => {
    const board = buildBoard(
      {
        a: thread('a', { runtime: 'running' }),
        b: thread('b', { runtime: 'waiting-input' }),
      },
      projects,
    );
    expect(filterBoardRows(board, 'active').map((r) => r.thread.ref.threadId)).toEqual(['a']);
    expect(filterBoardRows(board, 'attention').map((r) => r.thread.ref.threadId)).toEqual(['b']);
    expect(filterBoardRows(board, 'all')).toHaveLength(2);
  });
});