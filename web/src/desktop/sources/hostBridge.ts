import { invoke } from '@tauri-apps/api/core';
import { listen, type UnlistenFn } from '@tauri-apps/api/event';

export interface WorkspaceHostStatus {
  running: boolean;
  binary_path: string;
  home: string;
  warnings: string[];
}

export interface HostEventPayload {
  method: string;
  params?: Record<string, unknown>;
}

export async function hostStatus(): Promise<WorkspaceHostStatus> {
  return invoke<WorkspaceHostStatus>('workspace_host_status');
}

export async function hostStart(): Promise<Record<string, unknown>> {
  return invoke<Record<string, unknown>>('workspace_host_start');
}

export async function hostStop(): Promise<void> {
  return invoke<void>('workspace_host_stop');
}

export async function hostRpc<T = Record<string, unknown>>(
  method: string,
  params?: Record<string, unknown>,
): Promise<T> {
  return invoke<T>('workspace_host_rpc', { method, params: params ?? {} });
}

export async function listenHostEvents(
  handler: (event: HostEventPayload) => void,
): Promise<UnlistenFn> {
  return listen<HostEventPayload>('workspace-host-event', (ev) => {
    if (ev.payload && typeof ev.payload.method === 'string') {
      handler(ev.payload);
    }
  });
}
