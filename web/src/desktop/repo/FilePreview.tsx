import { useEffect, useMemo, useState } from 'react';
import { Markdown } from '../../chat/Markdown';
import {
  diffLineClass,
  highlightCodeLines,
  resolveCodeLanguage,
} from '../../chat/codeHighlight';
import type { FileReadResult } from './fileTypes';
import { classifyPreview } from './filesSource';
import { SvgPreview } from './SvgPreview';

interface Props {
  path: string;
  result: FileReadResult;
  gitStatus?: string;
  onBack: () => void;
  onViewDiff?: () => void;
}

function CodeView({ path, text }: { path: string; text: string }) {
  const ext = path.includes('.') ? (path.split('.').pop() ?? '') : '';
  const lang = useMemo(() => resolveCodeLanguage(ext), [ext]);
  const lines = useMemo(() => text.split('\n'), [text]);
  const highlighted = useMemo(() => highlightCodeLines(text, lang), [text, lang]);
  const isDiff = lang.canonical === 'diff';
  return (
    <pre className="md-code-pre files-preview-pre">
      <code>
        {lines.map((line, idx) => {
          const diffClass = isDiff ? diffLineClass(line) : '';
          const html = highlighted?.[idx];
          return (
            <div
              key={idx}
              className={diffClass ? `md-code-line ${diffClass}` : 'md-code-line'}
            >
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
      </code>
    </pre>
  );
}

function ImageView({ mime, content, path }: { mime: string; content: string; path: string }) {
  const [zoom, setZoom] = useState(false);
  const src = `data:${mime};base64,${content}`;
  useEffect(() => {
    if (!zoom) return;
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === 'Escape') setZoom(false);
    };
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, [zoom]);
  return (
    <div className="files-image-wrap">
      <img
        src={src}
        alt={path}
        className="files-image-thumb"
        onClick={() => setZoom(true)}
      />
      {zoom && (
        <div
          className="files-image-zoom"
          role="dialog"
          aria-label="Image preview"
          tabIndex={-1}
          onClick={() => setZoom(false)}
        >
          <img src={src} alt={path} />
        </div>
      )}
    </div>
  );
}

export function FilePreview({ path, result, gitStatus, onBack, onViewDiff }: Props) {
  const kind = classifyPreview(path, result);
  const name = path.split('/').pop() ?? path;
  return (
    <div className="files-preview">
      <div className="files-preview-head">
        <button type="button" className="ds-icon-btn" onClick={onBack} aria-label="Back to tree">
          &larr;
        </button>
        <span className="files-preview-name" title={path}>{name}</span>
        {gitStatus && <span className={`files-git-badge is-${gitStatus}`}>{gitStatus}</span>}
        {gitStatus && onViewDiff && (
          <button type="button" className="md-toggle-btn" onClick={onViewDiff}>
            View in Diff
          </button>
        )}
      </div>
      {result.encoding === 'utf8' && result.truncated && (
        <p className="ds-muted files-truncated-note">
          Preview truncated (file is {result.size} bytes).
        </p>
      )}
      {kind === 'markdown' && result.encoding === 'utf8' ? (
        <div className="files-preview-markdown">
          <Markdown content={result.content} />
        </div>
      ) : kind === 'svg' && result.encoding === 'utf8' ? (
        /* Rendered via <img data: URI>, never inline HTML: workspace SVGs may
           carry <script>/event handlers (see SvgPreview for the guarantee). */
        <SvgPreview path={path} content={result.content} />
      ) : kind === 'image' && result.encoding === 'base64' ? (
        <ImageView mime={result.mime} content={result.content} path={path} />
      ) : kind === 'unsupported' ? (
        <p className="ds-muted">
          Binary file ({result.size} bytes) — preview not supported.
        </p>
      ) : result.encoding === 'utf8' ? (
        <CodeView path={path} text={result.content} />
      ) : null}
    </div>
  );
}