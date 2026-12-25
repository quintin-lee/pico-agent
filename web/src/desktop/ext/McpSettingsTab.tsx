import { useCallback, useEffect, useState } from 'react';
import { extSource } from './extSource';
import type { McpServerStatus } from './extTypes';

interface Props {
  projectId?: string;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function McpSettingsTab({ projectId, onToast }: Props) {
  const [servers, setServers] = useState<McpServerStatus[]>([]);
  const [name, setName] = useState('');
  const [transport, setTransport] = useState<'stdio' | 'http'>('stdio');
  const [target, setTarget] = useState('');
  const [argsText, setArgsText] = useState('');
  const [timeoutMs, setTimeoutMs] = useState(15000);
  const [resourcesJson, setResourcesJson] = useState<{ server: string; data: string } | null>(null);

  const load = useCallback(async () => {
    try {
      setServers(await extSource.listMcpServers(projectId));
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to list MCP servers');
    }
  }, [onToast, projectId]);

  useEffect(() => {
    void load();
  }, [load]);

  const handleAdd = async () => {
    if (!name.trim() || !target.trim()) {
      onToast('error', 'Server name and command/URL are required');
      return;
    }
    try {
      const args = argsText.trim() ? argsText.trim().split(/\s+/) : undefined;
      const list = await extSource.addMcpServer({
        name: name.trim(),
        transport,
        command: transport === 'stdio' ? target.trim() : undefined,
        url: transport === 'http' ? target.trim() : undefined,
        args,
        timeoutMs,
      });
      setServers(list);
      setName('');
      setTarget('');
      setArgsText('');
      onToast('success', 'MCP server added');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to add MCP server');
    }
  };

  const handleToggle = async (s: McpServerStatus) => {
    try {
      setServers(await extSource.toggleMcpServer(s.name, !s.enabled));
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Toggle failed');
    }
  };

  const handleRemove = async (srvName: string) => {
    try {
      setServers(await extSource.removeMcpServer(srvName));
      onToast('info', `Removed ${srvName}`);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Remove failed');
    }
  };

  const handleTest = async (srvName: string) => {
    try {
      const res = await extSource.testMcpServer(srvName, projectId);
      if (res.ok) onToast('success', `${srvName} connected (${res.toolCount} tools)`);
      else onToast('error', `${srvName} failed: ${res.error}`);
      await load();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Test failed');
    }
  };

  const handleResources = async (srvName: string) => {
    try {
      const res = await extSource.listMcpResources(srvName, projectId);
      setResourcesJson({ server: srvName, data: JSON.stringify(res, null, 2) });
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to load resources');
    }
  };

  return (
    <div className="ds-ext-stack">
      <section className="ds-ext-card">
        <div className="ds-card-head">
          <h3>Configured MCP Servers ({servers.length})</h3>
          <button
            type="button"
            className="ds-btn"
            onClick={() =>
              void extSource
                .reloadMcp()
                .then(() => {
                  onToast('info', 'MCP cache invalidated');
                  return load();
                })
                .catch((err) => onToast('error', err instanceof Error ? err.message : 'Reload failed'))
            }
          >
            Reload Cache
          </button>
        </div>
        {servers.length === 0 ? (
          <p className="ds-muted">No MCP servers configured.</p>
        ) : (
          <div className="ds-list-stack">
            {servers.map((s) => (
              <div key={s.name} className="ds-list-row">
                <div className="ds-list-row-main">
                  <div className="ds-badge-row">
                    <strong>{s.name}</strong>
                    <span className="ds-badge">{s.transport}</span>
                    <span className={`ds-badge ${s.startupState === 'ready' ? 'is-ok' : ''}`}>
                      {s.startupState}
                    </span>
                    {s.authStatus && s.authStatus !== 'unsupported' && (
                      <span className="ds-badge">{s.authStatus}</span>
                    )}
                  </div>
                  <div className="ds-muted ds-mono ds-small ds-ellipsis">{s.target}</div>
                  {s.lastError && <div className="ds-error-text ds-small">{s.lastError}</div>}
                </div>
                <div className="ds-card-actions">
                  <button type="button" className="ds-btn" onClick={() => void handleTest(s.name)}>
                    Test
                  </button>
                  <button type="button" className="ds-btn" onClick={() => void handleResources(s.name)}>
                    Resources
                  </button>
                  <button
                    type="button"
                    className={`ds-btn ${s.enabled ? 'ds-btn-primary' : ''}`}
                    onClick={() => void handleToggle(s)}
                  >
                    {s.enabled ? 'On' : 'Off'}
                  </button>
                  <button
                    type="button"
                    className="ds-btn ds-btn-danger"
                    onClick={() => void handleRemove(s.name)}
                  >
                    Remove
                  </button>
                </div>
              </div>
            ))}
          </div>
        )}
      </section>

      {resourcesJson && (
        <section className="ds-ext-card">
          <div className="ds-card-head">
            <h3>Resources: {resourcesJson.server}</h3>
            <button type="button" className="ds-btn" onClick={() => setResourcesJson(null)}>
              Close
            </button>
          </div>
          <pre className="ds-ext-pre ds-mono">{resourcesJson.data}</pre>
        </section>
      )}

      <section className="ds-ext-card">
        <h3>Add MCP Server</h3>
        <div className="ds-ext-form-row">
          <label>
            Name
            <input
              className="ds-ext-input"
              value={name}
              onChange={(e) => setName(e.target.value)}
              placeholder="e.g. filesystem"
            />
          </label>
          <label>
            Transport
            <select
              className="ds-ext-select"
              value={transport}
              onChange={(e) => setTransport(e.target.value as 'stdio' | 'http')}
            >
              <option value="stdio">stdio</option>
              <option value="http">http</option>
            </select>
          </label>
          <label>
            Timeout (ms)
            <input
              type="number"
              className="ds-ext-input"
              value={timeoutMs}
              onChange={(e) => setTimeoutMs(Number(e.target.value) || 15000)}
            />
          </label>
        </div>
        <div className="ds-ext-form-row">
          <label>
            {transport === 'stdio' ? 'Command' : 'URL'}
            <input
              className="ds-ext-input"
              value={target}
              onChange={(e) => setTarget(e.target.value)}
              placeholder={transport === 'stdio' ? 'npx' : 'http://127.0.0.1:8080/mcp'}
            />
          </label>
          {transport === 'stdio' && (
            <label>
              Arguments (space-separated)
              <input
                className="ds-ext-input"
                value={argsText}
                onChange={(e) => setArgsText(e.target.value)}
                placeholder="-y @modelcontextprotocol/server-filesystem ."
              />
            </label>
          )}
        </div>
        <div>
          <button type="button" className="ds-btn ds-btn-primary" onClick={() => void handleAdd()}>
            Add Server
          </button>
        </div>
      </section>
    </div>
  );
}
