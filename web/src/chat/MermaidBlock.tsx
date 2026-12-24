import { useEffect, useRef, useState } from 'react';
import { copyText } from '../platform';
import {
  renderMermaid,
  resolveTheme,
  subscribeTheme,
  type MermaidTheme,
} from './mermaidRuntime';

const STREAM_THROTTLE_MS = 300;

interface MermaidBlockProps {
  code: string;
  complete: boolean;
}

function useMermaidTheme(): MermaidTheme {
  const [theme, setTheme] = useState<MermaidTheme>(resolveTheme);
  useEffect(() => subscribeTheme(() => setTheme(resolveTheme())), []);
  return theme;
}

function formatError(err: unknown): string {
  if (err instanceof Error && err.message) {
    const firstLine = err.message.split('\n')[0].trim();
    if (firstLine) return firstLine;
  }
  if (typeof err === 'string' && err.trim()) return err.trim();
  return 'Invalid mermaid syntax';
}

export function MermaidBlock({ code, complete }: MermaidBlockProps) {
  const [copied, setCopied] = useState(false);
  const [showSource, setShowSource] = useState(false);
  const [svg, setSvg] = useState<string | null>(null);
  const [error, setError] = useState<string | null>(null);
  const theme = useMermaidTheme();
  const lastAttemptRef = useRef(0);

  useEffect(() => {
    let cancelled = false;
    const controller = new AbortController();
    const elapsed = Date.now() - lastAttemptRef.current;
    const delay = complete ? 0 : Math.max(0, STREAM_THROTTLE_MS - elapsed);
    const timer = window.setTimeout(() => {
      lastAttemptRef.current = Date.now();
      void renderMermaid(code, theme, controller.signal).then(
        (nextSvg) => {
          if (cancelled) return;
          setSvg(nextSvg);
          setError(null);
        },
        (err: unknown) => {
          if (cancelled) return;
          if (complete) {
            setSvg(null);
            setError(formatError(err));
          } else {
            // Keep the last successful SVG (if any) and stay quiet while streaming.
            setError(null);
          }
        },
      );
    }, delay);
    return () => {
      cancelled = true;
      controller.abort();
      window.clearTimeout(timer);
    };
  }, [code, complete, theme]);

  async function onCopy() {
    const ok = await copyText(code);
    if (ok) {
      setCopied(true);
      window.setTimeout(() => setCopied(false), 1800);
    }
  }

  const showDiagram = Boolean(svg) && !showSource;

  return (
    <div className="md-mermaid">
      <div className="md-code-head">
        <span>mermaid</span>
        <div className="md-mermaid-actions">
          {svg && (
            <button
              type="button"
              className="md-copy-btn"
              onClick={() => setShowSource((v) => !v)}
            >
              {showSource ? 'Diagram' : 'Source'}
            </button>
          )}
          <button type="button" className="md-copy-btn" onClick={() => void onCopy()}>
            {copied ? 'Copied' : 'Copy'}
          </button>
        </div>
      </div>
      {showDiagram ? (
        <div
          className="md-mermaid-diagram"
          role="img"
          aria-label="Mermaid diagram"
          dangerouslySetInnerHTML={{ __html: svg ?? '' }}
        />
      ) : (
        <div className="md-mermaid-source">
          {!svg && complete && error && <div className="md-mermaid-error">{error}</div>}
          {!svg && !complete && (
            <div className="md-mermaid-status">Rendering Mermaid preview…</div>
          )}
          <pre>
            <code>{code}</code>
          </pre>
        </div>
      )}
    </div>
  );
}
