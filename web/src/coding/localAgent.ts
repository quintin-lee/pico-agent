import { listen } from '@tauri-apps/api/event';
import { isTauri, tauriInvoke } from '../platform';
import type { ProviderModels } from '../api/types';
import type { ApprovalDecision } from './components/ApprovalCard';

export type SandboxMode = 'read-only' | 'workspace-write' | 'danger-full-access';
export type ApprovalPolicy = 'untrusted' | 'on-request' | 'on-failure' | 'never';
export type ReasoningEffort = 'auto' | 'minimal' | 'low' | 'medium' | 'high' | 'xhigh';
export type Personality = 'pragmatic' | 'friendly' | 'terse';

export interface FeatureFlags {
  web_search: boolean;
  hooks: boolean;
  mcp_pool: boolean;
  auto_compact: boolean;
  bell: boolean;
  thinking: boolean;
  subagents?: boolean;
  memories?: boolean;
}

export interface WorktreeInfo {
  name: string;
  branch: string;
  path: string;
  head_commit: string;
  base_repo: string;
  is_main: boolean;
  is_managed: boolean;
  is_detached: boolean;
  is_dirty: boolean;
  dirty_count: number;
  ahead_count: number;
  behind_count: number;
}

export interface LocalMemoryEntry {
  id: string;
  scope: 'workspace' | 'global';
  workspace_root?: string;
  category: string;
  content: string;
  pinned: boolean;
  updated_at: number;
}

export interface TurnDoneUsage {
  total_tokens: number;
  prompt_tokens?: number;
  completion_tokens?: number;
  cached_tokens?: number;
  reasoning_tokens?: number;
  cost_usd?: number;
  response_id?: string;
  last_prompt_tokens?: number;
  context_tokens?: number;
  context_window?: number;
  context_pct?: number;
  elapsed_ms?: number;
}

export type SubagentAutoMode = 'off' | 'auto' | 'aggressive';

export interface SubagentInfo {
  agent_id: string;
  role: string;
  status: 'running' | 'completed' | 'failed' | 'cancelled';
  mode: SandboxMode;
  task_preview: string;
  model?: string;
  current_tool?: string;
  depth: number;
  max_turns: number;
  turns_completed: number;
  iterations: number;
  tool_calls: number;
  total_tokens: number;
  error?: string;
  downgraded?: boolean;
  auto_routed_role?: boolean;
  started_at: number;
  finished_at: number;
}

export interface SubagentDef {
  name: string;
  source: string;
  mode: SandboxMode;
  description: string;
  when_to_use?: string;
  triggers?: string;
  auto_invoke?: boolean;
  tools?: string;
  model?: string;
  max_turns: number;
}

export interface SubagentLimits {
  max_concurrent: number;
  max_depth: number;
  default_max_turns: number;
  auto_mode?: SubagentAutoMode;
}

export interface SubagentListResult {
  agents: SubagentInfo[];
  defs: SubagentDef[];
  limits: SubagentLimits;
  auto_mode?: SubagentAutoMode;
}

export interface SubagentRouteResult {
  should_delegate: boolean;
  strategy: 'direct' | 'delegate_task' | 'spawn_parallel';
  confidence: number;
  recommended_role: string;
  secondary_role?: string;
  recommended_mode: SandboxMode;
  write_capable: boolean;
  fork_context: boolean;
  matched_signals?: string;
  reason: string;
  auto_mode: SubagentAutoMode;
}

export interface SubagentDetailResult {
  agent: SubagentInfo;
  summary: string;
  log: string;
}

export interface CheckpointInfo {
  index: number;
  label: string;
  file_count: number;
  history_len_before: number;
}

export interface McpServerInfo {
  name: string;
  transport: string;
  target: string;
  enabled: boolean;
  timeout_ms: number;
}

export interface ExecPolicyRule {
  prefix: string;
  action: 'allow' | 'prompt' | 'forbid';
  justification?: string;
}

export interface ExecPolicyCheckResult {
  command: string;
  decision: 'allow' | 'prompt' | 'forbid';
  needs_approval: boolean;
  matched_rule: string;
  safe_readonly: boolean;
  dangerous: boolean;
  chained: boolean;
  prefix_key: string;
  reason: string;
  justification?: string;
}

