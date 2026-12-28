export interface ToolCallItem {
  id: string;
  name: string;
  arguments: string;
  result?: string;
  output?: string;
  diff?: string;
  diffPath?: string;
  status?: 'running' | 'done';
}

export type ToolCategory =
  | 'explore' | 'edit' | 'exec' | 'check' | 'web'
  | 'agent' | 'plan' | 'memory' | 'mcp' | 'other';

export interface CheckResultRow {
  name: string;
  passed: boolean;
  skipped?: boolean;
  timedOut?: boolean;
  cancelled?: boolean;
  exitCode?: number;
  durationMs?: number;
  output?: string;
}

export interface WebSearchResultRow {
  title: string;
  url: string;
  snippet?: string;
}

export interface ToolResultAnalysis {
  isError: boolean;
  summary: string;
  diffStats?: { added: number; removed: number };
  checks?: CheckResultRow[];
  webResults?: WebSearchResultRow[];
  errorMessage?: string;
  durationMs?: number;
}

export interface ExploreCounts {
  read: number; list: number; search: number; find: number; outline: number;
}

export type GroupedToolEntry<T extends ToolCallItem> =
  | { kind: 'single'; item: T; analysis: ToolResultAnalysis }
  | {
      kind: 'explore-group';
      id: string;
      items: Array<{ item: T; analysis: ToolResultAnalysis }>;
      counts: ExploreCounts;
      runningCount: number;
      activeItem?: T;
      totalDurationMs?: number;
    };

/**
 * Tool metadata table (display verb + category per tool name). Extracted so
 * the taxonomy can grow without touching the formatting logic.
 */
export const TOOL_VERBS: Record<string, { verb: string; category: ToolCategory }> = {
  read_file: { verb: 'Read', category: 'explore' },
  list_dir: { verb: 'List', category: 'explore' },
  search_files: { verb: 'Search', category: 'explore' },
  find_files: { verb: 'Find', category: 'explore' },
  file_outline: { verb: 'Outline', category: 'explore' },
  apply_patch: { verb: 'Edit', category: 'edit' },
  shell_exec: { verb: 'Bash', category: 'exec' },
  shell_command: { verb: 'Bash', category: 'exec' },
  exec_command: { verb: 'Bash', category: 'exec' },
  shell_start: { verb: 'Bash (bg)', category: 'exec' },
  shell_poll: { verb: 'Terminal', category: 'exec' },
  write_stdin: { verb: 'Terminal', category: 'exec' },
  shell_stop: { verb: 'Stop', category: 'exec' },
  '!shell': { verb: 'Shell', category: 'exec' },
  run_checks: { verb: 'Checks', category: 'check' },
  view_image: { verb: 'Image', category: 'other' },
  web_search: { verb: 'WebSearch', category: 'web' },
  fetch_webpage: { verb: 'Fetch', category: 'web' },
  update_plan: { verb: 'Plan', category: 'plan' },
  request_user_input: { verb: 'AskUser', category: 'plan' },
  delegate_task: { verb: 'Agent', category: 'agent' },
  spawn_agent: { verb: 'Agent', category: 'agent' },
  send_to_agent: { verb: 'SendAgent', category: 'agent' },
  send_input: { verb: 'SendAgent', category: 'agent' },
  wait_agent: { verb: 'WaitAgent', category: 'agent' },
  wait: { verb: 'WaitAgent', category: 'agent' },
  resume_agent: { verb: 'ResumeAgent', category: 'agent' },
  list_agents: { verb: 'Agents', category: 'agent' },
  close_agent: { verb: 'CloseAgent', category: 'agent' },
  spawn_agents_on_csv: { verb: 'BatchAgents', category: 'agent' },
  save_memory: { verb: 'SaveMemory', category: 'memory' },
  list_memories: { verb: 'Memories', category: 'memory' },
  forget_memory: { verb: 'ForgetMemory', category: 'memory' },
  list_mcp_resources: { verb: 'MCP List', category: 'mcp' },
  list_mcp_resource_templates: { verb: 'MCP List', category: 'mcp' },
  read_mcp_resource: { verb: 'MCP Read', category: 'mcp' },
};

export function getToolMeta(name: string): { verb: string; category: ToolCategory } {
  const mapped = TOOL_VERBS[name];
  if (mapped) return mapped;
  if (name.startsWith('mcp__')) {
    const rest = name.slice(5);
    const idx = rest.indexOf('__');
    if (idx > 0 && idx + 2 < rest.length) {
      return { verb: `MCP ${rest.slice(0, idx)}/${rest.slice(idx + 2)}`, category: 'mcp' };
    }
    return { verb: name, category: 'mcp' };
  }
  return { verb: name || 'Tool', category: 'other' };
}

export function parseObj(raw?: string): Record<string, unknown> | null {
  if (!raw) return null;
  const t = raw.trim();
  if (!t || t[0] !== '{') return null;
  try {
    const v = JSON.parse(t);
    return v && typeof v === 'object' && !Array.isArray(v) ? (v as Record<string, unknown>) : null;
  } catch {
    return null;
  }
}

export const str = (o: Record<string, unknown>, k: string) =>
  typeof o[k] === 'string' ? (o[k] as string) : '';
export const num = (o: Record<string, unknown>, k: string) =>
  typeof o[k] === 'number' && Number.isFinite(o[k]) ? (o[k] as number) : undefined;
export const clip = (s: string, n = 72) => {
  const c = s.replace(/\s+/g, ' ').trim();
  return c.length > n ? `${c.slice(0, n - 1)}…` : c;
};
export const safeHttpUrl = (u: string) => /^https?:\/\//i.test(u.trim());