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

const TOOL_VERBS: Record<string, { verb: string; category: ToolCategory }> = {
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

function parseObj(raw?: string): Record<string, unknown> | null {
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

const str = (o: Record<string, unknown>, k: string) =>
  typeof o[k] === 'string' ? (o[k] as string) : '';
const num = (o: Record<string, unknown>, k: string) =>
  typeof o[k] === 'number' && Number.isFinite(o[k]) ? (o[k] as number) : undefined;
const clip = (s: string, n = 72) => {
  const c = s.replace(/\s+/g, ' ').trim();
  return c.length > n ? `${c.slice(0, n - 1)}…` : c;
};
export const safeHttpUrl = (u: string) => /^https?:\/\//i.test(u.trim());

export function formatDurationMs(ms?: number): string {
  if (ms === undefined || !Number.isFinite(ms) || ms < 0) return '';
  if (ms < 1000) return `${Math.round(ms)}ms`;
  if (ms < 60000) return `${(ms / 1000).toFixed(1)}s`;
  const sec = Math.floor(ms / 1000);
  return `${Math.floor(sec / 60)}m${String(sec % 60).padStart(2, '0')}s`;
}

const toolTimings = new Map<string, { start: number; end?: number; explicit?: number }>();
const MAX_TOOL_TIMINGS = 500;

export function recordToolTiming(id: string, status: 'running' | 'done' | undefined, resultDurationMs?: number): number | undefined {
  if (!id) return resultDurationMs;
  const now = Date.now();
  let rec = toolTimings.get(id);
  if (!rec) {
    if (toolTimings.size >= MAX_TOOL_TIMINGS) {
      const oldest = toolTimings.keys().next().value;
      if (oldest !== undefined) toolTimings.delete(oldest);
    }
    rec = { start: now, end: status === 'running' ? undefined : now, explicit: resultDurationMs };
    toolTimings.set(id, rec);
  }
  if (resultDurationMs !== undefined) rec.explicit = resultDurationMs;
  if (status !== 'running' && rec.end === undefined) rec.end = now;
  if (rec.explicit !== undefined) return rec.explicit;
  if (status === 'running') return now - rec.start;
  return undefined;
}

export function formatToolArgsSummary(name: string, rawArgs?: string): string {
  const o = parseObj(rawArgs);
  if (!o) return '';
  if (name === 'read_file') {
    const p = str(o, 'path');
    const sl = num(o, 'start_line'), el = num(o, 'end_line');
    return sl && el && el >= sl ? `${p}:${sl}-${el}` : sl ? `${p}:${sl}+` : p;
  }
  if (name === 'list_dir') return str(o, 'path') || '.';
  if (name === 'find_files') {
    const pat = clip(str(o, 'pattern') || '*', 48), p = str(o, 'path');
    return p && p !== '.' ? `"${pat}" in ${p}` : `"${pat}"`;
  }
  if (name === 'search_files') {
    const pat = clip(str(o, 'pattern'), 48), p = str(o, 'path') || '.';
    return `"${pat}" in ${p}`;
  }
  if (name === 'file_outline') {
    const ps = Array.isArray(o.paths) ? o.paths.filter((x): x is string => typeof x === 'string') : [];
    return ps.length === 1 ? ps[0] : ps.length > 1 ? `${ps[0]} +${ps.length - 1} more` : str(o, 'path');
  }
  if (name === 'apply_patch' || name === 'view_image') return str(o, 'path');
  if (name === 'shell_exec' || name === 'shell_command' || name === 'exec_command' || name === 'shell_start') {
    const cmd = str(o, 'command') || str(o, 'cmd');
    return cmd ? `${name === 'shell_start' ? 'bg$ ' : '$ '}${clip(cmd, 80)}` : '';
  }
  if (name === 'run_checks') {
    const cs = Array.isArray(o.commands) ? o.commands : [];
    if (cs.length === 0 || cs.length > 3) return `${cs.length} checks`;
    return cs.map((c) => (c && typeof c === 'object' ? clip(str(c as Record<string, unknown>, 'name') || str(c as Record<string, unknown>, 'command') || 'check', 24) : 'check')).join(', ');
  }
  if (name === 'web_search') return `"${clip(str(o, 'query'), 64)}"`;
  if (name === 'fetch_webpage') return clip(str(o, 'url'), 72);
  if (name === 'delegate_task' || name === 'spawn_agent') {
    const role = str(o, 'role') || 'default', task = clip(str(o, 'task'), 60);
    return `[${role}]${task ? ` ${task}` : ''}`;
  }
  if (name === 'update_plan') {
    const arr = Array.isArray(o.plan) ? o.plan : [];
    const done = arr.filter((s) => s && (s as Record<string, unknown>).status === 'completed').length;
    const act = arr.find((s) => s && (s as Record<string, unknown>).status === 'in_progress') as Record<string, unknown> | undefined;
    return act && typeof act.step === 'string' ? `${done}/${arr.length} · ${clip(act.step, 48)}` : `${done}/${arr.length}`;
  }
  for (const k of ['path', 'file_path', 'command', 'pattern', 'query', 'task', 'url', 'uri', 'id', 'agent_id', 'content']) {
    const v = str(o, k);
    if (v) return clip(v, 64);
  }
  return '';
}

export function analyzeToolResult(name: string, rawResult?: string): ToolResultAnalysis {
  if (!rawResult) return { isError: false, summary: '' };
  const o = parseObj(rawResult);
  if (!o) return { isError: false, summary: `${rawResult.length} B` };
  const dur = num(o, 'duration_ms');
  const errS = str(o, 'error');
  if (errS) {
    const extra = str(o, 'reason') || str(o, 'feedback') || str(o, 'message');
    const msg = extra ? `${errS}: ${extra}` : errS;
    return { isError: true, summary: clip(msg, 56), errorMessage: msg, durationMs: dur };
  }
  const explicitFail = o.ok === false || o.is_error === true;
  if (name === 'read_file') {
    return { isError: explicitFail, summary: `${num(o, 'start_line') ?? 1}-${num(o, 'end_line') ?? 0} of ${num(o, 'total_lines') ?? 0}`, durationMs: dur };
  }
  if (name === 'list_dir') return { isError: explicitFail, summary: `${Array.isArray(o.entries) ? o.entries.length : 0} entries`, durationMs: dur };
  if (name === 'find_files') return { isError: explicitFail, summary: `${Array.isArray(o.files) ? o.files.length : 0} files`, durationMs: dur };
  if (name === 'search_files') return { isError: explicitFail, summary: `${Array.isArray(o.matches) ? o.matches.length : 0} matches`, durationMs: dur };
  if (name === 'apply_patch') {
    const add = num(o, 'lines_added') ?? 0, rem = num(o, 'lines_removed') ?? 0;
    return { isError: explicitFail, summary: o.deleted ? 'deleted' : `+${add} -${rem}`, diffStats: o.deleted ? undefined : { added: add, removed: rem }, durationMs: dur };
  }
  if (name === 'run_checks') {
    const p = num(o, 'passed') ?? 0, f = num(o, 'failed') ?? 0, sk = num(o, 'skipped') ?? 0;
    const rawList = Array.isArray(o.results) ? o.results : [];
    const checks: CheckResultRow[] = rawList.filter((r): r is Record<string, unknown> => Boolean(r && typeof r === 'object')).map((r) => ({
      name: str(r, 'name') || 'check',
      passed: r.passed === true,
      skipped: r.skipped === true,
      timedOut: r.timed_out === true,
      cancelled: r.cancelled === true,
      exitCode: num(r, 'exit_code'),
      durationMs: num(r, 'duration_ms'),
      output: str(r, 'stderr') || str(r, 'stdout') || undefined,
    }));
    const bad = explicitFail || f > 0 || o.cancelled === true;
    return { isError: bad, summary: `${p} pass${f > 0 ? `, ${f} fail` : ''}${sk > 0 ? `, ${sk} skip` : ''}`, checks, durationMs: dur };
  }
  if (name === 'shell_exec' || name === 'shell_command') {
    const ec = num(o, 'exit_code') ?? 0, to = o.timed_out === true, cn = o.cancelled === true;
    const bad = explicitFail || to || cn || ec !== 0;
    const msg = `exit ${ec}${to ? ' (timed out)' : ''}${cn ? ' (cancelled)' : ''}`;
    return { isError: bad, summary: msg, errorMessage: bad ? (str(o, 'stderr') || msg) : undefined, durationMs: dur };
  }
  if (name === 'web_search') {
    const list = Array.isArray(o.results) ? o.results : [];
    const webResults: WebSearchResultRow[] = list.filter((r): r is Record<string, unknown> => Boolean(r && typeof r === 'object')).map((r) => ({
      title: str(r, 'title') || str(r, 'url') || '(untitled)',
      url: str(r, 'url'),
      snippet: str(r, 'snippet') || undefined,
    }));
    return { isError: explicitFail, summary: `${webResults.length} results`, webResults, durationMs: dur };
  }
  if (name === 'fetch_webpage') return { isError: explicitFail, summary: `${str(o, 'content').length} chars`, durationMs: dur };
  if (explicitFail) {
    const msg = str(o, 'message') || str(o, 'reason') || 'Tool failed';
    return { isError: true, summary: clip(msg, 56), errorMessage: msg, durationMs: dur };
  }
  return { isError: false, summary: '', durationMs: dur };
}

export function formatExploreSummary(c: ExploreCounts, runningCount: number): string {
  const parts: string[] = [];
  if (c.read) parts.push(`${c.read} ${c.read === 1 ? 'read' : 'reads'}`);
  if (c.list) parts.push(`${c.list} ${c.list === 1 ? 'list' : 'lists'}`);
  if (c.search) parts.push(`${c.search} ${c.search === 1 ? 'search' : 'searches'}`);
  if (c.find) parts.push(`${c.find} ${c.find === 1 ? 'find' : 'finds'}`);
  if (c.outline) parts.push(`${c.outline} ${c.outline === 1 ? 'outline' : 'outlines'}`);
  const verb = runningCount > 0 ? 'Exploring' : 'Explored';
  return `${verb} ${parts.join(', ')}${runningCount > 0 ? `… (${runningCount} running)` : ''}`;
}

export function groupToolCalls<T extends ToolCallItem>(tools: T[]): GroupedToolEntry<T>[] {
  const enriched = tools.map((item) => ({ item, analysis: analyzeToolResult(item.name, item.result) }));
  const out: GroupedToolEntry<T>[] = [];
  let i = 0;
  while (i < enriched.length) {
    const cur = enriched[i];
    if (!cur.analysis.isError && getToolMeta(cur.item.name).category === 'explore') {
      let j = i + 1;
      while (j < enriched.length && !enriched[j].analysis.isError && getToolMeta(enriched[j].item.name).category === 'explore') j += 1;
      if (j - i >= 2) {
        const counts: ExploreCounts = { read: 0, list: 0, search: 0, find: 0, outline: 0 };
        let runningCount = 0, totalMs = 0, hasDur = false;
        let activeItem: T | undefined;
        const slice = enriched.slice(i, j);
        for (const e of slice) {
          if (e.item.name === 'read_file') counts.read += 1;
          else if (e.item.name === 'list_dir') counts.list += 1;
          else if (e.item.name === 'find_files') counts.find += 1;
          else if (e.item.name === 'file_outline') counts.outline += 1;
          else counts.search += 1;
          if (e.item.status === 'running') { runningCount += 1; activeItem = e.item; }
          if (e.analysis.durationMs !== undefined) { totalMs += e.analysis.durationMs; hasDur = true; }
        }
        out.push({ kind: 'explore-group', id: `grp-${cur.item.id}`, items: slice, counts, runningCount, activeItem, totalDurationMs: hasDur ? totalMs : undefined });
        i = j;
        continue;
      }
    }
    out.push({ kind: 'single', item: cur.item, analysis: cur.analysis });
    i += 1;
  }
  return out;
}
