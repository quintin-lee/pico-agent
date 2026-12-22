import { useCallback, useEffect, useRef, useState } from 'react';
import type { ProviderModels } from '../api/types';
import { Markdown } from '../chat/Markdown';
import {
  ApprovalCard,
  type ApprovalDecision,
  type ApprovalRequestData,
} from './ApprovalCard';
import { DiffViewer } from './DiffViewer';
import {
  listenLocalAgentEvents,
  localAgentRpc,
  localAgentStart,
  localAgentStop,
  pickWorkspaceDir,
  respondLocalApproval,
  type ApprovalPolicy,
  type SandboxMode,
} from './localAgent';

interface CodingToolItem {
  id: string;
  name: string;
  arguments: string;
  output: string;
  diff?: string;
  diffPath?: string;
  result?: string;
  status: 'running' | 'done';
}

interface WorkbenchMsg {
  key: string;
  role: 'user' | 'assistant';
  content: string;
  thinking: string;
  tools: CodingToolItem[];
  streaming?: boolean;
}

interface Props {
  onBackToCloud?: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

let seq = 1;
const nextKey = (p: string) => `${p}-${seq++}`;

export function CodingWorkbench({ onBackToCloud, onToast }: Props) {
  const [workspaceInput, setWorkspaceInput] = useState('.');
  const [workspaceRoot, setWorkspaceRoot] = useState('');
  const [gitBranch, setGitBranch] = useState('');
  const [sandbox, setSandbox] = useState<SandboxMode>('workspace-write');
  const [approval, setApproval] = useState<ApprovalPolicy>('on-request');
  const [bwrapOk, setBwrapOk] = useState<boolean | undefined>(undefined);
  const [providers, setProviders] = useState<ProviderModels[]>([]);
  const [provider, setProvider] = useState('');
  const [model, setModel] = useState('');

  const [engineReady, setEngineReady] = useState(false);
  const [connecting, setConnecting] = useState(false);
  const [error, setError] = useState('');

  const [messages, setMessages] = useState<WorkbenchMsg[]>([]);
  const [pendingApproval, setPendingApproval] = useState<ApprovalRequestData | null>(null);
  const [approvalBusy, setApprovalBusy] = useState(false);
  const [input, setInput] = useState('');
  const [running, setRunning] = useState(false);

  const [diffOpen, setDiffOpen] = useState(false);
  const [gitStatusText, setGitStatusText] = useState('');
  const [gitDiffText, setGitDiffText] = useState('');

  const activeAsstKeyRef = useRef<string | null>(null);
  const scrollRef = useRef<HTMLDivElement>(null);

  const scrollToEnd = useCallback(() => {
    const el = scrollRef.current;
    if (el) el.scrollTop = el.scrollHeight;
  }, []);

  useEffect(() => {
    scrollToEnd();
  }, [messages, pendingApproval, scrollToEnd]);

  const startEngine = useCallback(
    async (opts?: { cwd?: string; sandbox?: SandboxMode; approval?: ApprovalPolicy }) => {
      setConnecting(true);
      setError('');
      try {
        const init = await localAgentStart({
          cwd: opts?.cwd ?? workspaceInput,
          sandbox: opts?.sandbox ?? sandbox,
          approval: opts?.approval ?? approval,
        });
        setWorkspaceRoot(init.workspace_root);
        setWorkspaceInput(init.workspace_root);
        setGitBranch(init.git_branch || '');
        setSandbox(init.sandbox_mode || 'workspace-write');
        setApproval(init.approval_policy || 'on-request');
        setBwrapOk(init.bwrap_available);
        setProviders(init.providers || []);
        setProvider((prev) => prev || init.default_provider || init.providers?.[0]?.provider_id || '');
        setModel((prev) => prev || init.default_model || init.providers?.[0]?.models?.[0] || '');
        setEngineReady(true);
        onToast('success', '本地 Coding 引擎已就绪');
      } catch (err) {
        const msg = err instanceof Error ? err.message : String(err);
        setError(msg);
        setEngineReady(false);
      } finally {
        setConnecting(false);
      }
    },
    [approval, onToast, sandbox, workspaceInput],
  );

  useEffect(() => {
    void startEngine();
    let unlisten: (() => void) | undefined;
    void listenLocalAgentEvents((ev) => {
      const p = ev.params || {};
      const key = activeAsstKeyRef.current;

      if (ev.method === 'agent/exited') {
        setEngineReady(false);
        setRunning(false);
        setPendingApproval(null);
        return;
      }

      if (ev.method === 'approval/request') {
        setPendingApproval({
          request_id: String(p.request_id || ''),
          tool_name: String(p.tool_name || ''),
          summary: String(p.summary || ''),
          command: p.command ? String(p.command) : undefined,
          path: p.path ? String(p.path) : undefined,
          reason: p.reason ? String(p.reason) : undefined,
          diff_preview: p.diff_preview ? String(p.diff_preview) : undefined,
        });
        return;
      }

      if (!key) return;
      const updateAsst = (fn: (m: WorkbenchMsg) => WorkbenchMsg) => {
        setMessages((prev) => prev.map((m) => (m.key === key ? fn(m) : m)));
      };

      if (ev.method === 'turn/delta') {
        const delta = String(p.content || '');
        if (delta) updateAsst((m) => ({ ...m, content: m.content + delta }));
      } else if (ev.method === 'turn/thinking') {
        const delta = String(p.content || '');
        if (delta) updateAsst((m) => ({ ...m, thinking: m.thinking + delta }));
      } else if (ev.method === 'tool/call') {
        const item: CodingToolItem = {
          id: String(p.id || nextKey('tc')),
          name: String(p.name || 'tool'),
          arguments: String(p.arguments || '{}'),
          output: '',
          status: 'running',
        };
        updateAsst((m) => ({ ...m, tools: [...m.tools, item] }));
      } else if (ev.method === 'tool/output') {
        const callId = String(p.tool_call_id || '');
        const chunk = String(p.chunk || '');
        if (chunk) {
          updateAsst((m) => ({
            ...m,
            tools: m.tools.map((t) =>
              t.id === callId ? { ...t, output: t.output + chunk } : t,
            ),
          }));
        }
      } else if (ev.method === 'tool/diff') {
        const callId = String(p.tool_call_id || '');
        const diff = String(p.diff || '');
        const path = String(p.path || '');
        updateAsst((m) => ({
          ...m,
          tools: m.tools.map((t) =>
            t.id === callId ? { ...t, diff, diffPath: path } : t,
          ),
        }));
      } else if (ev.method === 'tool/result') {
        const callId = String(p.tool_call_id || '');
        const result = String(p.result || '');
        updateAsst((m) => ({
          ...m,
          tools: m.tools.map((t) =>
            t.id === callId ? { ...t, result, status: 'done' } : t,
          ),
        }));
      } else if (ev.method === 'turn/error') {
        setError(String(p.message || '执行失败'));
        setRunning(false);
        setPendingApproval(null);
        updateAsst((m) => ({ ...m, streaming: false }));
        activeAsstKeyRef.current = null;
      } else if (ev.method === 'turn/done') {
        setRunning(false);
        setPendingApproval(null);
        updateAsst((m) => ({ ...m, streaming: false }));
        activeAsstKeyRef.current = null;
      }
    }).then((fn) => {
      unlisten = fn;
    });

    return () => {
      unlisten?.();
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  async function applyWorkspaceSettings(next?: {
    path?: string;
    sandbox?: SandboxMode;
    approval?: ApprovalPolicy;
  }) {
    const targetPath = next?.path ?? workspaceInput;
    const targetSb = next?.sandbox ?? sandbox;
    const targetAp = next?.approval ?? approval;
    if (!engineReady) {
      await startEngine({ cwd: targetPath, sandbox: targetSb, approval: targetAp });
      return;
    }
    try {
      const res = await localAgentRpc<{
        workspace_root: string;
        sandbox_mode: SandboxMode;
        approval_policy: ApprovalPolicy;
        git_branch?: string;
      }>('workspace/set', {
        path: targetPath,
        sandbox_mode: targetSb,
        approval_policy: targetAp,
      });
      setWorkspaceRoot(res.workspace_root);
      setWorkspaceInput(res.workspace_root);
      setSandbox(res.sandbox_mode);
      setApproval(res.approval_policy);
      setGitBranch(res.git_branch || '');
      onToast('success', '工作区设置已更新');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handlePickDir() {
    const dir = await pickWorkspaceDir();
    if (dir) {
      setWorkspaceInput(dir);
      await applyWorkspaceSettings({ path: dir });
    }
  }

  async function refreshDiff() {
    setDiffOpen(true);
    try {
      const res = await localAgentRpc<{ branch?: string; status?: string; diff?: string }>(
        'workspace/git_diff',
      );
      setGitBranch(res.branch || '');
      setGitStatusText(res.status || '');
      setGitDiffText(res.diff || '');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleSend() {
    const prompt = input.trim();
    if (!prompt || running || !engineReady) return;
    setInput('');
    setError('');
    setRunning(true);

    const userMsg: WorkbenchMsg = {
      key: nextKey('u'),
      role: 'user',
      content: prompt,
      thinking: '',
      tools: [],
    };
    const asstKey = nextKey('a');
    activeAsstKeyRef.current = asstKey;
    const asstMsg: WorkbenchMsg = {
      key: asstKey,
      role: 'assistant',
      content: '',
      thinking: '',
      tools: [],
      streaming: true,
    };
    setMessages((prev) => [...prev, userMsg, asstMsg]);

    try {
      await localAgentRpc('turn/start', {
        session_id: 'local',
        prompt,
        provider: provider || undefined,
        model: model || undefined,
      });
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      setError(msg);
      setRunning(false);
      activeAsstKeyRef.current = null;
      setMessages((prev) =>
        prev.map((m) => (m.key === asstKey ? { ...m, streaming: false } : m)),
      );
    }
  }

  async function handleCancel() {
    try {
      await localAgentRpc('turn/cancel');
      setPendingApproval(null);
    } catch {
      // Ignore cancel errors.
    }
  }

  async function handleApproval(decision: ApprovalDecision, feedback: string) {
    if (!pendingApproval) return;
    setApprovalBusy(true);
    try {
      await respondLocalApproval(pendingApproval.request_id, decision, feedback);
      setPendingApproval(null);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    } finally {
      setApprovalBusy(false);
    }
  }

  async function handleResetSession() {
    setMessages([]);
    setPendingApproval(null);
    setError('');
    if (engineReady) {
      await localAgentRpc('session/reset').catch(() => undefined);
    }
  }

  async function handleRestart() {
    await localAgentStop().catch(() => undefined);
    await startEngine();
  }

  const modelOptions: { provider: string; model: string; label: string }[] = [];
  for (const p of providers) {
    for (const m of p.models || []) {
      modelOptions.push({ provider: p.provider_id, model: m, label: `${p.provider_name} / ${m}` });
    }
  }

  return (
    <div className="workbench">
      <header className="workspace-bar">
        <div className="workspace-bar-left">
          {onBackToCloud && (
            <button type="button" className="btn-secondary btn-sm" onClick={onBackToCloud}>
              ← 云端对话
            </button>
          )}
          <span className={`engine-dot ${engineReady ? 'online' : 'offline'}`} />
          <strong>本地工作台</strong>
          {gitBranch && <span className="wb-badge">git: {gitBranch}</span>}
          {bwrapOk !== undefined && (
            <span className="wb-badge muted">{bwrapOk ? 'bwrap 沙箱' : 'direct'}</span>
          )}
        </div>
        <div className="workspace-bar-right">
          <button type="button" className="btn-secondary btn-sm" onClick={() => void refreshDiff()}>
            Git Diff
          </button>
          <button type="button" className="btn-secondary btn-sm" onClick={() => void handleResetSession()}>
            清空
          </button>
          <button type="button" className="btn-secondary btn-sm" disabled={connecting} onClick={() => void handleRestart()}>
            {connecting ? '启动中…' : '重启引擎'}
          </button>
        </div>
      </header>

      <div className="workbench-controls">
        <div className="wb-path-group">
          <input
            type="text"
            value={workspaceInput}
            placeholder="本地代码仓库路径"
            onChange={(e) => setWorkspaceInput(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === 'Enter') void applyWorkspaceSettings({ path: workspaceInput });
            }}
          />
          <button type="button" className="btn-secondary btn-sm" onClick={() => void handlePickDir()}>
            选择目录
          </button>
          <button
            type="button"
            className="btn-secondary btn-sm"
            onClick={() => void applyWorkspaceSettings({ path: workspaceInput })}
          >
            切换
          </button>
        </div>
        <select
          aria-label="沙箱模式"
          value={sandbox}
          onChange={(e) => {
            const v = e.target.value as SandboxMode;
            setSandbox(v);
            void applyWorkspaceSettings({ sandbox: v });
          }}
        >
          <option value="read-only">只读沙箱</option>
          <option value="workspace-write">工作区可写</option>
          <option value="danger-full-access">完全权限</option>
        </select>
        <select
          aria-label="审批策略"
          value={approval}
          onChange={(e) => {
            const v = e.target.value as ApprovalPolicy;
            setApproval(v);
            void applyWorkspaceSettings({ approval: v });
          }}
        >
          <option value="untrusted">严格审批 (untrusted)</option>
          <option value="on-request">按需审批 (on-request)</option>
          <option value="on-failure">失败审批 (on-failure)</option>
          <option value="never">自动放行 (never)</option>
        </select>
        {modelOptions.length > 0 && (
          <select
            aria-label="模型"
            value={`${provider}::${model}`}
            onChange={(e) => {
              const [p, m] = e.target.value.split('::');
              setProvider(p || '');
              setModel(m || '');
            }}
          >
            {modelOptions.map((o) => (
              <option key={`${o.provider}::${o.model}`} value={`${o.provider}::${o.model}`}>
                {o.label}
              </option>
            ))}
          </select>
        )}
      </div>

      <div className="workbench-body">
        <div className="workbench-timeline" ref={scrollRef}>
          {messages.length === 0 && (
            <div className="wb-empty">
              <h3>pico-agent 本地代码工作台</h3>
              <p className="muted">
                当前目录：<code>{workspaceRoot || workspaceInput}</code>
              </p>
              <p className="muted">
                内置工具：<code>read_file</code> · <code>list_dir</code> ·{' '}
                <code>search_files</code> · <code>apply_patch</code> · <code>shell_exec</code>
              </p>
            </div>
          )}

          {messages.map((m) => (
            <div key={m.key} className={`wb-msg wb-msg-${m.role}`}>
              <div className="wb-msg-role">{m.role === 'user' ? '你' : 'Agent'}</div>
              {m.thinking && (
                <details className="wb-thinking">
                  <summary>思考过程</summary>
                  <pre>{m.thinking}</pre>
                </details>
              )}
              {m.tools.map((t) => (
                <div key={t.id} className={`wb-tool wb-tool-${t.status}`}>
                  <div className="wb-tool-head">
                    <span className="wb-tool-name">{t.name}</span>
                    <span className="muted-mono">{t.status === 'running' ? '执行中…' : '完成'}</span>
                  </div>
                  <pre className="wb-tool-args">{t.arguments}</pre>
                  {t.output && <pre className="terminal-output">{t.output}</pre>}
                  {t.diff && <DiffViewer diff={t.diff} title={t.diffPath || 'Patch Diff'} />}
                  {t.result && !t.diff && (
                    <details className="wb-tool-result">
                      <summary>结果</summary>
                      <pre>{t.result.slice(0, 4000)}</pre>
                    </details>
                  )}
                </div>
              ))}
              {m.content && <Markdown content={m.content} />}
              {m.streaming && !m.content && m.tools.length === 0 && (
                <div className="muted">正在思考…</div>
              )}
            </div>
          ))}

          {pendingApproval && (
            <ApprovalCard
              request={pendingApproval}
              busy={approvalBusy}
              onRespond={(d, f) => void handleApproval(d, f)}
            />
          )}

          {error && <div className="wb-error">{error}</div>}
        </div>

        {diffOpen && (
          <aside className="wb-diff-drawer">
            <div className="wb-diff-drawer-head">
              <strong>Git 变更 ({gitBranch || 'HEAD'})</strong>
              <button type="button" className="icon-btn" onClick={() => setDiffOpen(false)}>
                ✕
              </button>
            </div>
            {gitStatusText && (
              <pre className="terminal-output">{gitStatusText}</pre>
            )}
            {gitDiffText ? (
              <DiffViewer diff={gitDiffText} title="Working Tree Diff" defaultOpen />
            ) : (
              <p className="muted" style={{ padding: 12 }}>当前工作区无未提交变更</p>
            )}
          </aside>
        )}
      </div>

      <div className="wb-composer">
        <textarea
          rows={2}
          placeholder="输入编程任务（例如：查找并修复某个 Bug，或新增单元测试）…"
          value={input}
          disabled={!engineReady || running}
          onChange={(e) => setInput(e.target.value)}
          onKeyDown={(e) => {
            if (e.key === 'Enter' && (e.ctrlKey || e.metaKey || !e.shiftKey)) {
              e.preventDefault();
              void handleSend();
            }
          }}
        />
        {running ? (
          <button type="button" className="btn-danger" onClick={() => void handleCancel()}>
            停止
          </button>
        ) : (
          <button
            type="button"
            className="btn-primary"
            disabled={!engineReady || !input.trim()}
            onClick={() => void handleSend()}
          >
            发送
          </button>
        )}
      </div>
    </div>
  );
}
