import { useEffect, useRef, useState } from 'react';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { repoSource } from './repoSource';
import type { EditorInfo } from './repoTypes';

interface Props {
  targetPath: string;
  compact?: boolean;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function EditorMenuButton({ targetPath, compact, onToast }: Props) {
  const { state, dispatch } = useDesktopStore();
  const [open, setOpen] = useState(false);
  const [editors, setEditors] = useState<EditorInfo[]>([]);
  const wrapRef = useRef<HTMLDivElement | null>(null);

  useEffect(() => {
    let alive = true;
    void repoSource.listEditors()
      .then((list) => { if (alive) setEditors(list); })
      .catch(() => undefined);
    return () => { alive = false; };
  }, []);

  useEffect(() => {
    if (!open) return;
    const onDoc = (e: MouseEvent) => {
      if (wrapRef.current && !wrapRef.current.contains(e.target as Node)) {
        setOpen(false);
      }
    };
    document.addEventListener('mousedown', onDoc);
    return () => document.removeEventListener('mousedown', onDoc);
  }, [open]);

  const available = editors.filter((e) => e.available);
  const preferred =
    available.find((e) => e.id === state.prefs.preferredEditor) ??
    available[0];

  const handleOpen = async (editorId?: string) => {
    setOpen(false);
    try {
      const used = await repoSource.openInEditor(targetPath, editorId);
      dispatch({ type: 'ui/prefs', patch: { preferredEditor: used } });
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to open editor');
    }
  };

  return (
    <div className="ds-editor-split" ref={wrapRef}>
      <button
        type="button"
        className="ds-icon-btn"
        disabled={available.length === 0 && editors.length > 0}
        onClick={() => void handleOpen(preferred?.id)}
        title={preferred ? `Open in ${preferred.label}` : 'Open in editor'}
      >
        {compact ? 'Open' : preferred ? `Open in ${preferred.label}` : 'Open'}
      </button>
      <button
        type="button"
        className="ds-icon-btn ds-editor-caret"
        onClick={() => setOpen((v) => !v)}
        aria-label="Choose editor"
      >
        &#9662;
      </button>
      {open && (
        <div className="ds-editor-menu">
          {editors.length === 0 && <div className="ds-editor-empty">Detecting editors...</div>}
          {editors.map((ed) => (
            <button
              key={ed.id}
              type="button"
              className="ds-editor-item"
              disabled={!ed.available}
              onClick={() => void handleOpen(ed.id)}
            >
              <span>{ed.label}</span>
              <span className="ds-muted">{ed.available ? (ed.id === preferred?.id ? 'default' : '') : 'not found'}</span>
            </button>
          ))}
        </div>
      )}
    </div>
  );
}
