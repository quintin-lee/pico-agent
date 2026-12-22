import { useState } from 'react';
import { api } from '../api/client';
import type { Session, SyncStatus, UserProfile } from '../api/types';

interface Props {
  sessions: Session[];
  selectedId: number | null;
  user: UserProfile | null;
  syncStatus: SyncStatus;
  onSelect: (id: number) => void;
  onNewChat: () => void;
  onRenamed: (id: number, title: string) => void;
  onDeleted: (id: number) => void;
  onManualSync: () => void;
  onOpenSettings: () => void;
  onCloseSidebar: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

function formatRelativeTime(ts: string): string {
  if (!ts) return '';
  const parsed = Date.parse(ts.replace(' ', 'T') + (ts.endsWith('Z') ? '' : 'Z'));
  if (!Number.isFinite(parsed)) return '';
  const diffSec = Math.max(0, Math.floor((Date.now() - parsed) / 1000));
  if (diffSec < 60) return '刚刚';
  if (diffSec < 3600) return `${Math.floor(diffSec / 60)}分钟前`;
  if (diffSec < 86400) return `${Math.floor(diffSec / 3600)}小时前`;
  if (diffSec < 172800) return '昨天';
  const d = new Date(parsed);
  const pad = (n: number) => String(n).padStart(2, '0');
  return `${pad(d.getMonth() + 1)}-${pad(d.getDate())}`;
}

export function SessionList({
  sessions,
  selectedId,
  user,
  syncStatus,
  onSelect,
  onNewChat,
  onRenamed,
  onDeleted,
  onManualSync,
  onOpenSettings,
  onCloseSidebar,
  onToast,
}: Props) {
  const [query, setQuery] = useState('');
  const [editingId, setEditingId] = useState<number | null>(null);
  const [draftTitle, setDraftTitle] = useState('');
  const [confirmDeleteId, setConfirmDeleteId] = useState<number | null>(null);
  const [busyId, setBusyId] = useState<number | null>(null);

  const normalizedQuery = query.trim().toLowerCase();
  const filtered = normalizedQuery
    ? sessions.filter(
        (s) =>
          (s.title || '').toLowerCase().includes(normalizedQuery) ||
          (s.model || '').toLowerCase().includes(normalizedQuery),
      )
    : sessions;

  function startRename(s: Session) {
    setConfirmDeleteId(null);
    setEditingId(s.id);
    setDraftTitle(s.title || '新对话');
  }

  async function commitRename(id: number) {
    const title = draftTitle.trim();
    if (!title) {
      setEditingId(null);
      return;
    }
    setBusyId(id);
    try {
      await api(`/api/ai/sessions/${id}`, {
        method: 'PUT',
        body: JSON.stringify({ title }),
      });
      onRenamed(id, title);
      setEditingId(null);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : '重命名失败');
    } finally {
      setBusyId(null);
    }
  }

