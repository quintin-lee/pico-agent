import { useCallback, useState } from 'react';
import { REMOTE_CONNECTION_ID } from '../model/normalize';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import {
  cronExprValid, genRemoteAutomationId, MIN_INTERVAL_MS,
  type RemoteAutomationDef,
} from './remoteAutomation';

interface Props {
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

interface FormState {
  id: string;
  name: string;
  prompt: string;
  kind: 'interval' | 'cron';
  expr: string;
  model: string;
  enabled: boolean;
}

const EMPTY_FORM: FormState = {
  id: '', name: '', prompt: '', kind: 'interval', expr: '3600000', model: '', enabled: true,
};

function formFrom(a: RemoteAutomationDef): FormState {
  return {
    id: a.id, name: a.name, prompt: a.prompt, kind: a.kind, expr: a.expr,
    model: a.model ?? '', enabled: a.enabled,
  };
}

function scheduleLabel(a: RemoteAutomationDef): string {
  if (a.kind === 'interval') return `every ${Math.round(Number(a.expr) / 60_000)}m`;
  return `cron ${a.expr} (UTC)`;
}

export function RemoteAutomationsView({ onToast }: Props) {
  const { state, remoteAutomations } = useDesktopStore();
  const { store, commit, runNow } = remoteAutomations;
  const remoteStatus = state.connections[REMOTE_CONNECTION_ID]?.status;
  const signedIn = remoteStatus === 'ready' || remoteStatus === 'connecting';

  const [form, setForm] = useState<FormState>(EMPTY_FORM);
  const patch = useCallback((p: Partial<FormState>) => setForm((f) => ({ ...f, ...p })), []);

  const handleSave = () => {
    if (!form.name.trim() || !form.prompt.trim()) {
      onToast('error', 'Name and prompt are required');
      return;
    }
    if (form.kind === 'interval') {
      const ms = Number(form.expr);
      if (!Number.isFinite(ms) || ms < MIN_INTERVAL_MS) {
        onToast('error', `Interval must be at least ${MIN_INTERVAL_MS / 60_000} minute(s) in ms`);
        return;
      }
    } else if (!cronExprValid(form.expr)) {
      onToast('error', 'Cron needs 5 fields, e.g. "0 9 * * 1-5"');
      return;
    }
    const defs = store.defs.slice();
    const existing = defs.findIndex((d) => d.id === form.id);
    const def: RemoteAutomationDef = {
      ...(existing >= 0
        ? defs[existing]
        : { id: genRemoteAutomationId(), createdAt: Date.now(), lastRunAt: 0 }),
      name: form.name.trim(),
      prompt: form.prompt.trim(),
      kind: form.kind,
      expr: form.expr.trim(),
      model: form.model.trim() || undefined,
      enabled: form.enabled,
    };
    if (existing >= 0) defs[existing] = def;
    else defs.push(def);
    commit({ defs, runs: store.runs });
    setForm(EMPTY_FORM);
    onToast('success', `Saved ${def.name}`);
  };

  const handleToggle = (a: RemoteAutomationDef) => {
    commit({
      defs: store.defs.map((d) => (d.id === a.id ? { ...d, enabled: !d.enabled } : d)),
      runs: store.runs,
    });
  };

  const handleRemove = (id: string) => {
    commit({ defs: store.defs.filter((d) => d.id !== id), runs: store.runs });
    if (form.id === id) setForm(EMPTY_FORM);
  };

  return (
    <main className="ds-main ds-ext-page">
      <header className="ds-ext-head">
        <div>
          <h2>Cloud automations</h2>
          <p className="ds-muted">
            Server-side runs over the remote serve connection — each run creates a
            remote chat session synced to every client.
            {!signedIn && <span className="ds-badge">sign in to activate</span>}
          </p>
        </div>
      </header>

      {!signedIn && (
        <p className="ds-muted ds-small">
          Connect a remote server under Connections; runs only fire while signed in.
        </p>
      )}

      <div className="ds-list-stack">
        {store.defs.length === 0 && <p className="ds-muted ds-small">No cloud automations yet.</p>}
        {store.defs.map((a) => (
          <div key={a.id} className="ds-mem-item">
            <div className="ds-badge-row">
              <strong>{a.name}</strong>
              <span className="ds-badge">{scheduleLabel(a)}</span>
              {!a.enabled && <span className="ds-badge">disabled</span>}
              {a.lastRunAt > 0 && (
                <span className="ds-muted ds-small">
                  last run {new Date(a.lastRunAt).toLocaleString()}
                </span>
              )}
            </div>
            <div className="ds-mem-content">{a.prompt}</div>
            <div className="ds-card-actions">
              <button type="button" className="ds-mini-btn" onClick={() => setForm(formFrom(a))}>Edit</button>
              <button type="button" className="ds-mini-btn" disabled={!signedIn} onClick={() => runNow(a.id)}>
                Run now
              </button>
              <button type="button" className="ds-mini-btn" onClick={() => handleToggle(a)}>
                {a.enabled ? 'Disable' : 'Enable'}
              </button>
              <button type="button" className="ds-mini-btn" onClick={() => handleRemove(a.id)}>Delete</button>
            </div>
          </div>
        ))}
      </div>

      <section className="ds-mem-form">
        <h3>{form.id ? 'Edit cloud automation' : 'New cloud automation'}</h3>
        <div className="ds-ext-form-row">
          <input className="ds-ext-input" placeholder="name" value={form.name} onChange={(e) => patch({ name: e.target.value })} />
          <select className="ds-ext-select" value={form.kind} onChange={(e) => patch({ kind: e.target.value as 'interval' | 'cron' })}>
            <option value="interval">interval (ms)</option>
            <option value="cron">cron (5 fields, UTC)</option>
          </select>
        </div>
        <div className="ds-ext-form-row">
          <input className="ds-ext-input" placeholder="schedule expr" value={form.expr} onChange={(e) => patch({ expr: e.target.value })} />
          <input className="ds-ext-input" placeholder="model (optional)" value={form.model} onChange={(e) => patch({ model: e.target.value })} />
        </div>
        <textarea className="ds-ext-textarea ds-mem-textarea" rows={3} placeholder="prompt executed on the server each run"
          value={form.prompt} onChange={(e) => patch({ prompt: e.target.value })} />
        <div className="ds-mem-form-bar">
          <label className="ds-checkbox-row ds-small">
            <input type="checkbox" checked={form.enabled} onChange={(e) => patch({ enabled: e.target.checked })} />
            enabled
          </label>
          <button type="button" className="ds-btn ds-btn-primary" onClick={handleSave}>Save</button>
        </div>
      </section>

      <section className="ds-list-stack">
        <h3>Run history ({store.runs.length})</h3>
        {store.runs.length === 0 && <p className="ds-muted ds-small">No runs yet.</p>}
        {store.runs.slice(0, 20).map((r, i) => (
          <div key={`${r.automationId}-${r.startedAt}-${i}`} className="ds-mem-item">
            <div className="ds-badge-row">
              <span className={`ds-badge ${r.status === 'failed' ? 'ds-error-text' : ''}`}>{r.status}</span>
              <strong>{r.automationName}</strong>
              <span className="ds-muted ds-small">{new Date(r.startedAt).toLocaleString()}</span>
              {r.sessionId > 0 && <span className="ds-badge">session #{r.sessionId}</span>}
            </div>
            {r.error && <div className="ds-error-text ds-small">{r.error}</div>}
          </div>
        ))}
      </section>
    </main>
  );
}