export interface UserInputOption {
  label: string;
  description?: string;
}

export interface UserInputQuestion {
  id: string;
  header: string;
  question: string;
  options?: UserInputOption[];
}

export interface UserInputRequestData {
  request_id: string;
  questions: UserInputQuestion[];
}

export interface McpResourceInfo {
  server: string;
  uri: string;
  name?: string;
  description?: string;
  mimeType?: string;
}

export interface PlanStep {
  step: string;
  status: 'pending' | 'in_progress' | 'completed';
}

export interface SessionMeta {
  id: string;
  title: string;
  message_count: number;
  updated_at: number;
  created_at?: number;
  total_tokens: number;
  git_branch?: string;
  git_commit?: string;
  forked_from?: string;
}

export interface BgProcessInfo {
  proc_id: string;
  pid: number;
  command: string;
  running: boolean;
  exit_code: number;
}

export interface SkillMeta {
  name: string;
  description: string;
  source: string;
  path: string;
}

export interface PromptMeta {
  name: string;
  description: string;
  argument_hint?: string;
  source: string;
  path: string;
}

export interface ConfigReadResult {
  profile?: string;
  provider?: string;
  model?: string;
  reasoning_effort?: string;
  service_tier?: string;
  model_reasoning_summary?: string;
  sandbox_mode: SandboxMode;
  approval_policy: ApprovalPolicy;
  web_search?: boolean;
  auto_compact_pct?: number;
  context_window?: number;
  env_policy?: string;
  trust_level?: string;
  sandbox_network_access?: boolean;
  project_doc_max_bytes?: number;
  model_verbosity?: string;
  history_persistence?: string;
  tui_mouse_scroll?: boolean;
  subagent_auto_mode?: SubagentAutoMode;
  add_dirs?: string[];
  instruction_files?: string[];
}

export interface DoctorReport {
  ok: boolean;
  workspace_root: string;
  bwrap_available: boolean;
  landlock_available?: boolean;
  landlock_abi?: number;
  sandbox_backend?: string;
  context_window?: number;
  trust_level: string;
  restricted: boolean;
  provider_ready: boolean;
  provider: string;
  model: string;
  provider_warning?: string;
  instruction_files: number;
  skills: number;
  prompts: number;
  mcp_servers: number;
  subagent_defs?: number;
  exec_policy_rules: number;
  hooks: number;
  sandbox_network_access: boolean;
}

export interface LocalAgentStatus {
  running: boolean;
  binary_path: string;
  cwd: string;
  sandbox_mode: string;
  approval_policy: string;
}

export interface LocalAgentInitResult {
  server: string;
  version: string;
  session_id?: string;
  workspace_root: string;
  sandbox_mode: SandboxMode;
  approval_policy: ApprovalPolicy;
  reasoning_effort?: ReasoningEffort;
  service_tier?: string;
  model_reasoning_summary?: string;
  personality?: Personality;
  web_search?: boolean;
  features?: FeatureFlags;
  context_window?: number;
  auto_compact_pct?: number;
  context_tokens?: number;
  context_pct?: number;
  trust_level?: string;
  bwrap_available?: boolean;
  landlock_available?: boolean;
  landlock_abi?: number;
  sandbox_backend?: string;
  git_branch?: string;
  git_status?: string;
  default_provider?: string;
  default_model?: string;
  providers?: ProviderModels[];
}

export interface CompactResult {
  compacted: boolean;
  blocked_by_hook?: boolean;
  block_reason?: string;
  trigger?: string;
  strategy?: string;
  message_count?: number;
  messages_before?: number;
  messages_compacted?: number;
  tokens_before?: number;
  tokens_after?: number;
  context_window?: number;
  context_pct?: number;
  used_llm?: boolean;
  summary?: string;
}

export interface LocalAgentEvent {
  method: string;
  params: Record<string, unknown>;
}

export async function localAgentStart(opts: {
  cwd?: string;
  sandbox?: SandboxMode;
  approval?: ApprovalPolicy;
}): Promise<LocalAgentInitResult> {
  if (!isTauri()) {
    throw new Error('Local Coding workspace is only available in the Tauri desktop app');
  }
  const res = await tauriInvoke<LocalAgentInitResult>('local_agent_start', {
    cwd: opts.cwd || null,
    sandbox: opts.sandbox || null,
    approval: opts.approval || null,
  });
  if (!res) {
    throw new Error('Failed to start the local pico-agent app-server');
  }
  return res;
}

