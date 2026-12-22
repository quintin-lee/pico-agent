import { listen } from '@tauri-apps/api/event';
import { isTauri, tauriInvoke } from '../platform';
import type { ProviderModels } from '../api/types';
import type { ApprovalDecision } from './ApprovalCard';

export type SandboxMode = 'read-only' | 'workspace-write' | 'danger-full-access';
export type ApprovalPolicy = 'untrusted' | 'on-request' | 'on-failure' | 'never';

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
  workspace_root: string;
  sandbox_mode: SandboxMode;
  approval_policy: ApprovalPolicy;
  bwrap_available?: boolean;
  git_branch?: string;
  git_status?: string;
  default_provider?: string;
  default_model?: string;
  providers?: ProviderModels[];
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
    throw new Error('本地 Coding 工作台仅在 Tauri 桌面端可用');
  }
  const res = await tauriInvoke<LocalAgentInitResult>('local_agent_start', {
    cwd: opts.cwd || null,
    sandbox: opts.sandbox || null,
    approval: opts.approval || null,
  });
  if (!res) {
    throw new Error('启动本地 pico-agent app-server 失败');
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
    throw new Error(`RPC 调用失败: ${method}`);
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
