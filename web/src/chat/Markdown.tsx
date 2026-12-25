import { Fragment, useMemo, useState, type ReactNode } from 'react';
import { copyText } from '../platform';
import {
  diffLineClass,
  highlightCodeLines,
  resolveCodeLanguage,
} from './codeHighlight';
import { MermaidBlock } from './MermaidBlock';

interface CodeBlockProps {
  lang: string;
  code: string;
  complete: boolean;
  collapsible?: boolean;
  maxLines?: number;
}

function CodeBlock({
  lang,
  code,
  complete,
  collapsible = true,
  maxLines = 50,
}: CodeBlockProps) {
  const [copied, setCopied] = useState(false);
  const [expanded, setExpanded] = useState(false);
  const [wrap, setWrap] = useState(false);
  const resolvedLang = useMemo(() => resolveCodeLanguage(lang), [lang]);
  const lines = useMemo(() => code.split('\n'), [code]);
  const lineCount = lines.length;
  const shouldCollapse =
    complete && collapsible && lineCount > maxLines && !expanded;
  const visibleLines = shouldCollapse ? lines.slice(0, maxLines) : lines;
  const displayCode = shouldCollapse ? lines.slice(0, maxLines).join('\n') : code;
  const highlightedLines = useMemo(
    () => highlightCodeLines(displayCode, resolvedLang),
    [displayCode, resolvedLang],
  );
  const isDiff = resolvedLang.canonical === 'diff';

  async function onCopy() {
    const ok = await copyText(code);
    if (ok) {
      setCopied(true);
      window.setTimeout(() => setCopied(false), 1800);
    }
  }

  function onDownload() {
    const blob = new Blob([code], { type: 'text/plain;charset=utf-8' });
    const url = URL.createObjectURL(blob);
    const anchor = document.createElement('a');
    anchor.href = url;
    anchor.download = `snippet.${resolvedLang.extension || 'txt'}`;
    anchor.rel = 'noopener';
    document.body.appendChild(anchor);
    anchor.click();
    anchor.remove();
    window.setTimeout(() => URL.revokeObjectURL(url), 1000);
  }

  return (
    <div className={complete ? 'md-code' : 'md-code is-streaming'}>
      <div className="md-code-head">
        <div className="md-code-meta">
          <span>{resolvedLang.label || 'text'}</span>
          <span className="md-code-lines">{lineCount} lines</span>
          {!complete && <span className="md-code-streaming">streaming</span>}
        </div>
        <div className="md-code-actions">
          {shouldCollapse && (
            <button type="button" className="md-toggle-btn" onClick={() => setExpanded(true)}>
              Show all {lineCount} lines
            </button>
          )}
          {!shouldCollapse && complete && collapsible && lineCount > maxLines && (
            <button type="button" className="md-toggle-btn" onClick={() => setExpanded(false)}>
              Collapse
            </button>
          )}
          <button
            type="button"
            className="md-toggle-btn"
            aria-pressed={wrap}
            onClick={() => setWrap((v) => !v)}
          >
            {wrap ? 'No wrap' : 'Wrap'}
          </button>
          <button type="button" className="md-toggle-btn" onClick={onDownload}>
            Download
          </button>
          <button type="button" className="md-copy-btn" onClick={() => void onCopy()}>
            {copied ? 'Copied' : 'Copy'}
          </button>
        </div>
      </div>
      <pre className={`md-code-pre${shouldCollapse ? ' md-code-collapsed' : ''}${wrap ? ' md-code-wrap' : ''}`}>
        <code>
          {visibleLines.map((line, idx) => {
            const diffClass = isDiff ? diffLineClass(line) : '';
            const lineClass = diffClass ? `md-code-line ${diffClass}` : 'md-code-line';
            const html = highlightedLines?.[idx];
            return (
              <div key={idx} className={lineClass}>
                <span className="md-code-line-num">{idx + 1}</span>
                {html != null ? (
                  <span
                    className="md-code-line-text"
                    dangerouslySetInnerHTML={{ __html: html }}
                  />
                ) : (
                  <span className="md-code-line-text">{line}</span>
                )}
              </div>
            );
          })}
          {shouldCollapse && (
            <div className="md-code-line md-code-line-ellipsis">…</div>
          )}
        </code>
      </pre>
    </div>
  );
}