export async function localAgentStop(): Promise<void> {
  await tauriInvoke<void>('local_agent_stop');
}

export async function localAgentStatus(): Promise<LocalAgentStatus | null> {
  return tauriInvoke<LocalAgentStatus>('local_agent_status');
}

export async function localAgentRpc<T = Record<string, unknown>>(
  method: string,
  params: Record<string, unknown> = {},
): Promise<T> {
  const res = await tauriInvoke<T>('local_agent_rpc', { method, params });
  if (res === null) {
    throw new Error(`RPC call failed: ${method}`);
  }
  return res;
}

export async function pickWorkspaceDir(): Promise<string | null> {
  return tauriInvoke<string | null>('pick_workspace_dir');
}

export async function respondLocalApproval(
  requestId: string,
  decision: ApprovalDecision,
  feedback = '',
): Promise<void> {
  await localAgentRpc('approval/respond', {
    request_id: requestId,
    decision,
    feedback,
  });
}

export async function respondLocalUserInput(
  requestId: string,
  answers: Record<string, string>,
  cancelled = false,
): Promise<void> {
  await localAgentRpc('input/respond', {
    request_id: requestId,
    answers,
    cancelled,
  });
}

export async function steerLocalTurn(message: string): Promise<void> {
  await localAgentRpc('turn/steer', { message });
}

export * from './appServerProtocol';
import type {
  ConfigBatchWriteParams,
  ConfigValueWriteParams,
  ConfigWriteResponse,
  FsCopyParams,
  FsCreateDirectoryParams,
  FsCreateUniqueDirectoryParams,
  FsCreateUniqueDirectoryResponse,
  FsGetMetadataParams,
  FsGetMetadataResponse,
  FsReadDirectoryParams,
  FsReadDirectoryResponse,
  FsReadFileParams,
  FsReadFileResponse,
  FsRemoveParams,
  FsUnwatchParams,
  FsWatchParams,
  FsWatchResponse,
  FsWriteFileParams,
  ListMcpServerStatusResponse,
  McpResourceReadParams,
  McpResourceReadResponse,
  McpServerElicitationAction,
  McpServerOauthLoginParams,
  McpServerOauthLoginResponse,
  McpServerToolCallParams,
  McpServerToolCallResponse,
  ThreadAttachmentAddParams,
  ThreadAttachmentAddResponse,
  ThreadAttachmentListParams,
  ThreadAttachmentListResponse,
  ThreadAttachmentOwnerListParams,
  ThreadAttachmentOwnerListResponse,
  ThreadAttachmentRemoveParams,
  ThreadGoalClearResponse,
  ThreadGoalGetResponse,
  ThreadGoalSetParams,
  ThreadSection,
  ThreadSectionCreateParams,
  ThreadSectionListResponse,
  ThreadSectionMoveParams,
  ThreadSectionUpdateParams,
} from './appServerProtocol';

export async function listenLocalAgentEvents(
  handler: (event: LocalAgentEvent) => void,
): Promise<() => void> {
  if (!isTauri()) return () => undefined;
  return listen<LocalAgentEvent>('local-agent-event', (e) => {
    if (e.payload && typeof e.payload.method === 'string') {
      handler(e.payload);
    }
  });
}

export async function localAgentRespond(
  id: string | number,
  result: Record<string, unknown> = {},
  error?: { code: number; message: string },
): Promise<void> {
  await tauriInvoke<void>('local_agent_respond', { id, result, error: error ?? null });
}

export const fsReadFile = (params: FsReadFileParams) =>
  localAgentRpc<FsReadFileResponse>('fs/readFile', { ...params });
export const fsWriteFile = (params: FsWriteFileParams) =>
  localAgentRpc<Record<string, never>>('fs/writeFile', { ...params });
export const fsReadDirectory = (params: FsReadDirectoryParams) =>
  localAgentRpc<FsReadDirectoryResponse>('fs/readDirectory', { ...params });
export const fsGetMetadata = (params: FsGetMetadataParams) =>
  localAgentRpc<FsGetMetadataResponse>('fs/getMetadata', { ...params });
