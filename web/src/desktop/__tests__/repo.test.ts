import { describe, expect, it } from 'vitest';
import { appendTerminalBuffer, parseAnsiSegments } from '../repo/ansiFormat';
import { formatReviewCommentsPrompt, parseUnifiedDiff } from '../repo/diffParser';
import type { InlineReviewComment } from '../repo/repoTypes';

describe('parseUnifiedDiff', () => {
  it('parses file headers, hunks, additions, deletions, and line numbers', () => {
    const raw = [
      'diff --git a/src/a.ts b/src/a.ts',
      'index 111..222 100644',
      '--- a/src/a.ts',
      '+++ b/src/a.ts',
      '@@ -10,3 +10,4 @@',
      ' const a = 1;',
      '-const b = 2;',
      '+const b = 3;',
      '+const c = 4;',
      ' export { a, b };',
    ].join('\n');

    const files = parseUnifiedDiff(raw);
    expect(files).toHaveLength(1);
    expect(files[0].path).toBe('src/a.ts');
    expect(files[0].additions).toBe(2);
    expect(files[0].deletions).toBe(1);
    const del = files[0].lines.find((l) => l.kind === 'del');
    const add = files[0].lines.find((l) => l.kind === 'add');
    expect(del?.oldLine).toBe(11);
    expect(del?.newLine).toBeNull();
    expect(add?.oldLine).toBeNull();
    expect(add?.newLine).toBe(11);
  });

  it('returns empty array for blank diff', () => {
    expect(parseUnifiedDiff('')).toEqual([]);
    expect(parseUnifiedDiff('   \n')).toEqual([]);
  });
});

describe('formatReviewCommentsPrompt', () => {
  it('formats inline comments with file, line, snippet, and comment body', () => {
    const comments: InlineReviewComment[] = [
      { id: '1', file: 'src/a.ts', line: 11, side: 'new', codeLine: 'const b = 3;', body: 'Use const name' },
    ];
    const out = formatReviewCommentsPrompt(comments);
    expect(out).toContain('`src/a.ts:11`');
    expect(out).toContain('const b = 3;');
    expect(out).toContain('Use const name');
  });
});

describe('ansiFormat', () => {
  it('parses ANSI color codes and strips control sequences', () => {
    const segs = parseAnsiSegments('\x1b[32;1mOK\x1b[0m done\x1b[2K');
    expect(segs[0]).toEqual({ text: 'OK', fg: '#22c55e', bold: true });
    expect(segs[1].text).toBe(' done');
  });

  it('caps terminal buffer size keeping trailing output', () => {
    const out = appendTerminalBuffer('abcdef', 'ghij', 6);
    expect(out).toBe('efghij');
  });
});
