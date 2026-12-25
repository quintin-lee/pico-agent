import type { InlineReviewComment, ParsedDiffFile, ParsedDiffLine } from './repoTypes';

const HUNK_RE = /^@@ -(\d+)(?:,\d+)? \+(\d+)(?:,\d+)? @@/;

function stripPrefix(p: string): string {
  const s = p.trim();
  if (s.startsWith('a/') || s.startsWith('b/')) return s.slice(2);
  return s;
}

export function parseUnifiedDiff(raw: string): ParsedDiffFile[] {
  if (!raw || !raw.trim()) return [];
  const files: ParsedDiffFile[] = [];
  let cur: ParsedDiffFile | null = null;
  let oldLn = 0;
  let newLn = 0;

  for (const line of raw.split('\n')) {
    if (line.startsWith('diff --git ')) {
      const m = /^diff --git a\/(.+?) b\/(.+)$/.exec(line);
      const oldPath = m ? m[1] : '';
      const newPath = m ? m[2] : '';
      cur = {
        path: newPath || oldPath,
        oldPath,
        newPath,
        additions: 0,
        deletions: 0,
        lines: [],
      };
      files.push(cur);
      oldLn = 0;
      newLn = 0;
      continue;
    }
    if (!cur) {
      if (line.startsWith('--- ') || line.startsWith('+++ ')) {
        cur = { path: 'diff', oldPath: '', newPath: '', additions: 0, deletions: 0, lines: [] };
        files.push(cur);
      } else {
        continue;
      }
    }
    if (line.startsWith('--- ')) {
      const p = stripPrefix(line.slice(4));
      if (p !== '/dev/null') cur.oldPath = p;
      continue;
    }
    if (line.startsWith('+++ ')) {
      const p = stripPrefix(line.slice(4));
      if (p !== '/dev/null') {
        cur.newPath = p;
        cur.path = p;
      } else if (cur.oldPath) {
        cur.path = cur.oldPath;
      }
      continue;
    }
    if (line.startsWith('@@ ')) {
      const hm = HUNK_RE.exec(line);
      if (hm) {
        oldLn = Number.parseInt(hm[1], 10) || 1;
        newLn = Number.parseInt(hm[2], 10) || 1;
      }
      cur.lines.push({ kind: 'hunk', oldLine: null, newLine: null, text: line });
      continue;
    }
    if (
      line.startsWith('index ') ||
      line.startsWith('new file mode ') ||
      line.startsWith('deleted file mode ') ||
      line.startsWith('rename ') ||
      line.startsWith('similarity ') ||
      line.startsWith('Binary files ')
    ) {
      cur.lines.push({ kind: 'meta', oldLine: null, newLine: null, text: line });
      continue;
    }
    if (line.startsWith('+')) {
      cur.additions += 1;
      const entry: ParsedDiffLine = { kind: 'add', oldLine: null, newLine: newLn++, text: line.slice(1) };
      cur.lines.push(entry);
    } else if (line.startsWith('-')) {
      cur.deletions += 1;
      const entry: ParsedDiffLine = { kind: 'del', oldLine: oldLn++, newLine: null, text: line.slice(1) };
      cur.lines.push(entry);
    } else if (line.startsWith(' ') || line === '') {
      if (cur.lines.length === 0 && line === '') continue;
      cur.lines.push({
        kind: 'context',
        oldLine: oldLn > 0 ? oldLn++ : null,
        newLine: newLn > 0 ? newLn++ : null,
        text: line.startsWith(' ') ? line.slice(1) : line,
      });
    } else {
      cur.lines.push({ kind: 'meta', oldLine: null, newLine: null, text: line });
    }
  }
  return files;
}

export function formatReviewCommentsPrompt(comments: InlineReviewComment[]): string {
  if (comments.length === 0) return '';
  const sections = comments.map((c, idx) => {
    const sideLabel = c.side === 'old' ? 'removed line' : 'line';
    const snippet = c.codeLine.trim();
    const codeBlock = snippet ? `\n\`\`\`\n${snippet}\n\`\`\`` : '';
    return `${idx + 1}. \`${c.file}:${c.line}\` (${sideLabel})${codeBlock}\n   Comment: ${c.body.trim()}`;
  });
  return `Please address the following inline diff review comments:\n\n${sections.join('\n\n')}`;
}
