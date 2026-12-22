import { useState } from 'react';

interface DiffViewerProps {
  diff: string;
  title?: string;
  defaultOpen?: boolean;
}

export function DiffViewer({ diff, title, defaultOpen = true }: DiffViewerProps) {
  const [open, setOpen] = useState(defaultOpen);
  if (!diff || !diff.trim()) {
    return null;
  }
  const lines = diff.split('\n');
  let added = 0;
  let removed = 0;
  for (const line of lines) {
    if (line.startsWith('+') && !line.startsWith('+++')) added += 1;
    else if (line.startsWith('-') && !line.startsWith('---')) removed += 1;
  }

  return (
    <div className="diff-viewer">
      <button
        type="button"
        className="diff-header"
        onClick={() => setOpen((v) => !v)}
      >
        <span className="diff-title">
          {open ? '▾' : '▸'} {title || 'Diff'}
        </span>
        <span className="diff-stats">
          <span className="diff-stat-add">+{added}</span>
          <span className="diff-stat-del">-{removed}</span>
        </span>
      </button>
      {open && (
        <pre className="diff-body">
          {lines.map((line, i) => {
            let cls = 'diff-line';
            if (line.startsWith('+++') || line.startsWith('---') || line.startsWith('diff ')) {
              cls += ' diff-file';
            } else if (line.startsWith('@@')) {
              cls += ' diff-hunk';
            } else if (line.startsWith('+')) {
              cls += ' diff-add';
            } else if (line.startsWith('-')) {
              cls += ' diff-del';
            }
            return (
              <div key={i} className={cls}>
                {line || ' '}
              </div>
            );
          })}
        </pre>
      )}
    </div>
  );
}
