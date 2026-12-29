import { hostRpc } from '../sources/hostBridge';
import type { McpServerStatus } from './extTypes';

/** Thin host-RPC wrappers for MCP server management. */
export const mcpSource = {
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
};