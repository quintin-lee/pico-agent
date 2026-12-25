import { useEffect, useRef, useState } from 'react';
import {
  localAgentRpc,
  steerLocalTurn,
  type PromptMeta,
  type SkillMeta,
} from '../localAgent';
import type { ToastFn } from '../workbenchTypes';

interface WorkbenchComposerProps {
  engineReady: boolean;
  running: boolean;
  onSend: (text: string) => Promise<boolean>;
  onCancel: () => void;
  onToast: ToastFn;
}

export function WorkbenchComposer({
  engineReady,
  running,
  onSend,
  onCancel,
  onToast,
}: WorkbenchComposerProps) {
  const [input, setInput] = useState('');
  const [quickOpen, setQuickOpen] = useState(false);
  const [prompts, setPrompts] = useState<PromptMeta[]>([]);
  const [skills, setSkills] = useState<SkillMeta[]>([]);
  const [atFiles, setAtFiles] = useState<string[]>([]);
  const atReqSeqRef = useRef(0);
  const atTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);

  useEffect(() => {
    return () => {
      if (atTimerRef.current) clearTimeout(atTimerRef.current);
    };
  }, []);

  async function toggleQuickMenu() {
    const next = !quickOpen;
    setQuickOpen(next);
    if (next && engineReady) {
      try {
        const [pr, sk] = await Promise.all([
          localAgentRpc<{ prompts?: PromptMeta[] }>('prompts/list').catch(() => ({ prompts: [] })),
          localAgentRpc<{ skills?: SkillMeta[] }>('skills/list').catch(() => ({ skills: [] })),
        ]);
        setPrompts(pr.prompts || []);
        setSkills(sk.skills || []);
      } catch {
        // Ignore list errors.
      }
    }
  }

  function handleSteer() {
    const text = input.trim();
    if (!text) return;
    void steerLocalTurn(text)
      .then(() => {
        setInput('');
        onToast('info', 'In-turn steering sent');
      })
      .catch((err) => onToast('error', err instanceof Error ? err.message : String(err)));
  }

  function handleSubmit() {
    const text = input.trim();
    if (!text || !engineReady || running) return;
    setQuickOpen(false);
    setAtFiles([]);
    void onSend(text).then((sent) => {
      if (sent) setInput('');
    });
  }

  return (
    <div className="wb-composer-wrap">
      {quickOpen && (
        <div className="wb-quick-menu">
          <div className="wb-quick-section">Prompts</div>
          {prompts.length === 0 && (
            <div className="muted" style={{ padding: '4px 6px' }}>No custom templates</div>
          )}
          {prompts.map((pr) => (
            <button
              key={`p-${pr.name}`}
              type="button"
              className="wb-quick-item"
              onClick={() => {
                setInput((prev) => `${prev ? prev + ' ' : ''}/prompts:${pr.name} `);
                setQuickOpen(false);
              }}
            >
              <strong>/prompts:{pr.name}</strong>
              {pr.description && <span className="muted">{pr.description}</span>}
            </button>
          ))}
          <div className="wb-quick-section">Skills</div>
          {skills.length === 0 && (
            <div className="muted" style={{ padding: '4px 6px' }}>No local SKILL.md</div>
          )}
          {skills.map((sk) => (
            <button
              key={`s-${sk.name}`}
              type="button"
              className="wb-quick-item"
              onClick={() => {
                setInput((prev) => `${prev ? prev + ' ' : ''}$${sk.name} `);
                setQuickOpen(false);
              }}
            >
              <strong>${sk.name}</strong>
              {sk.description && <span className="muted">{sk.description}</span>}
            </button>
          ))}
        </div>
      )}
      {atFiles.length > 0 && (
        <div className="wb-quick-menu">
          <div className="wb-quick-section">@file suggestions</div>
          {atFiles.map((f) => (
            <button
              key={f}
              type="button"
              className="wb-quick-item"
              onClick={() => {
                setInput((prev) => prev.replace(/@[^\s]*$/, `@${f} `));
                setAtFiles([]);
              }}
            >
              <strong>@{f}</strong>
            </button>
          ))}
        </div>
      )}
      <div className="wb-composer">
        <button
          type="button"
          className="btn-secondary btn-sm"
          disabled={!engineReady}
          title="Insert a Prompt template or Skill"
          onClick={() => void toggleQuickMenu()}
        >
          / Templates
        </button>
        <textarea
          rows={2}
          placeholder={
            running
              ? 'Running: enter a steering instruction and click "Steer" to inject it at the next tool boundary…'
              : 'Enter a coding task (supports /prompts:<name>, $skill, @file)…'
          }
          value={input}
          disabled={!engineReady}
          onChange={(e) => {
            const val = e.target.value;
            setInput(val);
            if (atTimerRef.current) {
              clearTimeout(atTimerRef.current);
              atTimerRef.current = null;
            }
            const m = val.match(/(?:^|\s)@([^\s]{1,64})$/);
            if (m && engineReady) {
              const query = m[1];
              const seq = ++atReqSeqRef.current;
              atTimerRef.current = setTimeout(() => {
                void localAgentRpc<{ files?: string[] }>('workspace/files', { query, limit: 8 })
                  .then((r) => {
                    if (atReqSeqRef.current === seq) {
                      setAtFiles(Array.isArray(r.files) ? r.files : []);
                    }
                  })
                  .catch(() => {
                    if (atReqSeqRef.current === seq) setAtFiles([]);
                  });
              }, 150);
            } else {
              atReqSeqRef.current++;
              setAtFiles([]);
            }
          }}
          onKeyDown={(e) => {
            if (e.nativeEvent.isComposing || e.keyCode === 229) return;
            if (e.key === 'Enter' && (e.ctrlKey || e.metaKey || !e.shiftKey)) {
              e.preventDefault();
              if (running) {
                handleSteer();
              } else {
                handleSubmit();
              }
            }
          }}
        />
        {running ? (
          <div style={{ display: 'flex', gap: 6 }}>
            <button
              type="button"
              className="btn-primary"
              disabled={!input.trim()}
              onClick={handleSteer}
            >
               Steer
            </button>
            <button type="button" className="btn-danger" onClick={onCancel}>
               Stop
            </button>
          </div>
        ) : (
          <button
            type="button"
            className="btn-primary"
            disabled={!engineReady || !input.trim()}
            onClick={handleSubmit}
          >
             Send
          </button>
        )}
      </div>
    </div>
  );
}
