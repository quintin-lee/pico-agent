import type { MemoryRefItem, Message, ToolCallRecord } from '../api/types';

export const MAX_IMAGES = 3;
export const MAX_IMAGE_BYTES = 10 * 1024 * 1024;
export const ALLOWED_IMAGE_TYPES = new Set([
  'image/png',
  'image/jpeg',
  'image/webp',
  'image/gif',
]);

let localKeySeq = 1;

export function nextLocalKey(prefix: string): string {
  return `${prefix}-${localKeySeq++}`;
}

export function parseJsonSafe<T>(raw?: string): T | undefined {
  if (!raw || !raw.trim()) return undefined;
  try {
    return JSON.parse(raw) as T;
  } catch {
    return undefined;
  }
}

export function parseEventId(data: string): number {
  const parsed = parseJsonSafe<{ id?: string | number }>(data);
  if (parsed && parsed.id !== undefined) {
    const n = Number(parsed.id);
    if (Number.isFinite(n) && n > 0) return n;
  }
  const direct = Number(data.trim());
  return Number.isFinite(direct) && direct > 0 ? direct : 0;
}

export function formatPrettyJson(raw?: string): string {
  if (!raw) return '';
  const trimmed = raw.trim();
  if (!trimmed) return '';
  try {
    return JSON.stringify(JSON.parse(trimmed), null, 2);
  } catch {
    return raw;
  }
}

const TOOL_SUMMARY_KEYS = ['path', 'file_path', 'command', 'pattern', 'query', 'task', 'url', 'role'];

export function summarizeToolArgs(raw?: string): string {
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

export function hydrateMessage(m: Message): Message {
  const rawTools =
    m._toolCalls ?? parseJsonSafe<ToolCallRecord[]>(m.tool_calls);
  const toolCalls = Array.isArray(rawTools)
    ? rawTools.map((tc, idx) => ({
        id: tc.id || `tool-${m.id}-${idx}`,
        name: tc.name || 'tool',
        arguments:
          typeof tc.arguments === 'string'
            ? tc.arguments
            : JSON.stringify(tc.arguments ?? {}),
        result:
          tc.result === undefined
            ? undefined
            : typeof tc.result === 'string'
              ? tc.result
              : JSON.stringify(tc.result),
        status: tc.status ?? 'done',
      }))
    : undefined;

  const rawMem = m._memoryRefs ?? parseJsonSafe<MemoryRefItem[]>(m.memory_refs);
  const memoryRefs = Array.isArray(rawMem) && rawMem.length > 0 ? rawMem : undefined;

  return {
    ...m,
    _clientKey: m._clientKey || (m.id > 0 ? `db-${m.id}` : nextLocalKey('msg')),
    _toolCalls: toolCalls && toolCalls.length > 0 ? toolCalls : undefined,
    _memoryRefs: memoryRefs,
  };
}

export function readImageAsDataUrl(file: File): Promise<string> {
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => {
      if (typeof reader.result === 'string') resolve(reader.result);
      else reject(new Error('Failed to read image'));
    };
    reader.onerror = () => reject(new Error('Failed to read image'));
    reader.readAsDataURL(file);
  });
}

export function encodeModelChoice(provider: string, model: string): string {
  return `${provider}::${model}`;
}

export function decodeModelChoice(val: string): { provider: string; model: string } {
  const idx = val.indexOf('::');
  if (idx === -1) return { provider: '', model: val };
  return { provider: val.slice(0, idx), model: val.slice(idx + 2) };
}

export function exportSessionMarkdown(title: string, messages: Message[]) {
  const lines: string[] = [`# ${title || 'New chat'}`, ''];
  for (const m of messages) {
    lines.push(m.role === 'user' ? '## Me' : `## Assistant${m.model ? ` (${m.model})` : ''}`);
    lines.push('');
    if (m.thinking_content) {
      lines.push('<details><summary>Reasoning process</summary>', '', m.thinking_content, '', '</details>', '');
    }
    lines.push(m.content || '', '');
  }
  const blob = new Blob([lines.join('\n')], { type: 'text/markdown;charset=utf-8' });
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  const safeName = (title || 'pico-agent-chat').replace(/[\\/:*?"<>|]/g, '_').slice(0, 60);
  a.href = url;
  a.download = `${safeName}.md`;
  document.body.appendChild(a);
  a.click();
  document.body.removeChild(a);
  URL.revokeObjectURL(url);
}
