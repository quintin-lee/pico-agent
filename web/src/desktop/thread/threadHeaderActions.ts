import type { Dispatch } from 'react';
import type { Thread } from '../model/types';
import type { DesktopAction } from '../store/desktopState';
import { repoSource } from '../repo/repoSource';
import type { LocalHostSource } from '../sources/localHostSource';
import type { RemoteServeSource } from '../sources/remoteServeSource';

interface Handlers {
  thread: Thread;
  key: string;
  isLocal: boolean;
  localSource: LocalHostSource;
  remoteSource: RemoteServeSource;
  dispatch: Dispatch<DesktopAction>;
  selectThread: (thread: Thread | null) => Promise<void>;
  refreshLocal: () => Promise<void>;
  bumpRepoRefresh: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

/**
 * Thread-header actions (rename / pin / fork / archive / undo) extracted from
 * ThreadWorkspace so the workspace stays a composition root. Each handler
 * applies the optimistic store patch and surfaces failures as toasts.
 */
export function createThreadHeaderHandlers(h: Handlers) {
  const { thread, key, isLocal, localSource, remoteSource, dispatch, selectThread, refreshLocal, bumpRepoRefresh, onToast } = h;

  const handleRename = async (name: string) => {
    try {
      if (isLocal) await localSource.renameThread(thread.ref.threadId, name);
      else await remoteSource.renameThread(thread.ref.threadId, name);
      dispatch({ type: 'threads/patch', key, patch: { title: name } });
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Rename failed');
    }
  };

  const handleTogglePin = async () => {
    const pinned = !thread.pinned;
    if (isLocal) {
      await localSource.setThreadMeta(thread.ref.threadId, { pinned });
      dispatch({ type: 'threads/patch', key, patch: { pinned } });
    } else {
      dispatch({ type: 'remoteEntry/set', key, patch: { pinned } });
    }
  };

  const handleFork = async () => {
    if (!isLocal) return;
    try {
      const forked = await localSource.forkThread(thread.ref.threadId);
      dispatch({ type: 'threads/upsert', thread: forked });
      await selectThread(forked);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Fork failed');
    }
  };

  const handleToggleArchive = async () => {
    const archived = !thread.archived;
    if (isLocal) {
      try {
        await localSource.archiveThread(thread.ref.threadId, archived);
        dispatch({ type: 'threads/patch', key, patch: { archived } });
        await refreshLocal();
      } catch (err) {
        onToast('error', err instanceof Error ? err.message : 'Archive failed');
      }
    } else {
      dispatch({ type: 'remoteEntry/set', key, patch: { archived } });
    }
  };

  const handleUndo = async () => {
    if (!isLocal) return;
    try {
      const res = await repoSource.undoThread(thread.ref.threadId);
      onToast('success', res.summary || `Restored ${res.restored} file(s)`);
      await selectThread(thread);
      bumpRepoRefresh();
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : 'Undo failed');
    }
  };

  return { handleRename, handleTogglePin, handleFork, handleToggleArchive, handleUndo };
}