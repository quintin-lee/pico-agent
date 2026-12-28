import { useEffect, useRef, useState } from 'react';
import { formatPrettyJson } from '../chat/chatUtils';
import { DiffViewer } from '../coding/components/DiffViewer';
import {
  formatDurationMs,
  formatExploreSummary,
  formatToolArgsSummary,
  getToolMeta,
  groupToolCalls,
  recordToolTiming,
  safeHttpUrl,
  type CheckResultRow,
  type ToolCallItem,
  type ToolResultAnalysis,
} from '../utils/toolDisplay';
import { parseShellExec, shellExitLabel } from '../utils/shellExec';

interface ToolCallListProps {
  tools: ToolCallItem[];
}

function ChecksList({ checks }: { checks: CheckResultRow[] }) {
  return (
    <ul className="tc-checks-list">
      {checks.map((c, idx) => {
        const cls = c.skipped ? 'skip' : c.passed ? 'pass' : 'fail';
        const icon = c.skipped ? '⊘' : c.passed ? '✓' : '✗';
        const dur = formatDurationMs(c.durationMs);
        return (
          <li key={`${c.name}-${idx}`} className={`tc-check-row ${cls}`}>
            <span className="tc-check-head">
              <span className={`tc-check-icon ${cls}`}>{icon}</span>
              <span className="tc-check-name">{c.name}</span>
              {!c.skipped && !c.passed && c.exitCode !== undefined && (
                <span className="tc-check-meta">exit {c.exitCode}</span>
              )}
              {c.timedOut && <span className="tc-check-meta">timeout</span>}
              {c.cancelled && <span className="tc-check-meta">cancelled</span>}
              {dur && <span className="tc-dur">{dur}</span>}
            </span>
            {!c.skipped && !c.passed && c.output && (
              <pre className="tc-check-out">{c.output.slice(-1500)}</pre>
            )}
          </li>
        );
      })}
    </ul>
  );
}

function ShellExecBody({
  info,
  hasStructured,
}: {
  info: NonNullable<ReturnType<typeof parseShellExec>>;
  hasStructured: boolean;
}) {
  const exitLabel = shellExitLabel(info);
  const failed = info.exitCode !== undefined && info.exitCode !== 0;
  return (
    <div className="tc-shell">
      {info.command && (
        <div className="tc-shell-cmd">
          <span className="tc-shell-prompt">$</span>
          <code className="tc-shell-cmd-text">{info.command}</code>
        </div>
      )}
      {!hasStructured && info.stdout !== undefined && info.stdout !== '' && (
        <pre className="terminal-output tc-shell-out">{info.stdout}</pre>
      )}
      {info.stderr !== undefined && info.stderr !== '' && (
        <pre className="terminal-output tc-shell-err">{info.stderr}</pre>
      )}
      {info.hint && <div className="tc-shell-hint">{info.hint}</div>}
      {(exitLabel || info.timedOut || info.cancelled) && (
        <div className={`tc-shell-status${failed || info.timedOut || info.cancelled ? ' err' : ''}`}>
          {exitLabel}
          {info.sandboxBackend && <span className="tc-shell-sandbox"> · {info.sandboxBackend}</span>}
        </div>
      )}
    </div>
  );
}

function ShellExecStreamBody({ info }: { info: NonNullable<ReturnType<typeof parseShellExec>> }) {
  const outRef = useRef<HTMLPreElement | null>(null);
  /* Auto-follow the live stream: stick to the bottom while streaming, but
   * never yank the viewport back if the user scrolled up to read history. */
  useEffect(() => {
    const el = outRef.current;
    if (!el) return;
    const nearBottom = el.scrollHeight - el.scrollTop - el.clientHeight < 48;
    if (nearBottom) el.scrollTop = el.scrollHeight;
  }, [info.output]);
  return (
    <div className="tc-shell">
      {info.command && (
        <div className="tc-shell-cmd">
          <span className="tc-shell-prompt">$</span>
          <code className="tc-shell-cmd-text">{info.command}</code>
        </div>
      )}
      {info.output && (
        <pre ref={outRef} className="terminal-output tc-shell-out tc-shell-out-stream">
          {info.output}
        </pre>
      )}
      {info.exitCode !== undefined && (
        <div className={`tc-shell-status${info.exitCode === 0 ? '' : ' err'}`}>
          {shellExitLabel(info)}
        </div>
      )}
    </div>
  );
}

