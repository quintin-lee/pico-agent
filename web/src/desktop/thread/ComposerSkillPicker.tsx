import { useEffect, useRef, useState } from 'react';
import { extSource, formatSkillInsertion } from '../ext/extSource';
import type { SkillMeta } from '../ext/extTypes';

/**
 * Skills popover for the composer: lazily lists skills for the project and
 * inserts the selected `$skill` token into the draft text.
 */
export function ComposerSkillPicker({
  projectId,
  isLocal,
  disabled,
  onInsert,
}: {
  projectId?: string;
  isLocal?: boolean;
  disabled?: boolean;
  onInsert: (text: string) => void;
}) {
  const [open, setOpen] = useState(false);
  const [skills, setSkills] = useState<SkillMeta[]>([]);
  const wrapRef = useRef<HTMLDivElement | null>(null);

  const toggle = () => {
    const next = !open;
    setOpen(next);
    if (next && isLocal) {
      void extSource
        .listSkills(projectId ? { projectId } : undefined)
        .then(setSkills)
        .catch(() => setSkills([]));
    }
  };

  /* Close on outside click so the popover does not trap focus. */
  useEffect(() => {
    if (!open) return;
    const onDown = (e: MouseEvent) => {
      if (wrapRef.current && !wrapRef.current.contains(e.target as Node)) {
        setOpen(false);
      }
    };
    document.addEventListener('mousedown', onDown);
    return () => document.removeEventListener('mousedown', onDown);
  }, [open]);

  if (!isLocal) return null;

  return (
    <div className="ds-skill-picker-wrap" ref={wrapRef}>
      <button
        type="button"
        className="ds-btn"
        disabled={disabled}
        title="Insert a skill ($skill-name)"
        onClick={toggle}
      >
        $ Skills
      </button>
      {open && (
        <div className="ds-skill-popover">
          {skills.length === 0 ? (
            <div className="ds-muted ds-small">No skills found</div>
          ) : (
            skills.map((sk) => (
              <button
                key={`${sk.source}:${sk.name}`}
                type="button"
                className="ds-skill-pop-item"
                onClick={() => {
                  onInsert(formatSkillInsertion(sk));
                  setOpen(false);
                }}
              >
                <strong>${sk.name}</strong>
                <span className="ds-muted ds-small ds-ellipsis">{sk.description}</span>
              </button>
            ))
          )}
        </div>
      )}
    </div>
  );
}