/**
 * Tool-call display formatting: argument summaries, result analysis, timing
 * and explore grouping. Pure functions shared by the timeline renderers.
 *
 * Split from the original single file: types + metadata table live in
 * toolDisplayCore.ts, result analysis in toolResultAnalysis.ts.
 */
import {
  clip, getToolMeta, num, parseObj, str,
  type ExploreCounts, type GroupedToolEntry, type ToolCallItem,
} from './toolDisplayCore';
import { analyzeToolResult } from './toolResultAnalysis';

/* Facade re-exports keep existing consumers (ToolCallList, shellExec) on a
 * single import path while the implementation lives in the two split units. */
export {
  getToolMeta,
  safeHttpUrl,
  type CheckResultRow,
  type ToolCallItem,
  type ToolResultAnalysis,
} from './toolDisplayCore';
export { analyzeToolResult } from './toolResultAnalysis';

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