function ToolCallRow({
  item,
  analysis,
}: {
  item: ToolCallItem;
  analysis: ToolResultAnalysis;
}) {
  const running = item.status === 'running';
  const meta = getToolMeta(item.name);
  const shell = parseShellExec(item.name, item.arguments, item.result, item.output);
  const argSummary = formatToolArgsSummary(item.name, item.arguments);
  const durMs = recordToolTiming(item.id, item.status, analysis.durationMs);
  const durText = formatDurationMs(durMs);
  const hasArgs = Boolean(item.arguments && item.arguments.trim() !== '' && item.arguments.trim() !== '{}');
  const hasChecks = Boolean(analysis.checks && analysis.checks.length > 0);
  const hasWeb = Boolean(analysis.webResults && analysis.webResults.length > 0);
  const hasStructured = Boolean(item.diff || item.output || hasChecks || hasWeb);
  const dotCls = running ? 'running' : analysis.isError ? 'err' : 'done';
  const dotGlyph = running ? '⟳' : analysis.isError ? '✗' : '●';

  return (
    <details
      className={`tc-item tc-${dotCls}`}
      open={running || analysis.isError}
    >
      <summary className="tc-head">
        <span className={`tc-dot ${dotCls}`}>{dotGlyph}</span>
        <span className={`tc-verb tc-cat-${meta.category}`}>{meta.verb}</span>
        {argSummary && <span className="tc-args">{argSummary}</span>}
        {running ? (
          <span className="tc-res">Running…</span>
        ) : analysis.diffStats ? (
          <span className="tc-res tc-diff-stats">
            <span className="tc-diff-add">+{analysis.diffStats.added}</span>
            <span className="tc-diff-del">-{analysis.diffStats.removed}</span>
          </span>
        ) : analysis.isError ? (
          <span className="tc-res tc-res-err">{analysis.summary || 'Error'}</span>
        ) : analysis.summary ? (
          <span className="tc-res">{analysis.summary}</span>
        ) : null}
        {durText && <span className="tc-dur">{durText}</span>}
      </summary>

      <div className="tc-body">
        {analysis.isError && analysis.errorMessage && (
          <div className="tc-err-banner">{analysis.errorMessage}</div>
        )}
        {shell && (running ? <ShellExecStreamBody info={shell} /> : <ShellExecBody info={shell} hasStructured={hasStructured} />)}
        {hasChecks && <ChecksList checks={analysis.checks!} />}
        {hasWeb && (
          <ul className="tc-web-list">
            {analysis.webResults!.map((r, idx) => (
              <li key={`${r.url}-${idx}`}>
                {r.url && safeHttpUrl(r.url) ? (
                  <a href={r.url} target="_blank" rel="noreferrer noopener">
                    {r.title}
                  </a>
                ) : (
                  <span>{r.title}</span>
                )}
                {r.snippet && <p>{r.snippet}</p>}
              </li>
            ))}
          </ul>
        )}
        {item.diff && <DiffViewer diff={item.diff} title={item.diffPath || 'Diff'} />}
        {item.output && !shell && <pre className="terminal-output">{item.output}</pre>}

        {(hasArgs || item.result !== undefined) &&
          (hasStructured ? (
            <details className="tc-raw">
              <summary>Raw payload</summary>
              {hasArgs && (
                <div>
                  <span className="tc-label">Arguments</span>
                  <pre>{formatPrettyJson(item.arguments)}</pre>
                </div>
              )}
              {item.result !== undefined && (
                <div>
                  <span className="tc-label">Result</span>
                  <pre>{formatPrettyJson(item.result).slice(0, 4000)}</pre>
                </div>
              )}
            </details>
          ) : (
            <div className="tc-raw-inline">
              {hasArgs && (
                <div>
                  <span className="tc-label">Arguments</span>
                  <pre>{formatPrettyJson(item.arguments)}</pre>
                </div>
              )}
              {item.result !== undefined && (
                <div>
                  <span className="tc-label">Result</span>
                  <pre>{formatPrettyJson(item.result).slice(0, 4000)}</pre>
                </div>
              )}
            </div>
          ))}
      </div>
    </details>
  );
}

export function ToolCallList({ tools }: ToolCallListProps) {
  const hasRunning = tools.some((t) => t.status === 'running');
  const [, setTick] = useState(0);

  useEffect(() => {
    if (!hasRunning) return undefined;
    const id = window.setInterval(() => setTick((n) => n + 1), 250);
    return () => window.clearInterval(id);
  }, [hasRunning]);

  if (!tools.length) return null;
  const groups = groupToolCalls(tools);

  return (
    <div className="tc-list">
      {groups.map((g) => {
        if (g.kind === 'single') {
          return <ToolCallRow key={g.item.id} item={g.item} analysis={g.analysis} />;
        }
        const running = g.runningCount > 0;
        const durText = formatDurationMs(g.totalDurationMs);
        const activeMeta = g.activeItem ? getToolMeta(g.activeItem.name) : null;
        const activeArg = g.activeItem
          ? formatToolArgsSummary(g.activeItem.name, g.activeItem.arguments)
          : '';
        return (
          <details key={g.id} className={`tc-group ${running ? 'tc-running' : 'tc-done'}`}>
            <summary className="tc-head">
              <span className={`tc-dot ${running ? 'running' : 'done'}`}>
                {running ? '⟳' : '●'}
              </span>
              <span className="tc-group-label">
                {formatExploreSummary(g.counts, g.runningCount)}
              </span>
              {durText && <span className="tc-dur">{durText}</span>}
              <span className="tc-group-hint">▾</span>
            </summary>
            {running && g.activeItem && activeMeta && (
              <div className="tc-live-sub">
                <span className="tc-elbow">⎿</span>
                <span className="tc-verb-dim">{activeMeta.verb}</span>
                {activeArg && <span className="tc-args">{activeArg}</span>}
              </div>
            )}
            <div className="tc-group-body">
              {g.items.map(({ item, analysis }) => (
                <ToolCallRow key={item.id} item={item} analysis={analysis} />
              ))}
            </div>
          </details>
        );
      })}
    </div>
  );
}
