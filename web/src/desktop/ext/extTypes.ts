import type { PersonalityMode } from '../model/types';

export type { PersonalityMode };

export interface SkillMeta {
  name: string;
  description: string;
  displayName: string;
  shortDescription: string;
  defaultPrompt: string;
  allowImplicitInvocation: boolean;
  path: string;
  source: 'workspace' | 'user' | string;
  editable: boolean;
}

export interface SaveSkillParams {
  name: string;
  scope: 'user' | 'workspace';
  projectId?: string;
  description?: string;
  content: string;
  displayName?: string;
  shortDescription?: string;
  defaultPrompt?: string;
  allowImplicitInvocation?: boolean;
}

export interface PluginInfo {
  id: string;
  name: string;
  version: string;
  category: string;
  description: string;
  author: string;
  source: 'builtin' | 'local';
  installed: boolean;
  enabled: boolean;
  installedAt?: number;
  skills: string[];
  sourcePath?: string;
}

export interface FeaturesMap {
  web_search: boolean;
  hooks: boolean;
  mcp_pool: boolean;
  mcp_lazy_startup: boolean;
  lsp: boolean;
  auto_compact: boolean;
  bell: boolean;
  thinking: boolean;
  subagents: boolean;
  memories: boolean;
}

export interface ConfigLayer {
  type: string;
  path: string;
}

export interface HostConfigRead {
  workspaceRoot: string;
  hasProject: boolean;
  profile: string;
  provider: string;
  model: string;
  reasoningEffort: string;
  serviceTier: string;
  modelReasoningSummary: string;
  personality: PersonalityMode;
  modelVerbosity: string;
  sandboxMode: string;
  approvalPolicy: string;
  sandboxBackend: string;
  bwrapAvailable: boolean;
  landlockAvailable: boolean;
  landlockAbi: number;
  sandboxNetworkAccess: boolean;
  trustLevel: string;
  restricted: boolean;
  webSearch: boolean;
  autoCompactPct: number;
  autoContinue: boolean;
  maxSegments: number;
  taskTimeoutSec: number;
  taskTokenBudget: number;
  taskCostBudgetUsd: number;
  subagentAutoMode: string;
  features: FeaturesMap;
  instructionFiles: string[];
  hooksCount: number;
  requirements: Record<string, unknown> | null;
  layers: ConfigLayer[];
}

export interface HooksEvents {
  pre_tool_use: string[];
  pre_tool_matchers: string[];
  post_tool_use: string[];
  post_tool_matchers: string[];
  stop: string[];
  pre_compact: string[];
  post_compact: string[];
  session_start: string[];
  session_end: string[];
  user_prompt_submit: string[];
  subagent_start: string[];
  subagent_start_matchers: string[];
  subagent_stop: string[];
  subagent_stop_matchers: string[];
  permission_request: string[];
  permission_request_matchers: string[];
  notification: string[];
  notification_matchers: string[];
  elicitation: string[];
  elicitation_matchers: string[];
}

export interface HooksListResponse {
  enabled: boolean;
  totalCount: number;
  events: HooksEvents;
}

export interface ModelProviderGroup {
  providerId: string;
  providerName: string;
  models: string[];
}

export interface ModelItem {
  provider: string;
  model: string;
  contextWindow: number;
}

export interface ModelsListResponse {
  defaultProvider: string;
  defaultModel: string;
  providers: ModelProviderGroup[];
  models: ModelItem[];
}

export interface HostDoctorReport {
  ok: boolean;
  workspaceRoot: string;
  providerReady: boolean;
  provider: string;
  model: string;
  providerWarning: string;
  bwrapAvailable: boolean;
  landlockAvailable: boolean;
  landlockAbi: number;
  sandboxBackend: string;
  contextWindow: number;
  trustLevel: string;
  restricted: boolean;
  sandboxNetworkAccess: boolean;
  instructionFiles: number;
  skills: number;
  prompts: number;
  mcpServers: number;
  subagentDefs: number;
  execPolicyRules: number;
  hooks: number;
}

export interface McpServerStatus {
  name: string;
  transport: string;
  target: string;
  enabled: boolean;
  lazyStartup: boolean;
  timeoutMs: number;
  startupState: string;
  authStatus: string;
  toolCount: number;
  resourceCount: number;
  lastError: string;
}

export interface ExecPolicyRule {
  prefix: string;
  action: 'allow' | 'prompt' | 'forbid';
  justification?: string;
}

export interface ExecPolicyCheckResult {
  command: string;
  decision: 'allow' | 'prompt' | 'forbid';
  needsApproval: boolean;
  matchedRule: string;
  safeReadonly: boolean;
  dangerous: boolean;
  chained: boolean;
  prefixKey: string;
  reason: string;
  justification: string;
}

export interface MemoryEntry {
  id: string;
  scope: 'workspace' | 'global';
  workspaceRoot: string;
  category: string;
  content: string;
  pinned: boolean;
  createdAt: number;
  updatedAt: number;
}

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

export interface ProactiveSuggestion {
  id: string;
  kind: 'action' | 'prompt' | 'skill';
  title: string;
  subtitle: string;
  action?: string;
  prompt?: string;
  skillName?: string;
}
