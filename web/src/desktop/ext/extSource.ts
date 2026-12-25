import { hostRpc } from '../sources/hostBridge';
import type {
  AutomationDef,
  ExecPolicyCheckResult,
  ExecPolicyRule,
  FeaturesMap,
  HooksListResponse,
  HostConfigRead,
  HostDoctorReport,
  McpServerStatus,
  MemoryEntry,
  ModelsListResponse,
  PluginInfo,
  ProactiveSuggestion,
  ReviewItem,
  RunRecord,
  SaveAutomationParams,
  SaveSkillParams,
  SaveThreadTemplateParams,
  SkillMeta,
  ThreadTemplate,
} from './extTypes';

export const extSource = {
  // Skills
  async listSkills(params?: { projectId?: string; threadId?: string }): Promise<SkillMeta[]> {
    const res = await hostRpc<{ skills?: SkillMeta[] }>('workspace/skills/list', params ?? {});
    return Array.isArray(res.skills) ? res.skills : [];
  },

  async readSkill(params: {
    name: string;
    projectId?: string;
    threadId?: string;
  }): Promise<{ skill: SkillMeta; content: string }> {
    return hostRpc<{ skill: SkillMeta; content: string }>('workspace/skills/read', params);
  },

  async saveSkill(params: SaveSkillParams): Promise<{ ok: boolean; skill: SkillMeta }> {
    return hostRpc<{ ok: boolean; skill: SkillMeta }>(
      'workspace/skills/save',
      params as unknown as Record<string, unknown>,
    );
  },

  async deleteSkill(params: {
    name: string;
    scope: 'user' | 'workspace';
    projectId?: string;
  }): Promise<void> {
    await hostRpc('workspace/skills/delete', params);
  },

  // Plugins
  async listPlugins(params?: { query?: string; category?: string }): Promise<PluginInfo[]> {
    const res = await hostRpc<{ plugins?: PluginInfo[] }>('workspace/plugins/list', params ?? {});
    return Array.isArray(res.plugins) ? res.plugins : [];
  },

  async installPlugin(params: {
    id?: string;
    sourcePath?: string;
  }): Promise<{ ok: boolean; plugin: PluginInfo }> {
    return hostRpc<{ ok: boolean; plugin: PluginInfo }>('workspace/plugins/install', params);
  },

  async togglePlugin(id: string, enabled: boolean): Promise<{ ok: boolean; plugin: PluginInfo }> {
    return hostRpc<{ ok: boolean; plugin: PluginInfo }>('workspace/plugins/toggle', {
      id,
      enabled,
    });
  },

  async uninstallPlugin(id: string): Promise<void> {
    await hostRpc('workspace/plugins/uninstall', { id });
  },

  // Config / Features / Hooks / Models / Doctor
  async readConfig(params?: { projectId?: string; threadId?: string }): Promise<HostConfigRead> {
    return hostRpc<HostConfigRead>('workspace/config/read', params ?? {});
  },

  async updateConfig(params: {
    projectId?: string;
    scope?: 'user' | 'workspace';
    updates: Record<string, unknown>;
  }): Promise<HostConfigRead> {
    return hostRpc<HostConfigRead>('workspace/config/update', params);
  },

  async setTrust(
    projectId: string,
    trusted: boolean,
  ): Promise<{ ok: boolean; trustLevel: string; restricted: boolean }> {
    return hostRpc<{ ok: boolean; trustLevel: string; restricted: boolean }>(
      'workspace/config/trust',
      { projectId, trusted },
    );
  },

  async updateFeature(params: {
    name: keyof FeaturesMap;
    enabled: boolean;
    projectId?: string;
    scope?: 'user' | 'workspace';
  }): Promise<{ ok: boolean; features: FeaturesMap }> {
    return hostRpc<{ ok: boolean; features: FeaturesMap }>('workspace/features/update', params);
  },

  async listHooks(projectId?: string): Promise<HooksListResponse> {
    return hostRpc<HooksListResponse>('workspace/hooks/list', projectId ? { projectId } : {});
  },

  async listModels(): Promise<ModelsListResponse> {
    return hostRpc<ModelsListResponse>('workspace/models/list', {});
  },

  async runDoctor(projectId?: string): Promise<HostDoctorReport> {
    return hostRpc<HostDoctorReport>('workspace/doctor/run', projectId ? { projectId } : {});
  },

  // ExecPolicy
  async listExecRules(projectId?: string): Promise<ExecPolicyRule[]> {
    const res = await hostRpc<{ rules?: ExecPolicyRule[] }>(
      'workspace/execPolicy/list',
      projectId ? { projectId } : {},
    );
    return Array.isArray(res.rules) ? res.rules : [];
  },

  async addExecRule(params: {
    projectId?: string;
    scope?: 'user' | 'workspace';
    prefix: string;
    action: 'allow' | 'prompt' | 'forbid';
  }): Promise<ExecPolicyRule[]> {
    const res = await hostRpc<{ rules?: ExecPolicyRule[] }>('workspace/execPolicy/add', params);
    return Array.isArray(res.rules) ? res.rules : [];
  },

  async removeExecRule(params: {
    projectId?: string;
    scope?: 'user' | 'workspace';
    prefix: string;
  }): Promise<ExecPolicyRule[]> {
    const res = await hostRpc<{ rules?: ExecPolicyRule[] }>('workspace/execPolicy/remove', params);
    return Array.isArray(res.rules) ? res.rules : [];
  },

  async checkExecPolicy(params: {
    projectId?: string;
    command: string;
    allowNetwork?: boolean;
  }): Promise<ExecPolicyCheckResult> {
    return hostRpc<ExecPolicyCheckResult>('workspace/execPolicy/check', params);
  },

  // MCP
  async listMcpServers(projectId?: string): Promise<McpServerStatus[]> {
    const res = await hostRpc<{ servers?: McpServerStatus[] }>(
      'workspace/mcp/list',
      projectId ? { projectId } : {},
    );
    return Array.isArray(res.servers) ? res.servers : [];
  },

  async addMcpServer(params: {
    name: string;
    transport: 'stdio' | 'http';
    command?: string;
    url?: string;
    args?: string[];
    timeoutMs?: number;
  }): Promise<McpServerStatus[]> {
    const res = await hostRpc<{ servers?: McpServerStatus[] }>('workspace/mcp/add', params);
    return Array.isArray(res.servers) ? res.servers : [];
  },

  async removeMcpServer(name: string): Promise<McpServerStatus[]> {
    const res = await hostRpc<{ servers?: McpServerStatus[] }>('workspace/mcp/remove', { name });
    return Array.isArray(res.servers) ? res.servers : [];
  },

  async toggleMcpServer(name: string, enabled: boolean): Promise<McpServerStatus[]> {
    const res = await hostRpc<{ servers?: McpServerStatus[] }>('workspace/mcp/toggle', {
      name,
      enabled,
    });
    return Array.isArray(res.servers) ? res.servers : [];
  },

  async testMcpServer(
    name: string,
    projectId?: string,
  ): Promise<{ ok: boolean; toolCount: number; error: string }> {
    return hostRpc<{ ok: boolean; toolCount: number; error: string }>('workspace/mcp/test', {
      name,
      projectId,
    });
  },

  async listMcpResources(server?: string, projectId?: string): Promise<Record<string, unknown>> {
    return hostRpc<Record<string, unknown>>('workspace/mcp/resources', { server, projectId });
  },

  async reloadMcp(): Promise<void> {
    await hostRpc('workspace/mcp/reload', {});
  },

  // Memories
  async listMemories(params?: {
    projectId?: string;
    threadId?: string;
    includeGlobal?: boolean;
  }): Promise<MemoryEntry[]> {
    const res = await hostRpc<{ memories?: MemoryEntry[] }>(
      'workspace/memories/list',
      params ?? {},
    );
    return Array.isArray(res.memories) ? res.memories : [];
  },

  async saveMemory(params: {
    projectId?: string;
    threadId?: string;
    scope: 'workspace' | 'global';
    category: string;
    content: string;
    pinned?: boolean;
  }): Promise<{ ok: boolean; id: string }> {
    return hostRpc<{ ok: boolean; id: string }>('workspace/memories/save', params);
  },

  async deleteMemory(id: string): Promise<void> {
    await hostRpc('workspace/memories/delete', { id });
  },

  async clearMemories(params?: {
    projectId?: string;
    threadId?: string;
    includeGlobal?: boolean;
  }): Promise<number> {
    const res = await hostRpc<{ removed?: number }>('workspace/memories/clear', params ?? {});
    return Number(res.removed ?? 0);
  },

  // Suggestions
  async getSuggestions(params?: {
    projectId?: string;
    threadId?: string;
  }): Promise<ProactiveSuggestion[]> {
    const res = await hostRpc<{ suggestions?: ProactiveSuggestion[] }>(
      'workspace/suggestions',
      params ?? {},
    );
    return Array.isArray(res.suggestions) ? res.suggestions : [];
  },

  // Automations (Phase 4)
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

  // Review queue (Phase 4)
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

  // Reusable threads (Phase 4)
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

export function formatSkillInsertion(skill: { name: string; defaultPrompt?: string }): string {
  const prompt = skill.defaultPrompt?.trim();
  if (prompt) return prompt.includes(`$${skill.name}`) ? prompt : `$${skill.name} ${prompt}`;
  return `$${skill.name} `;
}
