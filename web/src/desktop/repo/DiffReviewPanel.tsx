import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { useDesktopStore } from '../store/DesktopStoreProvider';
import { formatReviewCommentsPrompt, parseUnifiedDiff } from './diffParser';
import { repoSource } from './repoSource';
import type { GitDiffMode, GitDiffResponse, InlineReviewComment, ParsedDiffFile, ParsedDiffLine } from './repoTypes';

interface Props {
  threadId: string;
  projectId: string;
  cwd: string;
  isWorktree: boolean;
  focusPath?: string | null;
  onFocusPathHandled?: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

let commentSeq = 1;

export function DiffReviewPanel({
  threadId,
  projectId,
  cwd,
  isWorktree,
  focusPath,
  onFocusPathHandled,
  onToast,
}: Props) {
  const { state, sendTurnToActive, insertIntoComposer, bumpRepoRefresh } = useDesktopStore();
  const [mode, setMode] = useState<GitDiffMode>(isWorktree ? 'worktree' : 'working');
  const [data, setData] = useState<GitDiffResponse | null>(null);
  const [loading, setLoading] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [collapsed, setCollapsed] = useState<Record<string, boolean>>({});
  const [comments, setComments] = useState<InlineReviewComment[]>([]);
  const [draftKey, setDraftKey] = useState<string | null>(null);
  const [draftMeta, setDraftMeta] = useState<{ file: string; line: number; side: 'old' | 'new'; codeLine: string } | null>(null);
  const [draftBody, setDraftBody] = useState('');
  const fileCardRefs = useRef<Record<string, HTMLDivElement | null>>({});

  useEffect(() => {
    setMode(isWorktree ? 'worktree' : 'working');
  }, [isWorktree, threadId]);

  const load = useCallback(async () => {
    setLoading(true);
    setError(null);
    try {
      const res = await repoSource.gitDiff({ threadId, projectId }, mode);
      setData(res);
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setLoading(false);
    }
  }, [mode, projectId, threadId]);

  useEffect(() => {
    void load();
  }, [load, state.repoRefreshTick]);

  const files = useMemo(() => parseUnifiedDiff(data?.diff ?? ''), [data?.diff]);

  useEffect(() => {
    if (!focusPath || loading || !data) return;
    const match = files.find((f) => f.path === focusPath);
    if (match) {
      setCollapsed((prev) => (prev[focusPath] ? { ...prev, [focusPath]: false } : prev));
      const el = fileCardRefs.current[focusPath];
      if (el && typeof el.scrollIntoView === 'function') {
        el.scrollIntoView({ block: 'nearest' });
      }
      onFocusPathHandled?.();
    } else {
      onFocusPathHandled?.();
    }
  }, [focusPath, files, loading, data, onFocusPathHandled]);

  const lineKey = (file: string, ln: ParsedDiffLine, idx: number) =>
    `${file}:${ln.kind}:${ln.oldLine ?? ''}:${ln.newLine ?? ''}:${idx}`;

  const openDraft = (file: ParsedDiffFile, ln: ParsedDiffLine, idx: number) => {
    const side: 'old' | 'new' = ln.kind === 'del' ? 'old' : 'new';
    const lineNum = (side === 'old' ? ln.oldLine : ln.newLine) ?? 1;
    setDraftKey(lineKey(file.path, ln, idx));
    setDraftMeta({ file: file.path, line: lineNum, side, codeLine: ln.text });
    setDraftBody('');
  };

  const saveDraft = () => {
    if (!draftMeta || !draftBody.trim()) return;
    setComments((prev) => [
      ...prev,
      { id: `rc_${commentSeq++}`, ...draftMeta, body: draftBody.trim() },
    ]);
    setDraftKey(null);
    setDraftMeta(null);
    setDraftBody('');
  };

  const handleStage = async (path: string, unstage: boolean) => {
    try {
      await repoSource.gitStage({ threadId, projectId }, path, unstage);
      onToast('success', unstage ? `Unstaged ${path}` : `Staged ${path}`);
      bumpRepoRefresh();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Git stage failed');
    }
  };

  const handleDiscard = async (path: string) => {
    if (!window.confirm(`Discard uncommitted changes to "${path}"?`)) return;
    try {
      await repoSource.gitDiscard({ threadId, projectId }, path);
      onToast('info', `Discarded changes in ${path}`);
      bumpRepoRefresh();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Discard failed');
    }
  };

  const handleOpenFile = async (relPath: string, line?: number) => {
    try {
      await repoSource.openInEditor(`${cwd}/${relPath}`, state.prefs.preferredEditor, line);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Failed to open file');
    }
  };

  const modes: GitDiffMode[] = isWorktree
    ? ['worktree', 'working', 'staged', 'unstaged']
    : ['working', 'staged', 'unstaged'];

  return (
    <div className="ds-repo-panel">
      <div className="ds-repo-toolbar">
        <div className="ds-seg-group">
          {modes.map((m) => (
            <button
              key={m}
              type="button"
              className={`ds-seg-btn ${mode === m ? 'is-active' : ''}`}
              onClick={() => setMode(m)}
            >
              {m === 'worktree' ? 'WT' : m[0].toUpperCase() + m.slice(1)}
            </button>
          ))}
        </div>
        <button type="button" className="ds-mini-btn" onClick={() => void load()} title="Refresh diff">
          ↻
        </button>
      </div>

      {data?.branch && (
        <div className="ds-repo-meta-line">
          <span className="ds-meta-chip">{data.branch}</span>
          {data.truncated && <span className="ds-warn-chip">truncated</span>}
          <span className="ds-muted">{files.length} file{files.length === 1 ? '' : 's'}</span>
        </div>
      )}

      {comments.length > 0 && (
        <div className="ds-review-bar">
          <span>{comments.length} comment{comments.length === 1 ? '' : 's'}</span>
          <div className="ds-review-bar-actions">
            <button
              type="button"
              className="ds-btn ds-btn-primary ds-btn-xs"
              onClick={() => {
                const prompt = formatReviewCommentsPrompt(comments);
                void sendTurnToActive([{ type: 'text', text: prompt }]);
                setComments([]);
              }}
            >
              Send to thread
            </button>
            <button
              type="button"
              className="ds-btn ds-btn-xs"
              onClick={() => {
                insertIntoComposer(formatReviewCommentsPrompt(comments));
                setComments([]);
              }}
            >
              Insert
            </button>
            <button type="button" className="ds-mini-btn" onClick={() => setComments([])} title="Clear comments">
              &times;
            </button>
          </div>
        </div>
      )}

      {error && <div className="ds-error-text">{error}</div>}
      {loading && !data && <div className="ds-muted">Loading diff...</div>}

      {!loading && files.length === 0 && (
        <div className="ds-empty-box">
          <p className="ds-muted">No changes for "{mode}" view.</p>
          {data?.status && <pre className="ds-mini-pre">{data.status}</pre>}
        </div>
      )}

      <div className="ds-diff-file-list">
        {files.map((file) => {
          const isCollapsed = Boolean(collapsed[file.path]);
          const fileComments = comments.filter((c) => c.file === file.path);
          return (
            <div
              key={file.path}
              className="ds-diff-card"
              data-diff-path={file.path}
              ref={(el) => {
                fileCardRefs.current[file.path] = el;
              }}
            >
              <div className="ds-diff-card-head">
                <button
                  type="button"
                  className="ds-diff-file-toggle"
                  onClick={() => setCollapsed((p) => ({ ...p, [file.path]: !p[file.path] }))}
                  title={file.path}
                >
                  <span>{isCollapsed ? '▸' : '▾'}</span>
                  <span className="ds-diff-file-name">{file.path}</span>
                </button>
                <span className="ds-diff-stats">
                  <span className="ds-stat-add">+{file.additions}</span>
                  <span className="ds-stat-del">-{file.deletions}</span>
                </span>
              </div>
              <div className="ds-diff-card-actions">
                <button type="button" className="ds-mini-btn" onClick={() => void handleOpenFile(file.path)}>Open</button>
                {mode !== 'staged' && mode !== 'worktree' && (
                  <button type="button" className="ds-mini-btn" onClick={() => void handleStage(file.path, false)}>Stage</button>
                )}
                {mode === 'staged' && (
                  <button type="button" className="ds-mini-btn" onClick={() => void handleStage(file.path, true)}>Unstage</button>
                )}
                {mode !== 'staged' && mode !== 'worktree' && (
                  <button type="button" className="ds-mini-btn ds-text-danger" onClick={() => void handleDiscard(file.path)}>Discard</button>
                )}
              </div>
              {!isCollapsed && (
                <div className="ds-diff-lines">
                  {file.lines.map((ln, idx) => {
                    const lk = lineKey(file.path, ln, idx);
                    const canComment = ln.kind === 'add' || ln.kind === 'del' || ln.kind === 'context';
                    const lineNum = ln.kind === 'del' ? ln.oldLine : ln.newLine;
                    const side: 'old' | 'new' = ln.kind === 'del' ? 'old' : 'new';
                    const matched = fileComments.filter((c) => c.line === lineNum && c.side === side);
                    return (
                      <div key={lk}>
                        <div className={`ds-dline ds-dline-${ln.kind}`}>
                          <span className="ds-dline-num">{ln.oldLine ?? ''}</span>
                          <span className="ds-dline-num">{ln.newLine ?? ''}</span>
                          {canComment ? (
                            <button
                              type="button"
                              className="ds-dline-add-comment"
                              title="Add inline review comment"
                              onClick={() => openDraft(file, ln, idx)}
                            >
                              +
                            </button>
                          ) : (
                            <span className="ds-dline-add-spacer" />
                          )}
                          <code className="ds-dline-code">{ln.text || ' '}</code>
                        </div>
                        {matched.map((c) => (
                          <div key={c.id} className="ds-inline-comment">
                            <span className="ds-inline-comment-loc">L{c.line} ({c.side}):</span>
                            <span className="ds-inline-comment-body">{c.body}</span>
                            <button
                              type="button"
                              className="ds-mini-btn"
                              onClick={() => setComments((p) => p.filter((x) => x.id !== c.id))}
                            >
                              &times;
                            </button>
                          </div>
                        ))}
                        {draftKey === lk && (
                          <div className="ds-inline-draft">
                            <textarea
                              rows={2}
                              autoFocus
                              value={draftBody}
                              onChange={(e) => setDraftBody(e.target.value)}
                              placeholder={`Review comment on ${file.path}:${draftMeta?.line}...`}
                              onKeyDown={(e) => {
                                if (e.key === 'Enter' && (e.ctrlKey || e.metaKey)) saveDraft();
                                if (e.key === 'Escape') setDraftKey(null);
                              }}
                            />
                            <div className="ds-inline-draft-btns">
                              <button type="button" className="ds-btn ds-btn-xs" onClick={() => setDraftKey(null)}>Cancel</button>
                              <button type="button" className="ds-btn ds-btn-primary ds-btn-xs" onClick={saveDraft}>Add</button>
                            </div>
                          </div>
                        )}
                      </div>
                    );
                  })}
                </div>
              )}
            </div>
          );
        })}
      </div>
    </div>
  );
}
