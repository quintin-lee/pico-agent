import { useCallback, useEffect, useMemo, useState } from 'react';
import { LOCAL_CONNECTION_ID } from '../model/normalize';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { extSource } from './extSource';
import type {
  AutomationDef, AutomationHeartbeat, ReviewItem, RunRecord, Schedule, ThreadTemplate,
} from './extTypes';

interface Props {
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

interface FormState {
  id: string; name: string; projectPath: string; kind: Schedule['kind']; expr: string; tz: string;
  prompt: string; skills: string; templateId: string;
  wtMode: 'project' | 'dedicated'; wtName: string; autoCleanup: boolean;
  model: string; enabled: boolean;
}

const EMPTY_FORM: FormState = {
  id: '', name: '', projectPath: '', kind: 'interval', expr: '3600000', tz: 'system', prompt: '',
  skills: '', templateId: '', wtMode: 'project', wtName: '', autoCleanup: true,
  model: '', enabled: true,
};

function formFrom(a: AutomationDef): FormState {
  return {
    id: a.id, name: a.name, projectPath: a.projectPath, kind: a.schedule.kind,
    expr: a.schedule.expr, tz: a.schedule.tz || 'system', prompt: a.prompt ?? '', skills: (a.skills ?? []).join(', '),
    templateId: a.threadTemplateId ?? '', wtMode: a.worktree?.mode ?? 'project',
    wtName: a.worktree?.name ?? '', autoCleanup: a.worktree?.autoCleanup !== false,
    model: a.model ?? '', enabled: a.enabled,
  };
}

function scheduleLabel(s: Schedule): string {
  if (s.kind === 'interval') return `every ${Math.round(Number(s.expr) / 60000)}m`;
  if (s.kind === 'once') return `once @ ${s.expr}`;
  return `cron ${s.expr}`;
}

export function AutomationsView({ onToast }: Props) {
  const { state, localSource } = useDesktopStore();
  const caps = state.connections[LOCAL_CONNECTION_ID]?.capabilities;
  const enabled = caps ? caps.automations !== false : true;
  const projects = useMemo(
    () => Object.values(state.projects).filter((p) => p.connectionId === LOCAL_CONNECTION_ID && p.path),
    [state.projects],
  );

  const [items, setItems] = useState<AutomationDef[]>([]);
  const [templates, setTemplates] = useState<ThreadTemplate[]>([]);
  const [runs, setRuns] = useState<RunRecord[]>([]);
  const [reviews, setReviews] = useState<ReviewItem[]>([]);
  const [selectedId, setSelectedId] = useState<string>('');
  const [form, setForm] = useState<FormState>(EMPTY_FORM);
  const [hb, setHb] = useState<AutomationHeartbeat | null>(null);
  const [busy, setBusy] = useState(false);
  const patch = (p: Partial<FormState>) => setForm((f) => ({ ...f, ...p }));
  const errText = (e: unknown, fallback: string) => (e instanceof Error ? e.message : fallback);

  const reload = useCallback(async () => {
    try {
      const [auts, revs, tpls] = await Promise.all([
        extSource.listAutomations(),
        extSource.listReviews({ status: 'pending' }),
        extSource.listThreadTemplates(),
      ]);
      setItems(auts); setReviews(revs); setTemplates(tpls);
      setSelectedId((cur) => cur || auts[0]?.id || '');
    } catch (e) {
      onToast('error', errText(e, 'Failed to load automations'));
    }
  }, [onToast]);

  const reloadRuns = useCallback(async (automationId: string) => {
    if (!automationId) { setRuns([]); return; }
    try { setRuns(await extSource.listAutomationRuns({ automationId, limit: 25 })); } catch { setRuns([]); }
  }, []);

  useEffect(() => { if (enabled) void reload(); }, [enabled, reload]);
  useEffect(() => { void reloadRuns(selectedId); }, [selectedId, reloadRuns]);

  useEffect(() => {
    if (!enabled) return;
    return localSource.subscribeHostEvents((ev) => {
      if (ev.method === 'workspace/automation/heartbeat') {
        const p = (ev.params ?? {}) as unknown as AutomationHeartbeat;
        setHb({ nowMs: Number(p.nowMs ?? 0), dueCount: Number(p.dueCount ?? 0), runningCount: Number(p.runningCount ?? 0) });
      } else if (ev.method === 'workspace/automation/runUpdated') {
        void reload();
        if (selectedId) void reloadRuns(selectedId);
      } else if (ev.method === 'workspace/review/updated') {
        void reload();
      }
    });
  }, [enabled, localSource, reload, reloadRuns, selectedId]);

  if (!enabled) {
    return (
      <main className="ds-main ds-ext-page">
        <header className="ds-ext-head"><div><h2>Automations</h2>
          <p className="ds-muted">Automations require the local thread host connection.</p></div></header>
      </main>
    );
  }

  const saveForm = async (params: Parameters<typeof extSource.saveAutomation>[0]) => {
    try {
      const saved = await extSource.saveAutomation(params);
      onToast('success', `Saved ${saved.name}`);
      setForm(formFrom(saved)); setSelectedId(saved.id);
      await reload();
    } catch (e) { onToast('error', errText(e, 'Save failed')); }
  };

  const buildParams = (f: FormState): Parameters<typeof extSource.saveAutomation>[0] => {
    const skills = f.skills.split(',').map((s) => s.trim()).filter(Boolean);
    // The host accepts exactly one source (threadTemplateId > skills > prompt).
    const templateId = f.templateId.trim();
    const prompt = !templateId && !skills.length ? f.prompt.trim() : '';
    return {
      ...(f.id ? { id: f.id } : {}),
      name: f.name.trim(), projectPath: f.projectPath,
      schedule: { kind: f.kind, expr: f.expr.trim(), tz: f.tz.trim() || 'system' },
      ...(prompt ? { prompt } : {}),
      ...(!templateId && skills.length ? { skills } : {}),
      ...(templateId ? { threadTemplateId: templateId } : {}),
      worktree: {
        mode: f.wtMode,
        ...(f.wtName.trim() ? { name: f.wtName.trim() } : {}),
        autoCleanup: f.autoCleanup,
      },
      ...(f.model.trim() ? { model: f.model.trim() } : {}),
      enabled: f.enabled,
    };
  };

  const handleSave = async () => {
    if (!form.name.trim() || !form.projectPath) {
      onToast('error', 'Name and project are required');
      return;
    }
    if (!form.expr.trim()) {
      onToast('error', 'Schedule expression is required');
      return;
    }
    setBusy(true);
    try { await saveForm(buildParams(form)); } finally { setBusy(false); }
  };

  const handleToggle = async (a: AutomationDef) => {
    /* Toggle only the enabled flag. Params are rebuilt from the stored entry
     * a (never from the in-flight form draft, which may be editing a
     * different automation and would pollute this save). */
    const f = formFrom(a);
    await saveForm({ ...buildParams(f), enabled: !a.enabled });
  };

  const handleRemove = async (id: string) => {
    try {
      await extSource.removeAutomation(id);
      if (selectedId === id) { setSelectedId(''); setForm(EMPTY_FORM); }
      await reload();
    } catch (e) { onToast('error', errText(e, 'Remove failed')); }
  };

  const handleRunNow = async (id: string) => {
    try {
      const res = await extSource.runAutomationNow(id);
      onToast('info', `Run queued (${res.status})`);
      await reloadRuns(id);
    } catch (e) { onToast('error', errText(e, 'Run failed')); }
  };

  const handleResolve = async (id: string, action: 'approve' | 'reject' | 'skip') => {
    try {
      await extSource.resolveReview(id, action);
      onToast('success', `Review ${action}d`);
      await reload();
    } catch (e) { onToast('error', errText(e, 'Resolve failed')); }
  };

  return (
    <main className="ds-main ds-ext-page">
      <header className="ds-ext-head">
        <div>
          <h2>Automations</h2>
          <p className="ds-muted">
            Scheduled background runs, review queue and reusable threads.
            <span className="ds-badge">
              {hb ? `heartbeat ${hb.dueCount} due · ${hb.runningCount} running` : 'heartbeat waiting'}
            </span>
          </p>
        </div>
        <div className="ds-ext-head-actions">
          <button type="button" className="ds-btn" onClick={() => { setSelectedId(''); setForm(EMPTY_FORM); }}>
            New Automation
          </button>
        </div>
      </header>

      <div className="ds-list-stack">
        {items.length === 0 && <p className="ds-muted ds-small">No automations yet.</p>}
        {items.map((a) => (
          <div key={a.id} className="ds-mem-item">
            <div className="ds-badge-row">
              <strong>{a.name}</strong>
              <span className="ds-badge">{scheduleLabel(a.schedule)}</span>
              <span className="ds-badge">{a.worktree?.mode ?? 'project'}</span>
              {!a.enabled && <span className="ds-badge">disabled</span>}
            </div>
            <div className="ds-muted ds-small">{a.projectPath}</div>
            <div className="ds-card-actions">
              <button type="button" className="ds-mini-btn" onClick={() => { setSelectedId(a.id); setForm(formFrom(a)); }}>Edit</button>
              <button type="button" className="ds-mini-btn" onClick={() => void handleRunNow(a.id)}>Run now</button>
              <button type="button" className="ds-mini-btn" onClick={() => void handleToggle(a)}>
                {a.enabled ? 'Disable' : 'Enable'}
              </button>
              <button type="button" className="ds-mini-btn" onClick={() => void handleRemove(a.id)}>Delete</button>
            </div>
          </div>
        ))}
      </div>

      <section className="ds-mem-form">
        <h3>{form.id ? 'Edit automation' : 'New automation'}</h3>
        <div className="ds-ext-form-row">
          <input className="ds-ext-input" placeholder="name" value={form.name} onChange={(e) => patch({ name: e.target.value })} />
          <select className="ds-ext-select" value={form.projectPath} onChange={(e) => patch({ projectPath: e.target.value })}>
            <option value="">Select project…</option>
            {projects.map((p) => <option key={p.id} value={p.path}>{p.name}</option>)}
          </select>
        </div>
        <div className="ds-ext-form-row">
          <select className="ds-ext-select" value={form.kind} onChange={(e) => patch({ kind: e.target.value as Schedule['kind'] })}>
            <option value="interval">interval (ms)</option>
            <option value="cron">cron (5 fields)</option>
            <option value="once">once (ISO/epoch)</option>
          </select>
          <input className="ds-ext-input" placeholder="schedule expr" value={form.expr} onChange={(e) => patch({ expr: e.target.value })} />
        </div>
        <textarea className="ds-ext-textarea ds-mem-textarea" rows={2} placeholder="prompt (or use skills / thread template)"
          value={form.prompt} onChange={(e) => patch({ prompt: e.target.value, ...(e.target.value ? { skills: '', templateId: '' } : {}) })} />
        <div className="ds-ext-form-row">
          <input className="ds-ext-input" placeholder="skills (comma separated)" value={form.skills} onChange={(e) => patch({ skills: e.target.value, ...(e.target.value ? { prompt: '', templateId: '' } : {}) })} />
          <select className="ds-ext-select" value={form.templateId} onChange={(e) => patch({ templateId: e.target.value, ...(e.target.value ? { prompt: '', skills: '' } : {}) })}>
            <option value="">no template</option>
            {templates.map((t) => <option key={t.id} value={t.id}>{t.name}</option>)}
          </select>
        </div>
        <div className="ds-ext-form-row">
          <select className="ds-ext-select" value={form.wtMode} onChange={(e) => patch({ wtMode: e.target.value as 'project' | 'dedicated' })}>
            <option value="project">project</option>
            <option value="dedicated">dedicated worktree</option>
          </select>
          {form.wtMode === 'dedicated' && (
            <input className="ds-ext-input" placeholder="worktree name" value={form.wtName} onChange={(e) => patch({ wtName: e.target.value })} />
          )}
        </div>
        <div className="ds-mem-form-bar">
          <label className="ds-checkbox-row ds-small">
            <input type="checkbox" checked={form.autoCleanup} onChange={(e) => patch({ autoCleanup: e.target.checked })} />
            auto-cleanup worktree
          </label>
          <label className="ds-checkbox-row ds-small">
            <input type="checkbox" checked={form.enabled} onChange={(e) => patch({ enabled: e.target.checked })} />
            enabled
          </label>
          <button type="button" className="ds-btn ds-btn-primary" disabled={busy} onClick={() => void handleSave()}>Save</button>
        </div>
      </section>

      <section className="ds-list-stack">
        <h3>Run history{selectedId ? '' : ' (select an automation)'}</h3>
        {runs.length === 0 && <p className="ds-muted ds-small">No runs yet.</p>}
        {runs.map((r) => (
          <div key={r.id} className="ds-mem-item">
            <div className="ds-badge-row">
              <span className="ds-badge">{r.status}</span>
              <span className="ds-muted ds-small">{new Date(r.startedMs).toLocaleString()}</span>
              {r.worktree?.name && <span className="ds-badge">{r.worktree.removed ? 'wt removed' : r.worktree.name}</span>}
            </div>
            {r.error && <div className="ds-error-text ds-small">{r.error}</div>}
            {r.summary && <div className="ds-mem-content">{r.summary}</div>}
          </div>
        ))}
      </section>

      <section className="ds-list-stack">
        <h3>Review queue ({reviews.length} pending)</h3>
        {reviews.length === 0 && <p className="ds-muted ds-small">Nothing awaiting review.</p>}
        {reviews.map((v) => (
          <div key={v.id} className="ds-mem-item">
            <div className="ds-badge-row">
              <strong>{v.title || 'Review proposal'}</strong>
              <span className="ds-badge">{v.status}</span>
            </div>
            <div className="ds-mem-content">{v.content}</div>
            <div className="ds-card-actions">
              <button type="button" className="ds-mini-btn" onClick={() => void handleResolve(v.id, 'approve')}>Approve</button>
              <button type="button" className="ds-mini-btn" onClick={() => void handleResolve(v.id, 'reject')}>Reject</button>
              <button type="button" className="ds-mini-btn" onClick={() => void handleResolve(v.id, 'skip')}>Skip</button>
            </div>
          </div>
        ))}
      </section>
    </main>
  );
}