export const fsCreateDirectory = (params: FsCreateDirectoryParams) =>
  localAgentRpc<Record<string, never>>('fs/createDirectory', { ...params });
export const fsCreateUniqueDirectory = (params: FsCreateUniqueDirectoryParams) =>
  localAgentRpc<FsCreateUniqueDirectoryResponse>('fs/createUniqueDirectory', { ...params });
export const fsRemove = (params: FsRemoveParams) =>
  localAgentRpc<Record<string, never>>('fs/remove', { ...params });
export const fsCopy = (params: FsCopyParams) =>
  localAgentRpc<Record<string, never>>('fs/copy', { ...params });
export const fsWatch = (params: FsWatchParams) =>
  localAgentRpc<FsWatchResponse>('fs/watch', { ...params });
export const fsUnwatch = (params: FsUnwatchParams) =>
  localAgentRpc<Record<string, never>>('fs/unwatch', { ...params });

export const configValueWrite = (params: ConfigValueWriteParams) =>
  localAgentRpc<ConfigWriteResponse>('config/value/write', { ...params });
export const configBatchWrite = (params: ConfigBatchWriteParams) =>
  localAgentRpc<ConfigWriteResponse>('config/batchWrite', { ...params });
export const configMcpReload = () =>
  localAgentRpc<{ reloaded: boolean }>('config/mcpServer/reload', {});

export const threadAttachmentAdd = (params: ThreadAttachmentAddParams) =>
  localAgentRpc<ThreadAttachmentAddResponse>('thread/attachment/add', { ...params });
export const threadAttachmentList = (params: ThreadAttachmentListParams) =>
  localAgentRpc<ThreadAttachmentListResponse>('thread/attachment/list', { ...params });
export const threadAttachmentRemove = (params: ThreadAttachmentRemoveParams) =>
  localAgentRpc<Record<string, never>>('thread/attachment/remove', { ...params });
export const threadAttachmentOwnerList = (params: ThreadAttachmentOwnerListParams) =>
  localAgentRpc<ThreadAttachmentOwnerListResponse>('thread/attachmentOwner/list', { ...params });

export const threadSectionList = (params: { cursor?: string | null; limit?: number | null } = {}) =>
  localAgentRpc<ThreadSectionListResponse>('threadSection/list', { ...params });
export const threadSectionCreate = (params: ThreadSectionCreateParams) =>
  localAgentRpc<{ section: ThreadSection }>('threadSection/create', { ...params });
export const threadSectionUpdate = (params: ThreadSectionUpdateParams) =>
  localAgentRpc<{ section: ThreadSection }>('threadSection/update', { ...params });
export const threadSectionDelete = (sectionId: string) =>
  localAgentRpc<Record<string, never>>('threadSection/delete', { sectionId });
export const threadSectionMove = (params: ThreadSectionMoveParams) =>
  localAgentRpc<Record<string, never>>('thread/section/move', { ...params });

export const threadGoalGet = (threadId: string) =>
  localAgentRpc<ThreadGoalGetResponse>('thread/goal/get', { threadId });
export const threadGoalSet = (params: ThreadGoalSetParams) =>
  localAgentRpc<{ goal: NonNullable<ThreadGoalGetResponse['goal']> }>('thread/goal/set', { ...params });
export const threadGoalClear = (threadId: string) =>
  localAgentRpc<ThreadGoalClearResponse>('thread/goal/clear', { threadId });

export const mcpServerStatusList = () =>
  localAgentRpc<ListMcpServerStatusResponse>('mcpServerStatus/list', {});
export const mcpServerToolCall = (params: McpServerToolCallParams) =>
  localAgentRpc<McpServerToolCallResponse>('mcpServer/tool/call', { ...params });
export const mcpServerResourceRead = (params: McpResourceReadParams) =>
  localAgentRpc<McpResourceReadResponse>('mcpServer/resource/read', { ...params });
export const mcpServerOauthLogin = (params: McpServerOauthLoginParams) =>
  localAgentRpc<McpServerOauthLoginResponse>('mcpServer/oauth/login', { ...params });
export const respondElicitation = (
  requestId: string,
  action: McpServerElicitationAction,
  content?: Record<string, unknown>,
) => localAgentRpc<{ ok: boolean }>('elicitation/respond', { request_id: requestId, action, content });
