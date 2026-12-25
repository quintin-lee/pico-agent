import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { appendTerminalBuffer, parseAnsiSegments } from './ansiFormat';
import { repoSource } from './repoSource';
import type { TerminalInfo } from './repoTypes';

interface Props {
  projectId: string;
  threadId: string;
  cwd: string;
  onClose: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function TerminalDock({ projectId, threadId, cwd, onClose, onToast }: Props) {
  const { localSource } = useDesktopStore();
  const [tabs, setTabs] = useState<TerminalInfo[]>([]);
  const [activeId, setActiveId] = useState<string | null>(null);
  const [buffers, setBuffers] = useState<Record<string, string>>({});
  const [cmd, setCmd] = useState('');
  const [history, setHistory] = useState<string[]>([]);
  const [histIdx, setHistIdx] = useState(-1);
  const [creating, setCreating] = useState(false);
  const outRef = useRef<HTMLPreElement | null>(null);

  const createTab = useCallback(async () => {
    setCreating(true);
    try {
      const res = await repoSource.startTerminal({ projectId, threadId, cwd }, { cols: 100, rows: 16 });
      setTabs((prev) => [...prev, res.terminal]);
      setActiveId(res.terminal.terminalId);
      setBuffers((prev) => ({
        ...prev,
        [res.terminal.terminalId]: appendTerminalBuffer('', res.initialOutput || ''),
      }));
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to start terminal');
    } finally {
      setCreating(false);
    }
  }, [cwd, onToast, projectId, threadId]);

  useEffect(() => {
    let alive = true;
    void repoSource.listTerminals(projectId).then((existing) => {
      if (!alive) return;
      if (existing.length > 0) {
        setTabs(existing);
        setActiveId((prev) => prev ?? existing[0].terminalId);
      } else {
        void createTab();
      }
    }).catch(() => undefined);
    return () => { alive = false; };
  }, [projectId]);

  useEffect(() => {
    return localSource.subscribeHostEvents((ev) => {
      const p = ev.params ?? {};
      const tid = typeof p.terminalId === 'string' ? p.terminalId : '';
      if (!tid) return;
      if (ev.method === 'terminal/output') {
        const chunk = typeof p.data === 'string' ? p.data : '';
        if (chunk) {
          setBuffers((prev) => ({ ...prev, [tid]: appendTerminalBuffer(prev[tid] ?? '', chunk) }));
        }
        if (typeof p.running === 'boolean') {
          setTabs((prev) => prev.map((t) => (t.terminalId === tid ? { ...t, running: p.running as boolean, exitCode: typeof p.exitCode === 'number' ? p.exitCode : t.exitCode } : t)));
        }
      } else if (ev.method === 'terminal/exited') {
        const code = typeof p.exitCode === 'number' ? p.exitCode : -1;
        setTabs((prev) => prev.map((t) => (t.terminalId === tid ? { ...t, running: false, exitCode: code } : t)));
      }
    });
  }, [localSource]);

  useEffect(() => {
    if (outRef.current) {
      outRef.current.scrollTop = outRef.current.scrollHeight;
    }
  }, [buffers, activeId]);

  const sendRaw = async (data: string, echoLine?: string) => {
    if (!activeId) return;
    if (echoLine !== undefined) {
      setBuffers((prev) => ({ ...prev, [activeId]: appendTerminalBuffer(prev[activeId] ?? '', `${echoLine}\n`) }));
    }
    try {
      const res = await repoSource.writeTerminal(activeId, data);
      if (res.output) {
        setBuffers((prev) => ({ ...prev, [activeId]: appendTerminalBuffer(prev[activeId] ?? '', res.output) }));
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Terminal write failed');
    }
  };

  const closeTab = async (tid: string) => {
    await repoSource.terminateTerminal(tid, 'TERM').catch(() => undefined);
    setTabs((prev) => {
      const next = prev.filter((t) => t.terminalId !== tid);
      if (activeId === tid) setActiveId(next[0]?.terminalId ?? null);
      return next;
    });
  };

  const activeBuf = activeId ? (buffers[activeId] ?? '') : '';
  const segments = useMemo(() => parseAnsiSegments(activeBuf), [activeBuf]);

  return (
    <section className="ds-terminal-dock" aria-label="Integrated terminal">
      <div className="ds-term-bar">
        <div className="ds-term-tabs">
          {tabs.map((t) => (
            <div
              key={t.terminalId}
              className={`ds-term-tab ${t.terminalId === activeId ? 'is-active' : ''}`}
              onClick={() => setActiveId(t.terminalId)}
              role="button"
              tabIndex={0}
              onKeyDown={(e) => { if (e.key === 'Enter') setActiveId(t.terminalId); }}
            >
              <span className={`ds-rt-dot ${t.running ? 'ds-rt-running' : 'ds-rt-idle'}`} />
              <span>{t.title}</span>
              <button
                type="button"
                className="ds-mini-btn"
                onClick={(e) => { e.stopPropagation(); void closeTab(t.terminalId); }}
              >
                &times;
              </button>
            </div>
          ))}
          <button type="button" className="ds-mini-btn" disabled={creating} onClick={() => void createTab()} title="New terminal">
            +
          </button>
        </div>
        <div className="ds-btn-row">
          <button type="button" className="ds-mini-btn" onClick={() => void sendRaw('\x03', '^C')} title="Send Ctrl+C">^C</button>
          <button type="button" className="ds-mini-btn" onClick={() => { if (activeId) setBuffers((p) => ({ ...p, [activeId]: '' })); }}>Clear</button>
          <button type="button" className="ds-mini-btn" onClick={onClose} title="Hide terminal (Ctrl+`)">&times;</button>
        </div>
      </div>

      <pre className="ds-term-output" ref={outRef}>
        {segments.map((s, i) => (
          <span key={i} style={{ color: s.fg, fontWeight: s.bold ? 600 : undefined }}>{s.text}</span>
        ))}
      </pre>

      <div className="ds-term-input-row">
        <span className="ds-term-prompt">$</span>
        <input
          className="ds-term-input"
          value={cmd}
          disabled={!activeId}
          placeholder="Type shell command and press Enter..."
          onChange={(e) => setCmd(e.target.value)}
          onKeyDown={(e) => {
            if (e.key === 'Enter') {
              e.preventDefault();
              const line = cmd;
              setCmd('');
              if (line) { setHistory((h) => [...h.slice(-50), line]); setHistIdx(-1); }
              void sendRaw(`${line}\n`, `$ ${line}`);
            } else if (e.key === 'c' && e.ctrlKey) {
              e.preventDefault();
              void sendRaw('\x03', '^C');
            } else if (e.key === 'd' && e.ctrlKey) {
              e.preventDefault();
              void sendRaw('\x04');
            } else if (e.key === 'ArrowUp' && history.length > 0) {
              e.preventDefault();
              const next = histIdx < 0 ? history.length - 1 : Math.max(0, histIdx - 1);
              setHistIdx(next);
              setCmd(history[next]);
            } else if (e.key === 'ArrowDown' && histIdx >= 0) {
              e.preventDefault();
              const next = histIdx + 1;
              if (next >= history.length) { setHistIdx(-1); setCmd(''); }
              else { setHistIdx(next); setCmd(history[next]); }
            }
          }}
        />
      </div>
    </section>
  );
}
