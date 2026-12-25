export interface AnsiSegment {
  text: string;
  fg?: string;
  bold?: boolean;
}

const ANSI_RE = /\x1b\[([0-9;]*)m|\x1b\[[0-9;?]*[A-Za-z]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)/g;

const FG_MAP: Record<number, string> = {
  30: '#4b5563',
  31: '#ef4444',
  32: '#22c55e',
  33: '#eab308',
  34: '#3b82f6',
  35: '#a855f7',
  36: '#06b6d4',
  37: '#e5e7eb',
  90: '#6b7280',
  91: '#f87171',
  92: '#4ade80',
  93: '#facc15',
  94: '#60a5fa',
  95: '#c084fc',
  96: '#22d3ee',
  97: '#f9fafb',
};

export function parseAnsiSegments(input: string): AnsiSegment[] {
  const cleaned = input.replace(/\r\n/g, '\n').replace(/\r/g, '\n');
  const out: AnsiSegment[] = [];
  let fg: string | undefined;
  let bold = false;
  let lastIdx = 0;

  ANSI_RE.lastIndex = 0;
  let m: RegExpExecArray | null;
  while ((m = ANSI_RE.exec(cleaned)) !== null) {
    if (m.index > lastIdx) {
      out.push({ text: cleaned.slice(lastIdx, m.index), fg, bold: bold || undefined });
    }
    if (m[1] !== undefined) {
      const codes = m[1] ? m[1].split(';').map((c) => Number.parseInt(c, 10)) : [0];
      for (const code of codes) {
        if (code === 0) {
          fg = undefined;
          bold = false;
        } else if (code === 1) {
          bold = true;
        } else if (code === 22) {
          bold = false;
        } else if (code === 39) {
          fg = undefined;
        } else if (FG_MAP[code]) {
          fg = FG_MAP[code];
        }
      }
    }
    lastIdx = ANSI_RE.lastIndex;
  }
  if (lastIdx < cleaned.length) {
    out.push({ text: cleaned.slice(lastIdx), fg, bold: bold || undefined });
  }
  return out;
}

export function appendTerminalBuffer(prev: string, chunk: string, maxChars = 120000): string {
  const next = prev + chunk;
  if (next.length <= maxChars) return next;
  return next.slice(next.length - maxChars);
}
