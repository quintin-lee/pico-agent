import { hostRpc } from '../sources/hostBridge';
import { mcpSource } from './mcpSource';
import type {
  ExecPolicyCheckResult,
  ExecPolicyRule,
  FeaturesMap,
  HooksListResponse,
  HostConfigRead,
  HostDoctorReport,
  MemoryEntry,
  ModelsListResponse,
  PluginInfo,
  ProactiveSuggestion,
  SaveSkillParams,
  SkillMeta,
} from './extTypes';

/** Thin host-RPC wrappers for the workbench settings surface. */
export const workbenchSource = {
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

  // MCP (delegated to mcpSource to keep this unit under the size threshold)
  listMcpServers: mcpSource.listMcpServers,
  addMcpServer: mcpSource.addMcpServer,
  removeMcpServer: mcpSource.removeMcpServer,
  toggleMcpServer: mcpSource.toggleMcpServer,
  testMcpServer: mcpSource.testMcpServer,
  listMcpResources: mcpSource.listMcpResources,
  reloadMcp: mcpSource.reloadMcp,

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
};