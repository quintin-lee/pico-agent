import { describe, expect, it } from 'vitest';
import { buildGitStatusMap, classifyPreview } from '../repo/filesSource';
import type { FileReadResult } from '../repo/fileTypes';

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