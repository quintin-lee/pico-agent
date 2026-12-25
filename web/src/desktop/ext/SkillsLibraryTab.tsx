import { useCallback, useEffect, useMemo, useState } from 'react';
import { extSource, formatSkillInsertion } from './extSource';
import type { SkillMeta } from './extTypes';

interface Props {
  projectId?: string;
  onUseInThread: (text: string) => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

interface DraftState {
  isNew: boolean;
  name: string;
  scope: 'user' | 'workspace';
  description: string;
  displayName: string;
  shortDescription: string;
  defaultPrompt: string;
  allowImplicitInvocation: boolean;
  content: string;
  editable: boolean;
  path: string;
}

const EMPTY_DRAFT: DraftState = {
  isNew: true,
  name: '',
  scope: 'user',
  description: '',
  displayName: '',
  shortDescription: '',
  defaultPrompt: '',
  allowImplicitInvocation: true,
  content: '# New Skill\n\nDescribe the steps the agent should follow.\n',
  editable: true,
  path: '',
};

export function SkillsLibraryTab({ projectId, onUseInThread, onToast }: Props) {
  const [skills, setSkills] = useState<SkillMeta[]>([]);
  const [loading, setLoading] = useState(false);
  const [query, setQuery] = useState('');
  const [scopeFilter, setScopeFilter] = useState<'all' | 'workspace' | 'user'>('all');
  const [draft, setDraft] = useState<DraftState>(EMPTY_DRAFT);
  const [saving, setSaving] = useState(false);

  const loadSkills = useCallback(async () => {
    setLoading(true);
    try {
      const list = await extSource.listSkills(projectId ? { projectId } : undefined);
      setSkills(list);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to load skills');
    } finally {
      setLoading(false);
    }
  }, [onToast, projectId]);

  useEffect(() => {
    void loadSkills();
  }, [loadSkills]);

  const filtered = useMemo(() => {
    const q = query.trim().toLowerCase();
    return skills.filter((s) => {
      if (scopeFilter !== 'all' && s.source !== scopeFilter) return false;
      if (!q) return true;
      return (
        s.name.toLowerCase().includes(q) ||
        s.description.toLowerCase().includes(q) ||
        s.displayName.toLowerCase().includes(q)
      );
    });
  }, [query, scopeFilter, skills]);

  const handleSelect = async (s: SkillMeta) => {
    try {
      const res = await extSource.readSkill({ name: s.name, projectId });
      setDraft({
        isNew: false,
        name: res.skill.name,
        scope: res.skill.source === 'workspace' ? 'workspace' : 'user',
        description: res.skill.description,
        displayName: res.skill.displayName,
        shortDescription: res.skill.shortDescription,
        defaultPrompt: res.skill.defaultPrompt,
        allowImplicitInvocation: res.skill.allowImplicitInvocation,
        content: res.content,
        editable: res.skill.editable,
        path: res.skill.path,
      });
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to read skill');
    }
  };

  const handleSave = async () => {
    if (!draft.name.trim() || !draft.content.trim()) {
      onToast('error', 'Skill name and content are required');
      return;
    }
    setSaving(true);
    try {
      const res = await extSource.saveSkill({
        name: draft.name.trim(),
        scope: draft.scope,
        projectId: draft.scope === 'workspace' ? projectId : undefined,
        description: draft.description.trim() || undefined,
        displayName: draft.displayName.trim() || undefined,
        shortDescription: draft.shortDescription.trim() || undefined,
        defaultPrompt: draft.defaultPrompt.trim() || undefined,
        allowImplicitInvocation: draft.allowImplicitInvocation,
        content: draft.content,
      });
      onToast('success', `Saved skill ${res.skill.name}`);
      setDraft((d) => ({ ...d, isNew: false, path: res.skill.path, editable: res.skill.editable }));
      await loadSkills();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Save failed');
    } finally {
      setSaving(false);
    }
  };

  const handleDelete = async () => {
    if (draft.isNew || !draft.name) return;
    try {
      await extSource.deleteSkill({
        name: draft.name,
        scope: draft.scope,
        projectId: draft.scope === 'workspace' ? projectId : undefined,
      });
      onToast('info', `Deleted skill ${draft.name}`);
      setDraft({ ...EMPTY_DRAFT, scope: projectId ? 'workspace' : 'user' });
      await loadSkills();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Delete failed');
    }
  };

  return (
    <div className="ds-skills-grid">
      <div className="ds-skills-list-col">
        <div className="ds-ext-toolbar">
          <input
            className="ds-ext-input"
            value={query}
            onChange={(e) => setQuery(e.target.value)}
            placeholder="Filter skills..."
          />
          <button
            type="button"
            className="ds-btn ds-btn-primary"
            onClick={() => setDraft({ ...EMPTY_DRAFT, scope: 'user' })}
          >
            + New
          </button>
        </div>
        <div className="ds-pill-row">
          {(['all', 'workspace', 'user'] as const).map((sc) => (
            <button
              key={sc}
              type="button"
              className={`ds-pill-btn ${scopeFilter === sc ? 'is-active' : ''}`}
              onClick={() => setScopeFilter(sc)}
            >
              {sc}
            </button>
          ))}
        </div>
        <div className="ds-skills-scroll">
          {loading && <div className="ds-muted">Loading skills...</div>}
          {!loading && filtered.length === 0 && (
            <div className="ds-muted">No skills found. Create one or install a plugin.</div>
          )}
          {filtered.map((s) => (
            <button
              key={`${s.source}:${s.name}`}
              type="button"
              className={`ds-skill-item ${!draft.isNew && draft.name === s.name ? 'is-active' : ''}`}
              onClick={() => void handleSelect(s)}
            >
              <div className="ds-skill-item-head">
                <strong>{s.displayName || s.name}</strong>
                <span className="ds-badge">{s.source}</span>
              </div>
              <div className="ds-skill-item-sub">{s.shortDescription || s.description || `$${s.name}`}</div>
            </button>
          ))}
        </div>
      </div>

      <div className="ds-skills-editor-col">
        <div className="ds-ext-form-row">
          <label>
            Name
            <input
              className="ds-ext-input"
              value={draft.name}
              disabled={!draft.isNew}
              onChange={(e) => setDraft({ ...draft, name: e.target.value })}
              placeholder="e.g. code-review"
            />
          </label>
          <label>
            Scope
            <select
              className="ds-ext-select"
              value={draft.scope}
              disabled={!draft.isNew}
              onChange={(e) => setDraft({ ...draft, scope: e.target.value as 'user' | 'workspace' })}
            >
              <option value="user">User (~/.pico-agent/skills)</option>
              <option value="workspace" disabled={!projectId}>
                Project (.agents/skills)
              </option>
            </select>
          </label>
        </div>

        <div className="ds-ext-form-row">
          <label>
            Description
            <input
              className="ds-ext-input"
              value={draft.description}
              onChange={(e) => setDraft({ ...draft, description: e.target.value })}
              placeholder="Short summary for frontmatter"
            />
          </label>
          <label>
            Display Name
            <input
              className="ds-ext-input"
              value={draft.displayName}
              onChange={(e) => setDraft({ ...draft, displayName: e.target.value })}
              placeholder="Optional friendly label"
            />
          </label>
        </div>

        <div className="ds-ext-form-row">
          <label>
            Default Prompt
            <input
              className="ds-ext-input"
              value={draft.defaultPrompt}
              onChange={(e) => setDraft({ ...draft, defaultPrompt: e.target.value })}
              placeholder="Optional prompt inserted with $skill"
            />
          </label>
          <label className="ds-checkbox-row">
            <input
              type="checkbox"
              checked={draft.allowImplicitInvocation}
              onChange={(e) => setDraft({ ...draft, allowImplicitInvocation: e.target.checked })}
            />
            Allow implicit invocation
          </label>
        </div>

        <label className="ds-ext-grow">
          SKILL.md Content
          <textarea
            className="ds-ext-textarea ds-mono"
            value={draft.content}
            readOnly={!draft.editable}
            onChange={(e) => setDraft({ ...draft, content: e.target.value })}
          />
        </label>

        <div className="ds-ext-actions-bar">
          {draft.path && <span className="ds-muted ds-mono ds-ellipsis">{draft.path}</span>}
          <div className="ds-ext-head-actions">
            {!draft.isNew && draft.name && (
              <button
                type="button"
                className="ds-btn"
                onClick={() => onUseInThread(formatSkillInsertion(draft))}
              >
                Use in thread
              </button>
            )}
            {!draft.isNew && draft.editable && (
              <button type="button" className="ds-btn ds-btn-danger" onClick={() => void handleDelete()}>
                Delete
              </button>
            )}
            <button
              type="button"
              className="ds-btn ds-btn-primary"
              disabled={saving || !draft.editable}
              onClick={() => void handleSave()}
            >
              {saving ? 'Saving...' : 'Save Skill'}
            </button>
          </div>
        </div>
      </div>
    </div>
  );
}
