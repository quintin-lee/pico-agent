import { useCallback, useEffect, useState } from 'react';
import { extSource } from './extSource';
import type { ExecPolicyCheckResult, ExecPolicyRule } from './extTypes';

interface Props {
  projectId?: string;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function PolicySettingsTab({ projectId, onToast }: Props) {
  const [rules, setRules] = useState<ExecPolicyRule[]>([]);
  const [prefix, setPrefix] = useState('');
  const [action, setAction] = useState<'allow' | 'prompt' | 'forbid'>('allow');
  const [scope, setScope] = useState<'user' | 'workspace'>(projectId ? 'workspace' : 'user');
  const [cmd, setCmd] = useState('');
  const [checkRes, setCheckRes] = useState<ExecPolicyCheckResult | null>(null);

  useEffect(() => {
    setScope(projectId ? 'workspace' : 'user');
  }, [projectId]);

  const load = useCallback(async () => {
    try {
      setRules(await extSource.listExecRules(projectId));
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to load exec policy rules');
    }
  }, [onToast, projectId]);

  useEffect(() => {
    void load();
  }, [load]);

  const handleAdd = async () => {
    if (!prefix.trim()) return;
    try {
      const next = await extSource.addExecRule({
        projectId: scope === 'workspace' ? projectId : undefined,
        scope,
        prefix: prefix.trim(),
        action,
      });
      setRules(next);
      setPrefix('');
      onToast('success', 'Rule saved');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to add rule');
    }
  };

  const handleRemove = async (rulePrefix: string) => {
    try {
      const next = await extSource.removeExecRule({
        projectId: scope === 'workspace' ? projectId : undefined,
        scope,
        prefix: rulePrefix,
      });
      setRules(next);
      onToast('info', `Removed rule "${rulePrefix}"`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to remove rule');
    }
  };

  const handleCheck = async () => {
    if (!cmd.trim()) return;
    try {
      setCheckRes(await extSource.checkExecPolicy({ projectId, command: cmd.trim() }));
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Check failed');
    }
  };

  return (
    <div className="ds-ext-stack">
      <section className="ds-ext-card">
        <h3>ExecPolicy Rules ({rules.length})</h3>
        {rules.length === 0 ? (
          <p className="ds-muted">No custom exec policy rules configured.</p>
        ) : (
          <div className="ds-list-stack">
            {rules.map((r) => (
              <div key={`${r.prefix}:${r.action}`} className="ds-list-row">
                <div className="ds-list-row-main">
                  <div className="ds-badge-row">
                    <span className="ds-mono">{r.prefix}</span>
                    <span className={`ds-badge ds-act-${r.action}`}>{r.action}</span>
                  </div>
                  {r.justification && <div className="ds-muted ds-small">{r.justification}</div>}
                </div>
                <button
                  type="button"
                  className="ds-btn ds-btn-danger"
                  onClick={() => void handleRemove(r.prefix)}
                >
                  Remove
                </button>
              </div>
            ))}
          </div>
        )}
      </section>

      <section className="ds-ext-card">
        <h3>Add Rule</h3>
        <div className="ds-ext-form-row">
          <label>
            Command Prefix
            <input
              className="ds-ext-input ds-mono"
              value={prefix}
              onChange={(e) => setPrefix(e.target.value)}
              placeholder="e.g. git status"
            />
          </label>
          <label>
            Action
            <select
              className="ds-ext-select"
              value={action}
              onChange={(e) => setAction(e.target.value as 'allow' | 'prompt' | 'forbid')}
            >
              <option value="allow">allow</option>
              <option value="prompt">prompt</option>
              <option value="forbid">forbid</option>
            </select>
          </label>
          <label>
            Scope
            <select
              className="ds-ext-select"
              value={scope}
              onChange={(e) => setScope(e.target.value as 'user' | 'workspace')}
            >
              <option value="user">User</option>
              <option value="workspace" disabled={!projectId}>
                Project
              </option>
            </select>
          </label>
        </div>
        <button type="button" className="ds-btn ds-btn-primary" onClick={() => void handleAdd()}>
          Save Rule
        </button>
      </section>

      <section className="ds-ext-card">
        <h3>Command Policy Simulator</h3>
        <div className="ds-ext-toolbar">
          <input
            className="ds-ext-input ds-mono"
            value={cmd}
            onChange={(e) => setCmd(e.target.value)}
            placeholder="Test a shell command, e.g. rm -rf /tmp/foo"
            onKeyDown={(e) => {
              if (e.key === 'Enter') void handleCheck();
            }}
          />
          <button type="button" className="ds-btn ds-btn-primary" onClick={() => void handleCheck()}>
            Check
          </button>
        </div>
        {checkRes && (
          <div className="ds-check-box">
            <div className="ds-badge-row">
              <strong>Decision: {checkRes.decision}</strong>
              <span className="ds-badge">rule: {checkRes.matchedRule}</span>
              {checkRes.safeReadonly && <span className="ds-badge is-ok">safe-readonly</span>}
              {checkRes.dangerous && <span className="ds-badge ds-act-forbid">dangerous</span>}
              {checkRes.chained && <span className="ds-badge">chained</span>}
            </div>
            {checkRes.reason && <div className="ds-muted ds-small">{checkRes.reason}</div>}
          </div>
        )}
      </section>
    </div>
  );
}
