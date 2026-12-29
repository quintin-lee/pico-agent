import { hostRpc } from '../sources/hostBridge';
import type {
  AutomationDef,
  ReviewItem,
  RunRecord,
  SaveAutomationParams,
  SaveThreadTemplateParams,
  ThreadTemplate,
} from './extTypes';

/** Thin host-RPC wrappers for the Phase 4 automation surface. */
export const automationSource = {
  async listAutomations(params?: { projectPath?: string }): Promise<AutomationDef[]> {
    const res = await hostRpc<{ automations?: AutomationDef[] }>(
      'workspace/automation/list',
      params ?? {},
    );
    return Array.isArray(res.automations) ? res.automations : [];
  },

  async saveAutomation(params: SaveAutomationParams): Promise<AutomationDef> {
    const res = await hostRpc<{ automation: AutomationDef }>(
      'workspace/automation/save',
      params as unknown as Record<string, unknown>,
    );
    return res.automation;
  },

  async removeAutomation(id: string): Promise<void> {
    await hostRpc('workspace/automation/remove', { id });
  },

  async runAutomationNow(id: string): Promise<{ runId: string; status: string }> {
    return hostRpc<{ runId: string; status: string }>('workspace/automation/runNow', { id });
  },

  async listAutomationRuns(params?: {
    automationId?: string;
    limit?: number;
  }): Promise<RunRecord[]> {
    const res = await hostRpc<{ runs?: RunRecord[] }>(
      'workspace/automation/runList',
      params ?? {},
    );
    return Array.isArray(res.runs) ? res.runs : [];
  },

  // Review queue
  async listReviews(params?: { status?: string }): Promise<ReviewItem[]> {
    const res = await hostRpc<{ items?: ReviewItem[] }>('workspace/review/list', params ?? {});
    return Array.isArray(res.items) ? res.items : [];
  },

  async resolveReview(
    id: string,
    action: 'approve' | 'reject' | 'skip',
  ): Promise<ReviewItem> {
    const res = await hostRpc<{ item: ReviewItem }>('workspace/review/resolve', { id, action });
    return res.item;
  },

  // Reusable threads
  async listThreadTemplates(): Promise<ThreadTemplate[]> {
    const res = await hostRpc<{ templates?: ThreadTemplate[] }>('workspace/threadTemplate/list', {});
    return Array.isArray(res.templates) ? res.templates : [];
  },

  async saveThreadTemplate(params: SaveThreadTemplateParams): Promise<ThreadTemplate> {
    const res = await hostRpc<{ template: ThreadTemplate }>(
      'workspace/threadTemplate/save',
      params as unknown as Record<string, unknown>,
    );
    return res.template;
  },

  async forkThreadTemplate(id: string, projectPath?: string): Promise<{ threadId: string }> {
    return hostRpc<{ threadId: string }>('workspace/threadTemplate/fork', {
      id,
      ...(projectPath ? { projectPath } : {}),
    });
  },
};