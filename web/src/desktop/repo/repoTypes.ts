import type { Thread } from '../model/types';

export type GitDiffMode = 'working' | 'staged' | 'unstaged' | 'worktree';

export interface GitDiffResponse {
  cwd: string;
  branch: string;
  status: string;
  diff: string;
  mode: GitDiffMode;
  isWorktree: boolean;
  truncated: boolean;
}

export interface ParsedDiffLine {
  kind: 'hunk' | 'add' | 'del' | 'context' | 'meta';
  oldLine: number | null;
  newLine: number | null;
  text: string;
}

export interface ParsedDiffFile {
  path: string;
  oldPath: string;
  newPath: string;
  additions: number;
  deletions: number;
  lines: ParsedDiffLine[];
}

export interface InlineReviewComment {
  id: string;
  file: string;
  line: number;
  side: 'old' | 'new';
  codeLine: string;
  body: string;
}

export interface WorktreeInfo {
  name: string;
  branch: string;
  path: string;
  headCommit: string;
  baseRepo: string;
  isMain: boolean;
  isManaged: boolean;
  isDetached: boolean;
  isDirty: boolean;
  dirtyCount: number;
  aheadCount: number;
  behindCount: number;
}

export interface HandoffResponse {
  mode: 'to-worktree' | 'apply-to-main' | 'merge-to-main';
  carriedChanges?: boolean;
  thread?: Thread;
  worktree?: WorktreeInfo;
  ok?: boolean;
  dryRun?: boolean;
}

export interface CheckpointItem {
  index: number;
  label: string;
  file_count: number;
  history_len_before: number;
}

export interface CheckpointsResponse {
  threadId: string;
  workerActive: boolean;
  checkpoints: CheckpointItem[];
  total: number;
}

export interface RewindResponse {
  restored: number;
  summary: string;
  messageCount: number;
  turnCount?: number;
}

export interface TerminalInfo {
  terminalId: string;
  projectId: string;
  cwd: string;
  title: string;
  running: boolean;
  exitCode: number;
  createdAt: number;
}

export interface EditorInfo {
  id: string;
  label: string;
  binary: string;
  available: boolean;
}

export interface PrSummary {
  number: number;
  title: string;
  state: string;
  url: string;
  headRefName: string;
  baseRefName: string;
  author?: { login?: string };
  isDraft?: boolean;
  reviewDecision?: string;
  additions?: number;
  deletions?: number;
  changedFiles?: number;
}

export interface PrDetail extends PrSummary {
  body?: string;
  mergeable?: string;
  files?: Array<{ path: string; additions?: number; deletions?: number }>;
  reviews?: Array<{ author?: { login?: string }; state?: string; body?: string; submittedAt?: string }>;
  comments?: Array<{ author?: { login?: string }; body?: string; createdAt?: string }>;
}

export interface PrStatusResponse {
  available: boolean;
  authenticated: boolean;
  reason?: string;
  currentPr: PrSummary | null;
  pullRequests: PrSummary[];
}

export interface PrViewResponse {
  pr: PrDetail;
  diff: string;
  diffTruncated: boolean;
}

export type PrReviewEvent = 'approve' | 'comment' | 'request-changes';

export interface PrCheckoutResponse {
  ok: boolean;
  inWorktree: boolean;
  worktree?: WorktreeInfo;
  thread?: Thread;
}
