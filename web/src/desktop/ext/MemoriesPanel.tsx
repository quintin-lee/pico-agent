import { useCallback, useEffect, useMemo, useState } from 'react';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { extSource } from './extSource';
import type { MemoryEntry } from './extTypes';

interface Props {
  projectId: string;
  threadId: string;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function MemoriesPanel({ projectId, threadId, onToast }: Props) {
  const { insertIntoComposer } = useDesktopStore();
  const [memories, setMemories] = useState<MemoryEntry[]>([]);
  const [filterScope, setFilterScope] = useState<'all' | 'workspace' | 'global'>('all');
  const [search, setSearch] = useState('');
  const [newScope, setNewScope] = useState<'workspace' | 'global'>('workspace');
  const [category, setCategory] = useState('general');
  const [content, setContent] = useState('');
  const [pinned, setPinned] = useState(false);

  const load = useCallback(async () => {
    try {
      setMemories(await extSource.listMemories({ projectId, threadId, includeGlobal: true }));
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to load memories');
    }
  }, [onToast, projectId, threadId]);

  useEffect(() => {
    void load();
  }, [load]);

  const filtered = useMemo(() => {
    const q = search.trim().toLowerCase();
    return memories.filter((m) => {
      if (filterScope !== 'all' && m.scope !== filterScope) return false;
      if (!q) return true;
      return (
        m.content.toLowerCase().includes(q) || m.category.toLowerCase().includes(q)
      );
    });
  }, [filterScope, memories, search]);

  const handleSave = async () => {
    if (!content.trim()) return;
    try {
      await extSource.saveMemory({
        projectId,
        threadId,
        scope: newScope,
        category: category.trim() || 'general',
        content: content.trim(),
        pinned,
      });
      setContent('');
      setPinned(false);
      onToast('success', 'Memory saved');
      await load();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to save memory');
    }
  };

  const handleDelete = async (id: string) => {
    try {
      await extSource.deleteMemory(id);
      await load();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Delete failed');
    }
  };

  const handleClearWorkspace = async () => {
    try {
      const removed = await extSource.clearMemories({ projectId, threadId, includeGlobal: false });
      onToast('info', `Cleared ${removed} workspace memory item(s)`);
      await load();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Clear failed');
    }
  };

  return (
    <div className="ds-mem-panel">
      <div className="ds-ext-toolbar">
        <input
          className="ds-ext-input"
          value={search}
          onChange={(e) => setSearch(e.target.value)}
          placeholder="Filter memories..."
        />
        <button type="button" className="ds-btn ds-btn-danger" onClick={() => void handleClearWorkspace()}>
          Clear WS
        </button>
      </div>

      <div className="ds-pill-row">
        {(['all', 'workspace', 'global'] as const).map((sc) => (
          <button
            key={sc}
            type="button"
            className={`ds-pill-btn ${filterScope === sc ? 'is-active' : ''}`}
            onClick={() => setFilterScope(sc)}
          >
            {sc}
          </button>
        ))}
      </div>

      <div className="ds-mem-form">
        <div className="ds-ext-form-row">
          <select
            className="ds-ext-select"
            value={newScope}
            onChange={(e) => setNewScope(e.target.value as 'workspace' | 'global')}
          >
            <option value="workspace">workspace</option>
            <option value="global">global</option>
          </select>
          <input
            className="ds-ext-input"
            value={category}
            onChange={(e) => setCategory(e.target.value)}
            placeholder="category"
          />
        </div>
        <textarea
          className="ds-ext-textarea ds-mem-textarea"
          rows={2}
          value={content}
          onChange={(e) => setContent(e.target.value)}
          placeholder="Save a command, convention, or decision..."
        />
        <div className="ds-mem-form-bar">
          <label className="ds-checkbox-row ds-small">
            <input type="checkbox" checked={pinned} onChange={(e) => setPinned(e.target.checked)} />
            Pin
          </label>
          <button type="button" className="ds-btn ds-btn-primary" onClick={() => void handleSave()}>
            Save
          </button>
        </div>
      </div>

      <div className="ds-list-stack">
        {filtered.length === 0 && <p className="ds-muted ds-small">No memories yet.</p>}
        {filtered.map((m) => (
          <div key={m.id} className="ds-mem-item">
            <div className="ds-badge-row">
              {m.pinned && <span title="Pinned">★</span>}
              <span className="ds-badge">{m.scope}</span>
              <span className="ds-badge">{m.category}</span>
            </div>
            <div className="ds-mem-content">{m.content}</div>
            <div className="ds-card-actions">
              <button
                type="button"
                className="ds-mini-btn"
                onClick={() => insertIntoComposer(m.content)}
              >
                Insert
              </button>
              <button
                type="button"
                className="ds-mini-btn"
                onClick={() => void handleDelete(m.id)}
              >
                Delete
              </button>
            </div>
          </div>
        ))}
      </div>
    </div>
  );
}
