/**
 * Tool result analysis: turns a raw JSON result payload into a compact
 * display summary (error state, diff stats, check rows, web results).
 * Extracted from toolDisplay.ts to keep both units under the size threshold.
 */
import { clip, num, parseObj, str } from './toolDisplayCore';
import type { CheckResultRow, ToolResultAnalysis, WebSearchResultRow } from './toolDisplayCore';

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