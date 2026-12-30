import { describe, expect, it } from 'vitest';
import { buildGitStatusMap, buildVisibleTreeRows, classifyPreview } from '../repo/filesSource';
import type { FileEntry, FileReadResult } from '../repo/fileTypes';

describe('buildGitStatusMap', () => {
  it('maps porcelain XY codes to badge letters', () => {
    const map = buildGitStatusMap(
      [
        ' M src/a.ts', // worktree modified
        'M  src/b.ts', // staged added-ish (index M)
        'A  src/c.ts', // staged new
        '?? src/d.ts', // untracked
        'D  src/e.ts', // staged deleted
        'R  old.ts -> new.ts', // rename
      ].join('\n'),
    );
    expect(map.get('src/a.ts')).toBe('M');
    expect(map.get('src/b.ts')).toBe('M');
    expect(map.get('src/c.ts')).toBe('A');
    expect(map.get('src/d.ts')).toBe('U');
    expect(map.get('src/e.ts')).toBe('D');
    expect(map.get('new.ts')).toBe('R');
  });

  it('ignores clean and malformed lines', () => {
    const map = buildGitStatusMap('   \n?? \nXY\n');
    expect(map.size).toBe(0);
  });

  it('unwraps quoted rename targets', () => {
    const map = buildGitStatusMap('R  "old name.ts" -> "new name.ts"');
    expect(map.get('new name.ts')).toBe('R');
  });
});

describe('classifyPreview', () => {
  const utf8: FileReadResult = { encoding: 'utf8', content: 'x', truncated: false, size: 1 };
  const img: FileReadResult = { encoding: 'base64', mime: 'image/png', content: 'x', size: 1 };
  const bin: FileReadResult = { encoding: 'binary-unsupported', size: 9 };

  it('dispatches by path extension and encoding', () => {
    expect(classifyPreview('README.md', utf8)).toBe('markdown');
    expect(classifyPreview('docs/guide.MARKDOWN', utf8)).toBe('markdown');
    expect(classifyPreview('icon.svg', utf8)).toBe('svg');
    expect(classifyPreview('main.ts', utf8)).toBe('code');
    expect(classifyPreview('photo.png', img)).toBe('image');
    expect(classifyPreview('blob.bin', bin)).toBe('unsupported');
  });

  it('base64 wins over extension (capped images)', () => {
    expect(classifyPreview('weird.md', img)).toBe('image');
  });
});

describe('buildVisibleTreeRows', () => {
  const entry = (path: string, kind: 'dir' | 'file'): FileEntry => ({
    path,
    name: path.split('/').pop() ?? path,
    kind,
    size: kind === 'dir' ? 0 : 10,
    mtimeMs: 0,
  });

  const root = [entry('README.md', 'file'), entry('src', 'dir'), entry('docs', 'dir')];
  const children: Record<string, FileEntry[]> = {
    src: [entry('src/deep', 'dir'), entry('src/index.ts', 'file')],
    'src/deep': [entry('src/deep/needle.tsx', 'file'), entry('src/deep/other.ts', 'file')],
    docs: [entry('docs/guide.md', 'file')],
  };

  it('sorts dirs before files when filter is empty', () => {
    const rows = buildVisibleTreeRows(root, children, { src: true }, '');
    expect(rows.map((r) => r.entry.path)).toEqual([
      'docs',
      'src',
      'src/deep',
      'src/index.ts',
      'README.md',
    ]);
  });

  it('filters root-level entries and trims/ignores case', () => {
    const rows = buildVisibleTreeRows(root, children, {}, '  readme ');
    expect(rows.map((r) => r.entry.path)).toEqual(['README.md']);
  });

  it('keeps ancestor directories when a deeply nested descendant matches', () => {
    const rows = buildVisibleTreeRows(
      root,
      children,
      { src: true, 'src/deep': true },
      'needle',
    );
    expect(rows.map((r) => r.entry.path)).toEqual([
      'src',
      'src/deep',
      'src/deep/needle.tsx',
    ]);
  });

  it('keeps collapsed ancestor visible when a loaded descendant matches', () => {
    const rows = buildVisibleTreeRows(root, children, { src: false }, 'needle');
    expect(rows.map((r) => r.entry.path)).toEqual(['src']);
  });
});