function isSafeHttpUrl(url: string): boolean {
  return /^https?:\/\/[^\s]+$/i.test(url.trim());
}

/** Parse inline markdown into React nodes without dangerouslySetInnerHTML. */
function renderInline(text: string, keyPrefix: string): ReactNode[] {
  const nodes: ReactNode[] = [];
  const pattern =
    /(`[^`\n]+`|\*\*[^*\n]+\*\*|~~[^~\n]+~~|\*[^*\n]+\*|\[[^\]\n]+\]\((https?:\/\/[^\s)]+|[^)\s]*)\))/g;
  let lastIndex = 0;
  let match: RegExpExecArray | null;
  let part = 0;

  while ((match = pattern.exec(text)) !== null) {
    if (match.index > lastIndex) {
      nodes.push(text.slice(lastIndex, match.index));
    }
    const token = match[0];
    const key = `${keyPrefix}-${part++}`;

    if (token.startsWith('`') && token.endsWith('`')) {
      nodes.push(
        <code key={key} className="md-inline-code">
          {token.slice(1, -1)}
        </code>,
      );
    } else if (token.startsWith('**') && token.endsWith('**')) {
      nodes.push(<strong key={key}>{renderInline(token.slice(2, -2), key)}</strong>);
    } else if (token.startsWith('~~') && token.endsWith('~~')) {
      nodes.push(<del key={key}>{renderInline(token.slice(2, -2), key)}</del>);
    } else if (token.startsWith('*') && token.endsWith('*')) {
      nodes.push(<em key={key}>{renderInline(token.slice(1, -1), key)}</em>);
    } else if (token.startsWith('[')) {
      const linkMatch = /^\[([^\]]+)\]\(([^)]*)\)$/.exec(token);
      if (linkMatch) {
        const [, label, href] = linkMatch;
        if (isSafeHttpUrl(href)) {
          nodes.push(
            <a key={key} href={href.trim()} target="_blank" rel="noopener noreferrer">
              {label}
            </a>,
          );
        } else {
          nodes.push(label);
        }
      } else {
        nodes.push(token);
      }
    } else {
      nodes.push(token);
    }
    lastIndex = pattern.lastIndex;
  }

  if (lastIndex < text.length) {
    nodes.push(text.slice(lastIndex));
  }
  return nodes;
}

function splitTableRow(line: string): string[] {
  let trimmed = line.trim();
  if (trimmed.startsWith('|')) trimmed = trimmed.slice(1);
  if (trimmed.endsWith('|')) trimmed = trimmed.slice(0, -1);
  return trimmed.split('|').map((cell) => cell.trim());
}

function isTableSeparator(line: string): boolean {
  const trimmed = line.trim();
  return /^\|?\s*:?-{3,}:?\s*(\|\s*:?-{3,}:?\s*)+\|?$/.test(trimmed);
}

export function Markdown({ content }: { content: string }) {
  const lines = content.replace(/\r\n/g, '\n').split('\n');
  const blocks: ReactNode[] = [];
  let i = 0;

  while (i < lines.length) {
    const line = lines[i];

    // Fenced code block
    const fenceMatch = /^```([^\s`]*)(?:\s+.*)?$/.exec(line);
    if (fenceMatch) {
      const startLine = i;
      const lang = fenceMatch[1];
      const codeLines: string[] = [];
      i += 1;
      while (i < lines.length && !/^```\s*$/.test(lines[i])) {
        codeLines.push(lines[i]);
        i += 1;
      }
      const closed = i < lines.length;
      if (closed) i += 1;
      const code = codeLines.join('\n');
      blocks.push(
        lang.toLowerCase() === 'mermaid' ? (
          <MermaidBlock key={`code-${startLine}`} code={code} complete={closed} />
        ) : (
          <CodeBlock key={`code-${startLine}`} lang={lang} code={code} complete={closed} />
        ),
      );
      continue;
    }

    // Blank line
    if (!line.trim()) {
      i += 1;
      continue;
    }

    // Horizontal rule
    if (/^(-{3,}|\*{3,}|_{3,})\s*$/.test(line.trim())) {
      blocks.push(<hr key={`hr-${i}`} />);
      i += 1;
      continue;
    }

    // Heading
    const headingMatch = /^(#{1,4})\s+(.*)$/.exec(line);
    if (headingMatch) {
      const level = headingMatch[1].length;
      const children = renderInline(headingMatch[2], `h-${i}`);
      if (level === 1) blocks.push(<h1 key={`h-${i}`}>{children}</h1>);
      else if (level === 2) blocks.push(<h2 key={`h-${i}`}>{children}</h2>);
      else if (level === 3) blocks.push(<h3 key={`h-${i}`}>{children}</h3>);
      else blocks.push(<h4 key={`h-${i}`}>{children}</h4>);
      i += 1;
      continue;
    }

    // GFM Table
    if (line.includes('|') && i + 1 < lines.length && isTableSeparator(lines[i + 1])) {
      const header = splitTableRow(line);
      i += 2;
      const rows: string[][] = [];
      while (i < lines.length && lines[i].trim() && lines[i].includes('|')) {
        rows.push(splitTableRow(lines[i]));
        i += 1;
      }
      blocks.push(
        <div key={`tbl-${i}`} className="md-table-wrap">
          <table>
            <thead>
              <tr>
                {header.map((cell, ci) => (
                  <th key={ci}>{renderInline(cell, `th-${i}-${ci}`)}</th>
                ))}
              </tr>
            </thead>
            <tbody>
              {rows.map((row, ri) => (
                <tr key={ri}>
                  {header.map((_, ci) => (
                    <td key={ci}>{renderInline(row[ci] ?? '', `td-${i}-${ri}-${ci}`)}</td>
                  ))}
                </tr>
              ))}
            </tbody>
          </table>
        </div>,
      );
      continue;
    }

    // Blockquote
    if (/^>\s?/.test(line)) {
      const quoteLines: string[] = [];
      while (i < lines.length && /^>\s?/.test(lines[i])) {
        quoteLines.push(lines[i].replace(/^>\s?/, ''));
        i += 1;
      }
      blocks.push(
        <blockquote key={`bq-${i}`}>
          {quoteLines.map((ql, qi) => (
            <Fragment key={qi}>
              {qi > 0 && <br />}
              {renderInline(ql, `bq-${i}-${qi}`)}
            </Fragment>
          ))}
        </blockquote>,
      );
      continue;
    }

    // Unordered list
    if (/^[-*+]\s+/.test(line)) {
      const items: string[] = [];
      while (i < lines.length && /^[-*+]\s+/.test(lines[i])) {
        items.push(lines[i].replace(/^[-*+]\s+/, ''));
        i += 1;
      }
      blocks.push(
        <ul key={`ul-${i}`}>
          {items.map((item, idx) => (
            <li key={idx}>{renderInline(item, `ul-${i}-${idx}`)}</li>
          ))}
        </ul>,
      );
      continue;
    }

    // Ordered list
    if (/^\d+\.\s+/.test(line)) {
      const items: string[] = [];
      while (i < lines.length && /^\d+\.\s+/.test(lines[i])) {
        items.push(lines[i].replace(/^\d+\.\s+/, ''));
        i += 1;
      }
      blocks.push(
        <ol key={`ol-${i}`}>
          {items.map((item, idx) => (
            <li key={idx}>{renderInline(item, `ol-${i}-${idx}`)}</li>
          ))}
        </ol>,
      );
      continue;
    }

    // Paragraph
    const paraLines: string[] = [];
    while (
      i < lines.length &&
      lines[i].trim() &&
      !/^```/.test(lines[i]) &&
      !/^(#{1,4})\s+/.test(lines[i]) &&
      !/^(-{3,}|\*{3,}|_{3,})\s*$/.test(lines[i].trim()) &&
      !/^>\s?/.test(lines[i]) &&
      !/^[-*+]\s+/.test(lines[i]) &&
      !/^\d+\.\s+/.test(lines[i]) &&
      !(lines[i].includes('|') && i + 1 < lines.length && isTableSeparator(lines[i + 1]))
    ) {
      paraLines.push(lines[i]);
      i += 1;
    }
    if (paraLines.length === 0 && i < lines.length) {
      paraLines.push(lines[i]);
      i += 1;
    }
    blocks.push(
      <p key={`p-${i}`}>
        {paraLines.map((pl, pi) => (
          <Fragment key={pi}>
            {pi > 0 && <br />}
            {renderInline(pl, `p-${i}-${pi}`)}
          </Fragment>
        ))}
      </p>,
    );
  }

  return <div className="markdown">{blocks}</div>;
}