  async function commitDelete(id: number) {
    setBusyId(id);
    try {
      await api(`/api/ai/sessions/${id}`, { method: 'DELETE' });
      setConfirmDeleteId(null);
      onDeleted(id);
      onToast('success', '已删除会话');
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : '删除失败');
    } finally {
      setBusyId(null);
    }
  }

  const syncLabel =
    syncStatus === 'syncing'
      ? '同步中...'
      : syncStatus === 'offline'
        ? '连接异常'
        : syncStatus === 'synced'
          ? '已同步'
          : '待同步';

  return (
    <aside className="sidebar" aria-label="会话列表">
      <div className="sidebar-top">
        <div className="sidebar-brand">
          <svg viewBox="0 0 64 64" width="22" height="22" aria-hidden="true">
            <defs>
              <linearGradient id="sb-bg" x1="0" y1="0" x2="1" y2="1">
                <stop offset="0%" stopColor="#4f46e5" />
                <stop offset="100%" stopColor="#2563eb" />
              </linearGradient>
            </defs>
            <rect x="2" y="2" width="60" height="60" rx="16" fill="url(#sb-bg)" />
            <path
              d="M32 13l4.6 13.4L50 31l-13.4 4.6L32 49l-4.6-13.4L14 31l13.4-4.6L32 13z"
              fill="#fff"
            />
          </svg>
          <span>pico-agent</span>
        </div>
        <button
          type="button"
          className="icon-btn sidebar-close-btn"
          onClick={onCloseSidebar}
          aria-label="收起侧栏"
          title="收起侧栏 (Ctrl+B)"
        >
          ⟨
        </button>
      </div>

      <button type="button" className="btn-primary new-chat-btn" onClick={onNewChat}>
        <span>＋ 新对话</span>
        <kbd>Ctrl+N</kbd>
      </button>

      <div className="sidebar-search">
        <input
          value={query}
          onChange={(e) => setQuery(e.target.value)}
          placeholder="搜索会话..."
          aria-label="搜索会话"
        />
        {query && (
          <button
            type="button"
            className="clear-search"
            onClick={() => setQuery('')}
            aria-label="清除搜索"
          >
            ✕
          </button>
        )}
      </div>

      <ul className="session-list">
        {filtered.length === 0 ? (
          <li className="session-empty">
            {normalizedQuery ? '未找到匹配的会话' : '暂无会话，点击上方开始'}
          </li>
        ) : (
          filtered.map((s) => {
            const isSelected = s.id === selectedId;
            const isEditing = editingId === s.id;
            const isConfirming = confirmDeleteId === s.id;
            return (
              <li
                key={s.id}
                className={`session-item ${isSelected ? 'active' : ''}`}
              >
                {isEditing ? (
                  <input
                    className="session-rename-input"
                    value={draftTitle}
                    autoFocus
                    disabled={busyId === s.id}
                    onChange={(e) => setDraftTitle(e.target.value)}
                    onBlur={() => void commitRename(s.id)}
                    onKeyDown={(e) => {
                      if (e.key === 'Enter' && !e.nativeEvent.isComposing) {
                        e.preventDefault();
                        void commitRename(s.id);
                      } else if (e.key === 'Escape') {
                        setEditingId(null);
                      }
                    }}
                  />
                ) : (
                  <>
                    <button
                      type="button"
                      className="session-select"
                      onClick={() => onSelect(s.id)}
                      title={s.title || '新对话'}
                    >
                      <span className="session-title">{s.title || '新对话'}</span>
                      <span className="session-sub">
                        {s.model && <span className="session-model">{s.model}</span>}
                        <span className="session-time">{formatRelativeTime(s.updated_at)}</span>
                      </span>
                    </button>

                    {isConfirming ? (
                      <div className="session-confirm">
                        <button
                          type="button"
                          className="mini-btn danger"
                          disabled={busyId === s.id}
                          onClick={() => void commitDelete(s.id)}
                        >
                          删除
                        </button>
                        <button
                          type="button"
                          className="mini-btn"
                          onClick={() => setConfirmDeleteId(null)}
                        >
                          取消
                        </button>
                      </div>
                    ) : (
                      <div className="session-actions">
                        <button
                          type="button"
                          className="mini-icon"
                          title="重命名"
                          aria-label="重命名会话"
                          onClick={() => startRename(s)}
                        >
                          ✎
                        </button>
                        <button
                          type="button"
                          className="mini-icon danger"
                          title="删除"
                          aria-label="删除会话"
                          onClick={() => setConfirmDeleteId(s.id)}
                        >
                          🗑
                        </button>
                      </div>
                    )}
                  </>
                )}
              </li>
            );
          })
        )}
      </ul>

      <div className="sidebar-footer">
        <div className="sync-row">
          <span className={`sync-status sync-${syncStatus}`}>
            <span className="sync-dot" aria-hidden="true" />
            {syncLabel}
          </span>
          <button
            type="button"
            className="icon-btn"
            onClick={onManualSync}
            title="立即同步"
            aria-label="立即同步"
          >
            ↻
          </button>
        </div>

        <button
          type="button"
          className="user-settings-btn"
          onClick={onOpenSettings}
          title="打开设置"
        >
          <span className="user-avatar" aria-hidden="true">
            {(user?.username || 'U').slice(0, 1).toUpperCase()}
          </span>
          <span className="user-meta">
            <strong>{user?.username || '账户'}</strong>
            <span>设置与设备</span>
          </span>
          <span aria-hidden="true">⚙</span>
        </button>
      </div>
    </aside>
  );
}
