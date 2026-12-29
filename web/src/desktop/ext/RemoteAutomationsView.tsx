import { useCallback, useEffect, useRef, useState } from 'react';
import { getApiBaseUrl } from '../../api/client';
import {
  createCloudAutomation, deleteCloudAutomation, listCloudAutomations,
  runCloudAutomationNow, updateCloudAutomation, type CloudAutomation,
} from '../../api/cloudAutomations';
import { cloudAutomationEvents } from '../../api/client';
import { REMOTE_CONNECTION_ID } from '../model/normalize';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { clearLegacyStore, loadLegacyStore } from './remoteAutomation';
import {
  cloudFormFrom, cloudNextRunLabel, cloudScheduleLabel, CloudRunHistory,
  EMPTY_CLOUD_FORM, validateCloudForm, type CloudFormState,
} from './cloudAutomationForm';

interface Props {
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

/**
 * Cloud automations are now owned by the serve backend (see
 * src/application/automation/cloud_automation_scheduler.c): the server ticks
 * and runs them even when no browser is open. This view is a thin CRUD surface
 * over /api/ai/automations; the legacy browser ticker is gone.
 */
export function RemoteAutomationsView({ onToast }: Props) {
  const { state } = useDesktopStore();
  const remoteStatus = state.connections[REMOTE_CONNECTION_ID]?.status;
  const signedIn = remoteStatus === 'ready' || remoteStatus === 'connecting';

  const [defs, setDefs] = useState<CloudAutomation[]>([]);
  const [historyFor, setHistoryFor] = useState<string>('');
  const [form, setForm] = useState<CloudFormState>(EMPTY_CLOUD_FORM);
  const [busy, setBusy] = useState(false);
  /* Legacy localStorage definitions from the removed browser ticker; offered
   * for one-time re-creation on the server, then the stale key is dropped. */
  const [legacyDefs, setLegacyDefs] = useState(() => loadLegacyStore(getApiBaseUrl()).defs);
  const patch = useCallback(
    (p: Partial<CloudFormState>) => setForm((f) => ({ ...f, ...p })),
    [],
  );

  const reload = useCallback(async () => {
    if (!signedIn) return;
    try {
      setDefs(await listCloudAutomations());
    } catch (e) {
      onToast('error', e instanceof Error ? e.message : 'Failed to load cloud automations');
    }
  }, [signedIn, onToast]);

  useEffect(() => { void reload(); }, [reload]);

  /* Live run-event stream: refresh the list when the server reports a run
   * lifecycle event so last_run_at / run history stay current without a
   * manual refresh. Best-effort; a dropped stream just falls back to manual
   * refresh. */
  const streamAbortRef = useRef<AbortController | null>(null);
  useEffect(() => {
    if (!signedIn) return;
    const ctrl = new AbortController();
    streamAbortRef.current = ctrl;
    let cancelled = false;
    void (async () => {
      try {
        for await (const ev of cloudAutomationEvents(ctrl.signal)) {
          if (cancelled) break;
          if (ev.event === 'run/finished' || ev.event === 'run/failed') {
            void reload();
          }
        }
      } catch {
        // Stream closed or auth expired; manual refresh remains available.
      }
    })();
    return () => {
      cancelled = true;
      ctrl.abort();
    };
  }, [signedIn, reload]);

  const handleSave = async () => {
    const err = validateCloudForm(form);
    if (err) {
      onToast('error', err);
      return;
    }
    setBusy(true);
    try {
      const input = {
        name: form.name.trim(),
        prompt: form.prompt.trim(),
        schedule: {
          kind: form.kind,
          expr: form.expr.trim(),
          ...(form.kind === 'cron' && form.tz.trim() ? { tz: form.tz.trim() } : {}),
        },
        model: form.model.trim() || undefined,
        enabled: form.enabled,
      };
      if (form.id) {
        await updateCloudAutomation(form.id, input);
        onToast('success', `Updated ${input.name}`);
      } else {
        await createCloudAutomation(input);
        onToast('success', `Created ${input.name}`);
      }
      setForm(EMPTY_CLOUD_FORM);
      await reload();
    } catch (e) {
      onToast('error', e instanceof Error ? e.message : 'Save failed');
    } finally {
      setBusy(false);
    }
  };

  const handleToggle = async (a: CloudAutomation) => {
    try {
      await updateCloudAutomation(a.id, {
        name: a.name, prompt: a.prompt,
        schedule: {
          kind: a.schedule_kind, expr: a.schedule_expr,
          ...(a.tz && a.tz !== 'system' ? { tz: a.tz } : {}),
        },
        enabled: !a.enabled,
      });
      await reload();
    } catch (e) {
      onToast('error', e instanceof Error ? e.message : 'Toggle failed');
    }
  };

  const handleRemove = async (id: string) => {
    try {
      await deleteCloudAutomation(id);
      if (form.id === id) setForm(EMPTY_CLOUD_FORM);
      if (historyFor === id) setHistoryFor('');
      await reload();
    } catch (e) {
      onToast('error', e instanceof Error ? e.message : 'Delete failed');
    }
  };

  const handleRunNow = async (id: string) => {
    try {
      await runCloudAutomationNow(id);
      onToast('info', 'Run queued on the server');
    } catch (e) {
      onToast('error', e instanceof Error ? e.message : 'Run failed');
    }
  };

  const handleMigrateLegacy = async (legacyId: string) => {
    const legacy = legacyDefs.find((d) => d.id === legacyId);
    if (!legacy) return;
    try {
      await createCloudAutomation({
        name: legacy.name,
        prompt: legacy.prompt,
        schedule: { kind: legacy.kind, expr: legacy.expr },
        model: legacy.model || undefined,
        enabled: legacy.enabled,
      });
      const next = legacyDefs.filter((d) => d.id !== legacyId);
      setLegacyDefs(next);
      if (next.length === 0) clearLegacyStore(getApiBaseUrl());
      onToast('success', `Migrated ${legacy.name} to the server`);
      await reload();
    } catch (e) {
      onToast('error', e instanceof Error ? e.message : 'Migration failed');
    }
  };

  const handleDismissLegacy = () => {
    setLegacyDefs([]);
    clearLegacyStore(getApiBaseUrl());
  };

  return (
    <main className="ds-main ds-ext-page">
      <header className="ds-ext-head">
        <div>
          <h2>Cloud automations</h2>
          <p className="ds-muted">
            Scheduled and executed by the server — each run creates a chat session
            synced to every client, even while no browser is open.
            {!signedIn && <span className="ds-badge">sign in to manage</span>}
          </p>
        </div>
        <div className="ds-ext-head-actions">
          <button type="button" className="ds-btn" disabled={!signedIn} onClick={() => void reload()}>
            Refresh
          </button>
        </div>
      </header>

      {!signedIn && (
        <p className="ds-muted ds-small">
          Connect a remote server under Connections; the server runs definitions
          independently of this page.
        </p>
      )}

      <div className="ds-list-stack">
        {legacyDefs.length > 0 && signedIn && (
          <div className="ds-mem-item">
            <div className="ds-badge-row">
              <strong>Legacy browser automations</strong>
              <span className="ds-badge">local only</span>
            </div>
            <div className="ds-mem-content ds-small">
              These definitions were scheduled by this browser before the server-side
              scheduler existed. Recreate them on the server to keep running even when
              no tab is open.
            </div>
            {legacyDefs.map((d) => (
              <div key={d.id} className="ds-card-actions">
                <span className="ds-small">{d.name}</span>
                <button type="button" className="ds-mini-btn" disabled={busy}
                  onClick={() => void handleMigrateLegacy(d.id)}>
                  Migrate to server
                </button>
              </div>
            ))}
            <div className="ds-card-actions">
              <button type="button" className="ds-mini-btn" onClick={handleDismissLegacy}>
                Dismiss
              </button>
            </div>
          </div>
        )}
        {defs.length === 0 && <p className="ds-muted ds-small">No cloud automations yet.</p>}
        {defs.map((a) => (
          <div key={a.id} className="ds-mem-item">
            <div className="ds-badge-row">
              <strong>{a.name}</strong>
              <span className="ds-badge">{cloudScheduleLabel(a)}</span>
              <span className={`ds-badge ${a.enabled ? '' : 'ds-error-text'}`}>
                {cloudNextRunLabel(a)}
              </span>
              {!a.enabled && <span className="ds-badge">disabled</span>}
              {a.last_run_at > 0 && (
                <span className="ds-muted ds-small">
                  last run {new Date(a.last_run_at).toLocaleString()}
                </span>
              )}
            </div>
            <div className="ds-mem-content">{a.prompt}</div>
            <div className="ds-card-actions">
              <button type="button" className="ds-mini-btn" onClick={() => setForm(cloudFormFrom(a))}>Edit</button>
              <button type="button" className="ds-mini-btn" disabled={!signedIn} onClick={() => void handleRunNow(a.id)}>
                Run now
              </button>
              <button type="button" className="ds-mini-btn" onClick={() => setHistoryFor(a.id)}>History</button>
              <button type="button" className="ds-mini-btn" onClick={() => void handleToggle(a)}>
                {a.enabled ? 'Disable' : 'Enable'}
              </button>
              <button type="button" className="ds-mini-btn" onClick={() => void handleRemove(a.id)}>Delete</button>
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
            <option value="cron">cron (5 fields, server tz)</option>
          </select>
        </div>
        <div className="ds-ext-form-row">
          <input className="ds-ext-input" placeholder="schedule expr" value={form.expr} onChange={(e) => patch({ expr: e.target.value })} />
          {form.kind === 'cron' && (
            <input className="ds-ext-input" placeholder="timezone (e.g. Asia/Shanghai, blank = server)" value={form.tz} onChange={(e) => patch({ tz: e.target.value })} />
          )}
          <input className="ds-ext-input" placeholder="model (optional)" value={form.model} onChange={(e) => patch({ model: e.target.value })} />
        </div>
        <textarea className="ds-ext-textarea ds-mem-textarea" rows={3} placeholder="prompt executed on the server each run"
          value={form.prompt} onChange={(e) => patch({ prompt: e.target.value })} />
        <div className="ds-mem-form-bar">
          <label className="ds-checkbox-row ds-small">
            <input type="checkbox" checked={form.enabled} onChange={(e) => patch({ enabled: e.target.checked })} />
            enabled
          </label>
          <button type="button" className="ds-btn ds-btn-primary" disabled={busy} onClick={() => void handleSave()}>
            {form.id ? 'Update' : 'Create'}
          </button>
        </div>
      </section>

      {historyFor && (
        <CloudRunHistory
          key={historyFor}
          automationId={historyFor}
          onError={(msg) => onToast('error', msg)}
        />
      )}
    </main>
  );
}