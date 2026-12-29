export interface Schedule {
  kind: 'cron' | 'interval' | 'once';
  expr: string;
  tz?: string;
}

export interface WorktreeSpec {
  mode: 'project' | 'dedicated';
  name?: string;
  autoCleanup?: boolean;
}

export interface AutomationDef {
  id: string;
  name: string;
  projectPath: string;
  schedule: Schedule;
  prompt: string;
  skills: string[];
  threadTemplateId: string;
  worktree: WorktreeSpec;
  model: string;
  enabled: boolean;
  nextRunMs: number;
  lastRunMs: number;
}

export interface SaveAutomationParams {
  id?: string;
  name: string;
  projectPath: string;
  schedule: Schedule;
  prompt?: string;
  skills?: string[];
  threadTemplateId?: string;
  worktree?: WorktreeSpec;
  model?: string;
  enabled?: boolean;
}

export interface RunRecord {
  id: string;
  automationId: string;
  startedMs: number;
  finishedMs: number;
  status: 'pending' | 'running' | 'done' | 'failed' | 'skipped' | 'cancelled' | string;
  threadId: string;
  worktree: { name: string; removed: boolean };
  summary: string;
  error: string;
}

export interface ReviewItem {
  id: string;
  automationId: string;
  runId: string;
  threadId: string;
  title: string;
  content: string;
  createdMs: number;
  status: 'pending' | 'approved' | 'rejected' | 'skipped' | string;
  resolvedMs: number;
}

export interface ThreadTemplate {
  id: string;
  name: string;
  projectPath: string;
  systemPrompt: string;
  firstPrompt: string;
  worktree: WorktreeSpec;
  model: string;
  createdAtMs: number;
}

export interface SaveThreadTemplateParams {
  id?: string;
  name: string;
  projectPath: string;
  systemPrompt?: string;
  firstPrompt?: string;
  worktree?: WorktreeSpec;
  model?: string;
}

export interface AutomationHeartbeat {
  nowMs: number;
  dueCount: number;
  runningCount: number;
}