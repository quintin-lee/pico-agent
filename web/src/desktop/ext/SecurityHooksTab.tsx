import { useCallback, useEffect, useState } from 'react';
import { extSource } from './extSource';
import type { HooksListResponse, HostConfigRead, HostDoctorReport } from './extTypes';

interface Props {
  projectId?: string;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function SecurityHooksTab({ projectId, onToast }: Props) {
  const [cfg, setCfg] = useState<HostConfigRead | null>(null);
  const [hooks, setHooks] = useState<HooksListResponse | null>(null);
  const [doctor, setDoctor] = useState<HostDoctorReport | null>(null);

  const load = useCallback(async () => {
    try {
      const [c, hk] = await Promise.all([
        extSource.readConfig(projectId ? { projectId } : undefined),
        extSource.listHooks(projectId),
      ]);
      setCfg(c);
      setHooks(hk);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to load security settings');
    }
  }, [onToast, projectId]);

  useEffect(() => {
    void load();
  }, [load]);

  const handleSetTrust = async (trusted: boolean) => {
    if (!projectId) return;
    try {
      const res = await extSource.setTrust(projectId, trusted);
      setCfg((prev) => (prev ? { ...prev, trustLevel: res.trustLevel, restricted: res.restricted } : prev));
      onToast('success', `Project marked ${res.trustLevel}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to update trust');
    }
  };

  const handleToggleSandboxNet = async (enabled: boolean) => {
    try {
      const next = await extSource.updateConfig({
        projectId,
        scope: projectId ? 'workspace' : 'user',
        updates: { sandbox_network_access: enabled },
      });
      setCfg(next);
      onToast('success', `Sandbox network access ${enabled ? 'enabled' : 'disabled'}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Cannot change sandbox network access');
    }
  };

  const handleDoctor = async () => {
    try {
      const rep = await extSource.runDoctor(projectId);
      setDoctor(rep);
      onToast(rep.ok ? 'success' : 'info', rep.ok ? 'Doctor check passed' : rep.providerWarning || 'Issues detected');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Doctor failed');
    }
  };

  const hookGroups: Array<{ label: string; cmds: string[]; matchers?: string[] }> = hooks
    ? [
        { label: 'PreToolUse', cmds: hooks.events.pre_tool_use, matchers: hooks.events.pre_tool_matchers },
        { label: 'PostToolUse', cmds: hooks.events.post_tool_use, matchers: hooks.events.post_tool_matchers },
        { label: 'UserPromptSubmit', cmds: hooks.events.user_prompt_submit },
        { label: 'Stop', cmds: hooks.events.stop },
        { label: 'SessionStart', cmds: hooks.events.session_start },
        { label: 'SessionEnd', cmds: hooks.events.session_end },
        { label: 'PreCompact', cmds: hooks.events.pre_compact },
        { label: 'PostCompact', cmds: hooks.events.post_compact },
        { label: 'SubagentStart', cmds: hooks.events.subagent_start, matchers: hooks.events.subagent_start_matchers },
        { label: 'SubagentStop', cmds: hooks.events.subagent_stop, matchers: hooks.events.subagent_stop_matchers },
        { label: 'PermissionRequest', cmds: hooks.events.permission_request, matchers: hooks.events.permission_request_matchers },
        { label: 'Notification', cmds: hooks.events.notification, matchers: hooks.events.notification_matchers },
        { label: 'Elicitation', cmds: hooks.events.elicitation, matchers: hooks.events.elicitation_matchers },
      ].filter((g) => g.cmds.length > 0)
    : [];

  return (
    <div className="ds-ext-stack">
      <section className="ds-ext-card">
        <h3>Workspace Trust &amp; Sandbox</h3>
        {cfg && (
          <>
            <dl className="ds-kv-list">
              <dt>Sandbox</dt><dd>{cfg.sandboxMode} ({cfg.sandboxBackend})</dd>
              <dt>Approval</dt><dd>{cfg.approvalPolicy}</dd>
              <dt>Isolation</dt>
              <dd>
                bwrap: {cfg.bwrapAvailable ? 'yes' : 'no'} · landlock: {cfg.landlockAvailable ? `yes (ABI ${cfg.landlockAbi})` : 'no'}
              </dd>
              <dt>Trust Level</dt><dd>{cfg.trustLevel}{cfg.restricted ? ' (restricted)' : ''}</dd>
            </dl>
            <div className="ds-card-actions">
              {projectId ? (
                <>
                  <button type="button" className="ds-btn ds-btn-primary" onClick={() => void handleSetTrust(true)}>
                    Mark Trusted
                  </button>
                  <button type="button" className="ds-btn ds-btn-danger" onClick={() => void handleSetTrust(false)}>
                    Mark Untrusted
                  </button>
                </>
              ) : (
                <span className="ds-muted ds-small">Select a project above to change trust level.</span>
              )}
              <label className="ds-checkbox-row">
                <input
                  type="checkbox"
                  checked={cfg.sandboxNetworkAccess}
                  onChange={(e) => void handleToggleSandboxNet(e.target.checked)}
                />
                Allow sandbox network
              </label>
            </div>
            {cfg.requirements && (
              <div className="ds-warnings-box">
                <strong>Enterprise requirements.toml enforced</strong>
                <pre className="ds-ext-pre ds-mono">{JSON.stringify(cfg.requirements, null, 2)}</pre>
              </div>
            )}
          </>
        )}
      </section>

      <section className="ds-ext-card">
        <h3>Instruction Files ({cfg?.instructionFiles.length ?? 0})</h3>
        {!cfg || cfg.instructionFiles.length === 0 ? (
          <p className="ds-muted">No AGENTS.md / CLAUDE.md files found for this scope.</p>
        ) : (
          <ul className="ds-plain-list ds-mono ds-small">
            {cfg.instructionFiles.map((fp) => (
              <li key={fp}>{fp}</li>
            ))}
          </ul>
        )}
      </section>

      <section className="ds-ext-card">
        <div className="ds-card-head">
          <h3>Lifecycle Hooks ({hooks?.totalCount ?? 0})</h3>
          <span className="ds-badge">{hooks?.enabled ? 'enabled' : 'disabled'}</span>
        </div>
        {hookGroups.length === 0 ? (
          <p className="ds-muted">No hooks configured.</p>
        ) : (
          <div className="ds-list-stack">
            {hookGroups.map((g) => (
              <div key={g.label} className="ds-hook-group">
                <strong>{g.label}</strong>
                {g.cmds.map((c, idx) => (
                  <div key={idx} className="ds-mono ds-small ds-muted">
                    {g.matchers?.[idx] ? `[${g.matchers[idx]}] ` : ''}{c}
                  </div>
                ))}
              </div>
            ))}
          </div>
        )}
      </section>

      <section className="ds-ext-card">
        <div className="ds-card-head">
          <h3>Diagnostics</h3>
          <button type="button" className="ds-btn ds-btn-primary" onClick={() => void handleDoctor()}>
            Run Doctor
          </button>
        </div>
        {doctor && (
          <dl className="ds-kv-list">
            <dt>Provider</dt>
            <dd>{doctor.providerReady ? `${doctor.provider} / ${doctor.model}` : doctor.providerWarning || 'Not ready'}</dd>
            <dt>Context</dt><dd>{doctor.contextWindow} tokens</dd>
            <dt>Counts</dt>
            <dd>
              skills: {doctor.skills} · prompts: {doctor.prompts} · MCP: {doctor.mcpServers} · rules: {doctor.execPolicyRules} · hooks: {doctor.hooks}
            </dd>
          </dl>
        )}
      </section>
    </div>
  );
}
