import { api } from './client';

/**
 * Cloud ("server-side") automations API client.
 *
 * Backed by the serve routes under /api/ai/automations (see
 * src/interfaces/http/controllers/cloud_automation_controller.c). The server
 * owns all scheduling; the old browser-side ticker was removed and its
 * localStorage payloads are only read once by the migration prompt in
 * desktop/ext/RemoteAutomationsView.tsx.
 */

export type CloudScheduleKind = 'interval' | 'cron';

export interface CloudAutomation {
  id: string;
  user_id: number;
  name: string;
  prompt: string;
  schedule_kind: CloudScheduleKind;
  schedule_expr: string;
  /** IANA timezone for cron evaluation; "system" = server-local. */
  tz?: string;
  model?: string | null;
  provider?: string | null;
  enabled: boolean;
  last_run_at: number;
  next_run_at: number;
  created_at: number;
  updated_at: number;
}

export interface CloudAutomationRun {
  id: number;
  automation_id: string;
  session_id?: number | null;
  status: 'pending' | 'running' | 'done' | 'failed' | 'skipped';
  error?: string | null;
  started_at: number;
  finished_at?: number | null;
}

export interface CloudAutomationInput {
  name: string;
  prompt: string;
  schedule: { kind: CloudScheduleKind; expr: string; tz?: string };
  model?: string;
  provider?: string;
  enabled?: boolean;
}

export async function listCloudAutomations(): Promise<CloudAutomation[]> {
  const data = await api<{ items?: CloudAutomation[] }>('/api/ai/automations');
  return data.items ?? [];
}

export async function createCloudAutomation(
  input: CloudAutomationInput,
): Promise<{ id: string; next_run_at: number }> {
  return api('/api/ai/automations', {
    method: 'POST',
    body: JSON.stringify(input),
  });
}

export async function updateCloudAutomation(
  id: string,
  patch: Partial<CloudAutomationInput>,
): Promise<{ next_run_at: number }> {
  return api(`/api/ai/automations/${encodeURIComponent(id)}`, {
    method: 'PUT',
    body: JSON.stringify(patch),
  });
}

export async function deleteCloudAutomation(id: string): Promise<void> {
  await api(`/api/ai/automations/${encodeURIComponent(id)}`, { method: 'DELETE' });
}

export async function runCloudAutomationNow(id: string): Promise<void> {
  await api(`/api/ai/automations/${encodeURIComponent(id)}/run`, { method: 'POST' });
}

export async function listCloudAutomationRuns(
  id: string,
  limit = 20,
): Promise<CloudAutomationRun[]> {
  const data = await api<{ items?: CloudAutomationRun[] }>(
    `/api/ai/automations/${encodeURIComponent(id)}/runs?limit=${limit}`,
  );
  return data.items ?? [];
}