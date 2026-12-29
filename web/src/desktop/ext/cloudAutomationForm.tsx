import { useCallback, useState } from 'react';
import {
  listCloudAutomationRuns, type CloudAutomation, type CloudAutomationRun,
} from '../../api/cloudAutomations';
import { cronExprValid } from '../../api/cronExpr';

export const MIN_INTERVAL_MS = 60_000;

export interface CloudFormState {
  id: string;
  name: string;
  prompt: string;
  kind: 'interval' | 'cron';
  expr: string;
  /** IANA timezone for cron; empty string = server-local ("system"). */
  tz: string;
  model: string;
  enabled: boolean;
}

export const EMPTY_CLOUD_FORM: CloudFormState = {
  id: '', name: '', prompt: '', kind: 'interval', expr: '3600000', tz: '', model: '', enabled: true,
};

export function cloudFormFrom(a: CloudAutomation): CloudFormState {
  return {
    id: a.id, name: a.name, prompt: a.prompt, kind: a.schedule_kind, expr: a.schedule_expr,
    tz: a.tz && a.tz !== 'system' ? a.tz : '',
    model: a.model ?? '', enabled: Boolean(a.enabled),
  };
}

export function cloudScheduleLabel(a: CloudAutomation): string {
  if (a.schedule_kind === 'interval') {
    return `every ${Math.round(Number(a.schedule_expr) / 60_000)}m`;
  }
  const tz = a.tz && a.tz !== 'system' ? `, ${a.tz}` : ' (server tz)';
  return `cron ${a.schedule_expr}${tz}`;
}

export function cloudNextRunLabel(a: CloudAutomation): string {
  if (!a.enabled || !a.next_run_at) return 'paused';
  return `next ${new Date(a.next_run_at).toLocaleString()}`;
}

/**
 * Validate the create/edit form against the server's schedule rules; returns
 * an error message or null when the form is submittable.
 */
export function validateCloudForm(form: CloudFormState): string | null {
  if (!form.name.trim() || !form.prompt.trim()) {
    return 'Name and prompt are required';
  }
  if (form.kind === 'interval') {
    const ms = Number(form.expr);
    if (!Number.isFinite(ms) || ms < MIN_INTERVAL_MS) {
      return `Interval must be at least ${MIN_INTERVAL_MS / 60_000} minute(s) in ms`;
    }
  } else if (!cronExprValid(form.expr)) {
    return 'Cron needs 5 fields, e.g. "0 9 * * 1-5"';
  }
  return null;
}

/** Run-history panel for one automation (lazy-loaded on demand). */
export function CloudRunHistory({
  automationId,
  onError,
}: {
  automationId: string;
  onError: (message: string) => void;
}) {
  const [runs, setRuns] = useState<CloudAutomationRun[] | null>(null);
  const load = useCallback(async () => {
    try {
      setRuns(await listCloudAutomationRuns(automationId, 20));
    } catch (e) {
      onError(e instanceof Error ? e.message : 'Failed to load runs');
    }
  }, [automationId, onError]);

  // Fetch once on mount; the parent re-keys this component per automation.
  const [loaded, setLoaded] = useState(false);
  if (!loaded) {
    setLoaded(true);
    void load();
  }

  return (
    <section className="ds-list-stack">
      <h3>Run history</h3>
      {runs === null && <p className="ds-muted ds-small">Loading…</p>}
      {runs !== null && runs.length === 0 && (
        <p className="ds-muted ds-small">No runs recorded yet.</p>
      )}
      {runs?.map((r) => (
        <div key={r.id} className="ds-mem-item">
          <div className="ds-badge-row">
            <span className={`ds-badge ${r.status === 'failed' ? 'ds-error-text' : ''}`}>
              {r.status}
            </span>
            <span className="ds-muted ds-small">{new Date(r.started_at).toLocaleString()}</span>
            {r.session_id ? <span className="ds-badge">session #{r.session_id}</span> : null}
          </div>
          {r.error && <div className="ds-error-text ds-small">{r.error}</div>}
        </div>
      ))}
    </section>
  );
}