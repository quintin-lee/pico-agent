import { useEffect, useState } from 'react';
import {
  localAgentRpc,
  type ConfigReadResult,
  type DoctorReport,
  type ExecPolicyCheckResult,
  type ExecPolicyRule,
  type FeatureFlags,
  type McpResourceInfo,
  type McpServerInfo,
} from '../localAgent';
import type { ToastFn } from '../workbenchTypes';

interface PolicyMcpDrawerProps {
  trustLevel: string;
  onTrustLevelChange: (level: string) => void;
  features: FeatureFlags | null;
  onFeaturesChange: (features: FeatureFlags) => void;
  onWebSearchChange: (enabled: boolean) => void;
  onClose: () => void;
  onToast: ToastFn;
}

export function PolicyMcpDrawer({
  trustLevel,
  onTrustLevelChange,
  features,
  onFeaturesChange,
  onWebSearchChange,
  onClose,
  onToast,
}: PolicyMcpDrawerProps) {
  const [doctorReport, setDoctorReport] = useState<DoctorReport | null>(null);
  const [verbosity, setVerbosity] = useState('default');
  const [sandboxNet, setSandboxNet] = useState(false);
  const [mcpServers, setMcpServers] = useState<McpServerInfo[]>([]);
  const [mcpResources, setMcpResources] = useState<McpResourceInfo[]>([]);
  const [policyRules, setPolicyRules] = useState<ExecPolicyRule[]>([]);
  const [newRulePrefix, setNewRulePrefix] = useState('');
  const [newRuleAction, setNewRuleAction] = useState<'allow' | 'prompt' | 'forbid'>('allow');
  const [checkCmd, setCheckCmd] = useState('');
  const [checkResult, setCheckResult] = useState<ExecPolicyCheckResult | null>(null);

  useEffect(() => {
    let cancelled = false;
    void Promise.all([
      localAgentRpc<{ servers?: McpServerInfo[] }>('mcp/list'),
      localAgentRpc<{ features?: FeatureFlags }>('features/list'),
      localAgentRpc<{ rules?: ExecPolicyRule[] }>('exec_policy/list'),
      localAgentRpc<ConfigReadResult>('config/read'),
    ])
      .then(([mc, ft, rl, cfg]) => {
        if (cancelled) return;
        setMcpServers(mc.servers || []);
        if (ft.features) onFeaturesChange(ft.features);
        setPolicyRules(rl.rules || []);
        if (cfg.trust_level) onTrustLevelChange(cfg.trust_level);
        if (cfg.model_verbosity) setVerbosity(cfg.model_verbosity);
        if (typeof cfg.sandbox_network_access === 'boolean') setSandboxNet(cfg.sandbox_network_access);
      })
      .catch((err) => {
        if (!cancelled) onToast('error', err instanceof Error ? err.message : String(err));
      });
    return () => {
      cancelled = true;
    };
  }, [onFeaturesChange, onToast, onTrustLevelChange]);

  async function handleSetTrust(trusted: boolean) {
    try {
      const res = await localAgentRpc<{ trust_level?: string }>('config/trust', { trusted });
      onTrustLevelChange(res.trust_level || (trusted ? 'trusted' : 'untrusted'));
      onToast('success', `Workspace set to ${trusted ? 'trusted' : 'untrusted'}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleRunDoctor() {
    try {
      const res = await localAgentRpc<DoctorReport>('doctor/run');
      setDoctorReport(res);
      onToast(
        res.ok ? 'success' : 'info',
        res.ok ? 'Doctor check passed' : `Doctor note: ${res.provider_warning || 'Please check configuration'}`,
      );
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleUpdateVerbosity(v: string) {
    const prev = verbosity;
    setVerbosity(v);
    try {
      await localAgentRpc('config/update', { model_verbosity: v });
      onToast('success', `Verbosity set to ${v}`);
    } catch (err) {
      setVerbosity(prev);
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleToggleSandboxNet(enabled: boolean) {
    const prev = sandboxNet;
    setSandboxNet(enabled);
    try {
      await localAgentRpc('config/update', { sandbox_network_access: enabled });
      onToast('success', `Sandbox network access ${enabled ? 'enabled' : 'disabled'} by default`);
    } catch (err) {
      setSandboxNet(prev);
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleRemoveMcp(name: string) {
    try {
      const res = await localAgentRpc<{ servers?: McpServerInfo[] }>('mcp/remove', { name });
      setMcpServers(res.servers || []);
      onToast('success', `Removed MCP ${name}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleToggleMcp(srv: McpServerInfo) {
    try {
      const res = await localAgentRpc<{ servers?: McpServerInfo[] }>('mcp/toggle', {
        name: srv.name,
        enabled: !srv.enabled,
      });
      setMcpServers(res.servers || []);
      onToast('success', `MCP ${srv.name} ${!srv.enabled ? 'enabled' : 'disabled'}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleTestMcp(name: string) {
    try {
      const res = await localAgentRpc<{ ok: boolean; tool_count: number; error: string }>('mcp/test', {
        name,
      });
      if (res.ok) {
        onToast('success', `MCP ${name} connected (${res.tool_count} tools)`);
      } else {
        onToast('error', `MCP ${name} test failed: ${res.error}`);
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleToggleFeature(key: keyof FeatureFlags, enabled: boolean) {
    try {
      const res = await localAgentRpc<{ features?: FeatureFlags }>('features/update', {
        name: key,
        enabled,
      });
      if (res.features) {
        onFeaturesChange(res.features);
        onWebSearchChange(res.features.web_search);
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleAddRule() {
    if (!newRulePrefix.trim()) return;
    try {
      const res = await localAgentRpc<{ rules?: ExecPolicyRule[] }>('exec_policy/add', {
        prefix: newRulePrefix.trim(),
        action: newRuleAction,
      });
      setPolicyRules(res.rules || []);
      setNewRulePrefix('');
      onToast('success', 'Rules saved');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleRemoveRule(prefix: string) {
    try {
      const res = await localAgentRpc<{ rules?: ExecPolicyRule[] }>('exec_policy/remove', { prefix });
      setPolicyRules(res.rules || []);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  async function handleCheckCommand() {
    if (!checkCmd.trim()) return;
    try {
      const res = await localAgentRpc<ExecPolicyCheckResult>('exec_policy/check', {
        command: checkCmd.trim(),
      });
      setCheckResult(res);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  }

  return (
    <aside className="wb-diff-drawer">
      <div className="wb-diff-drawer-head">
        <strong>Policy, Features & MCP</strong>
        <button type="button" className="icon-btn" onClick={onClose}>
          ✕
        </button>
      </div>
      <div className="wb-drawer-list">
        <div className="wb-drawer-item">
          <div className="wb-drawer-item-title">Workspace trust & diagnostics ({trustLevel || 'unset'})</div>
          <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
            <button type="button" className="btn-secondary btn-sm" onClick={() => void handleSetTrust(true)}>
               Trust
            </button>
            <button type="button" className="btn-secondary btn-sm" onClick={() => void handleSetTrust(false)}>
               Restrict
            </button>
            <button type="button" className="btn-secondary btn-sm" onClick={() => void handleRunDoctor()}>
               Run Doctor
            </button>
          </div>
          {doctorReport && (
            <div className="muted-mono" style={{ marginTop: 6 }}>
              backend={doctorReport.sandbox_backend || (doctorReport.bwrap_available ? 'bwrap' : 'direct')} · landlock={doctorReport.landlock_available ? `abi${doctorReport.landlock_abi ?? 1}` : 'off'} · docs={doctorReport.instruction_files} · skills={doctorReport.skills} · prompts={doctorReport.prompts} · rules={doctorReport.exec_policy_rules} · mcp={doctorReport.mcp_servers}
            </div>
          )}
        </div>

        <div className="wb-drawer-item">
          <div className="wb-drawer-item-title">Feature flags</div>
          {features && (
            <div style={{ display: 'flex', flexDirection: 'column', gap: 4, marginTop: 6 }}>
              {(Object.keys(features) as (keyof FeatureFlags)[]).map((fk) => (
                <label key={fk} className="wb-toggle">
                  <input
                    type="checkbox"
                    checked={features[fk]}
                    onChange={(e) => void handleToggleFeature(fk, e.target.checked)}
                  />
                  {fk}
                </label>
              ))}
            </div>
          )}
          <div style={{ display: 'flex', flexDirection: 'column', gap: 6, marginTop: 8 }}>
            <label className="wb-toggle">
              <input
                type="checkbox"
                checked={sandboxNet}
                onChange={(e) => void handleToggleSandboxNet(e.target.checked)}
              />
              sandbox_network_access
            </label>
            <div className="wb-drawer-actions">
              <span className="muted-mono">verbosity:</span>
              <select value={verbosity} onChange={(e) => void handleUpdateVerbosity(e.target.value)}>
                <option value="default">default</option>
                <option value="low">low</option>
                <option value="medium">medium</option>
                <option value="high">high</option>
              </select>
            </div>
          </div>
        </div>

        <div className="wb-drawer-item">
          <div className="wb-drawer-item-title">Local MCP ({mcpServers.length})</div>
          {mcpServers.length === 0 && <div className="muted">No local MCP servers configured</div>}
          {mcpServers.map((s) => (
            <div key={s.name} style={{ marginTop: 6 }}>
              <div className="muted-mono">
                {s.enabled ? '[ON]' : '[OFF]'} {s.name} ({s.transport})
              </div>
              <div className="wb-drawer-actions">
                <button type="button" className="btn-secondary btn-sm" onClick={() => void handleToggleMcp(s)}>
                  {s.enabled ? 'Disabled' : 'Enabled'}
                </button>
                <button type="button" className="btn-secondary btn-sm" onClick={() => void handleTestMcp(s.name)}>
                   Test
                </button>
                <button type="button" className="btn-secondary btn-sm" onClick={() => void handleRemoveMcp(s.name)}>
                   Delete
                </button>
              </div>
            </div>
          ))}
          <div className="wb-drawer-actions" style={{ marginTop: 8 }}>
            <button
              type="button"
              className="btn-secondary btn-sm"
              onClick={() => {
                void localAgentRpc<{ resources?: McpResourceInfo[] }>('mcp/resources')
                  .then((r) => {
                    setMcpResources(Array.isArray(r.resources) ? r.resources : []);
                    onToast('success', `Loaded ${(r.resources || []).length} MCP resources`);
                  })
                  .catch((e) => onToast('error', e instanceof Error ? e.message : String(e)));
              }}
            >
               Load MCP Resources
            </button>
          </div>
          {mcpResources.map((res) => (
            <div key={`${res.server}-${res.uri}`} className="muted-mono" style={{ marginTop: 4 }}>
              {res.server} · {res.uri}{res.name ? ` (${res.name})` : ''}
            </div>
          ))}
        </div>

        <div className="wb-drawer-item">
          <div className="wb-drawer-item-title">ExecPolicy check</div>
          <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
            <input
              type="text"
              placeholder="Enter a command to test the policy"
              value={checkCmd}
              onChange={(e) => setCheckCmd(e.target.value)}
              onKeyDown={(e) => {
                if (e.key === 'Enter') void handleCheckCommand();
              }}
            />
            <button type="button" className="btn-secondary btn-sm" onClick={() => void handleCheckCommand()}>
               Check
            </button>
          </div>
          {checkResult && (
            <div className="muted-mono" style={{ marginTop: 4 }}>
              {checkResult.decision.toUpperCase()} ({checkResult.justification || checkResult.reason || checkResult.matched_rule})
            </div>
          )}
        </div>

        <div className="wb-drawer-item">
          <div className="wb-drawer-item-title">Persistent rules ({policyRules.length})</div>
          <div className="wb-drawer-actions" style={{ marginTop: 6 }}>
            <select
              value={newRuleAction}
              onChange={(e) => setNewRuleAction(e.target.value as 'allow' | 'prompt' | 'forbid')}
            >
              <option value="allow">allow</option>
              <option value="prompt">prompt</option>
              <option value="forbid">forbid</option>
            </select>
            <input
              type="text"
              placeholder="Command prefix"
              value={newRulePrefix}
              onChange={(e) => setNewRulePrefix(e.target.value)}
            />
            <button type="button" className="btn-secondary btn-sm" onClick={() => void handleAddRule()}>
               Add
            </button>
          </div>
          {policyRules.map((r) => (
            <div
              key={r.prefix}
              className="wb-drawer-actions"
              style={{ marginTop: 4, justifyContent: 'space-between' }}
            >
              <span className="muted-mono" title={r.justification || ''}>
                [{r.action}] {r.prefix}{r.justification ? ` — ${r.justification}` : ''}
              </span>
              <button type="button" className="btn-secondary btn-sm" onClick={() => void handleRemoveRule(r.prefix)}>
                 Delete
              </button>
            </div>
          ))}
        </div>
      </div>
    </aside>
  );
}
