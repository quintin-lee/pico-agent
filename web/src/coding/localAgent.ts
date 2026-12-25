import { listen } from '@tauri-apps/api/event';
import { isTauri, tauriInvoke } from '../platform';
import type { ApprovalDecision } from './components/ApprovalCard';
import type {
  ApprovalPolicy,
  LocalAgentEvent,
  LocalAgentInitResult,
  LocalAgentStatus,
  SandboxMode,
} from './localAgentTypes';

export type * from './localAgentTypes';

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
