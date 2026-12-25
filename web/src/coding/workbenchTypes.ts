import type { PlanStep } from './localAgent';

export interface CodingToolItem {
  id: string;
  name: string;
  arguments: string;
  output: string;
  diff?: string;
  diffPath?: string;
  result?: string;
  status: 'running' | 'done';
}

export interface WorkbenchMsg {
  key: string;
  role: 'user' | 'assistant' | 'compact' | 'system';
  content: string;
  thinking: string;
  tools: CodingToolItem[];
  streaming?: boolean;
  compactMeta?: {
    trigger: string;
    strategy: string;
    messagesCompacted: number;
    tokensBefore: number;
    tokensAfter: number;
  };
}

export type SideDrawer =
  | 'none'
  | 'diff'
  | 'sessions'
  | 'processes'
  | 'checkpoints'
  | 'policy'
  | 'subagents';

export type ToastFn = (type: 'info' | 'success' | 'error', text: string) => void;

export interface WorkbenchProps {
  onBackToCloud?: () => void;
  onToast: ToastFn;
}

export interface SubagentEventSignal {
  agentId: string;
  seq: number;
}

let seq = 1;
export const nextKey = (p: string) => `${p}-${seq++}`;

const TOOL_SUMMARY_KEYS = ['path', 'file_path', 'command', 'pattern', 'query', 'task', 'url', 'role'];

export function summarizeToolArgs(raw: string): string {
  const trimmed = (raw || '').trim();
  if (!trimmed || trimmed === '{}') return '';
  try {
    const obj = JSON.parse(trimmed) as Record<string, unknown>;
    if (!obj || typeof obj !== 'object') return '';
    for (const k of TOOL_SUMMARY_KEYS) {
      const v = obj[k];
      if (typeof v === 'string' && v.trim()) {
        const line = v.trim().replace(/\s+/g, ' ');
        return line.length > 64 ? `${line.slice(0, 61)}…` : line;
      }
    }
  } catch {
    return '';
  }
  return '';
}

export function isToolError(t: CodingToolItem): boolean {
  if (!t.result) return false;
  try {
    const obj = JSON.parse(t.result) as Record<string, unknown>;
    if (!obj || typeof obj !== 'object') return false;
    if (obj.ok === false || obj.is_error === true) return true;
    if (obj.error !== undefined && obj.error !== null && obj.error !== '') return true;
    if (typeof obj.exit_code === 'number' && obj.exit_code !== 0) return true;
  } catch {
    return false;
  }
  return false;
}

export function parsePlanPayload(raw: unknown): { explanation: string; steps: PlanStep[] } {
  let obj: Record<string, unknown> | null = null;
  if (typeof raw === 'string') {
    try {
      const parsed = JSON.parse(raw);
      if (parsed && typeof parsed === 'object') obj = parsed as Record<string, unknown>;
    } catch {
      return { explanation: '', steps: [] };
    }
  } else if (raw && typeof raw === 'object') {
    obj = raw as Record<string, unknown>;
  }
  if (!obj) return { explanation: '', steps: [] };
  const explanation = typeof obj.explanation === 'string' ? obj.explanation : '';
  const list = Array.isArray(obj.plan) ? obj.plan : [];
  const steps: PlanStep[] = [];
  for (const it of list) {
    if (it && typeof it === 'object') {
      const r = it as Record<string, unknown>;
      const step = typeof r.step === 'string' ? r.step : '';
      const status =
        r.status === 'completed' || r.status === 'in_progress' || r.status === 'pending'
          ? r.status
          : 'pending';
      if (step) steps.push({ step, status });
    }
  }
  return { explanation, steps };
}

export function mapTurnsToWorkbenchMsgs(
  prefix: string,
  turns: Array<{ role?: string; content?: unknown }>,
): WorkbenchMsg[] {
  const out: WorkbenchMsg[] = [];
  for (let i = 0; i < turns.length; i++) {
    const t = turns[i];
    if (t.role !== 'user' && t.role !== 'assistant') continue;
    const text = typeof t.content === 'string' ? t.content : '';
    if (!text) continue;
    out.push({ key: `${prefix}-${i}`, role: t.role, content: text, thinking: '', tools: [] });
  }
  return out;
}
