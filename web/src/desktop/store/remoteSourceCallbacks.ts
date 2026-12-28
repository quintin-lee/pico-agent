import type { Dispatch } from 'react';
import { REMOTE_CONNECTION_ID, threadKey } from '../model/normalize';
import { getApiBaseUrl } from '../../api/client';
import type { RemoteSourceCallbacks } from '../sources/remoteServeSource';
import type { DesktopAction } from './desktopReducer';

/**
 * Remote-serve source callback wiring, extracted from DesktopStoreProvider so
 * the provider stays a composition root (file-size budget). The callbacks are
 * pure dispatch adapters: every remote event lands in the desktop store.
 */
export function createRemoteSourceCallbacks(
  dispatch: Dispatch<DesktopAction>,
): RemoteSourceCallbacks {
  return {
    onStatus: (status) =>
      dispatch({ type: 'conn/status', connectionId: REMOTE_CONNECTION_ID, status, endpoint: getApiBaseUrl() }),
    onSessionsReplaced: (threads) =>
      dispatch({ type: 'threads/replaceForConn', connectionId: REMOTE_CONNECTION_ID, threads }),
    onSessionsDelta: (delta) => {
      for (const t of delta) dispatch({ type: 'threads/upsert', thread: t });
    },
    onMessagesDelta: (tid, msgs) =>
      dispatch({ type: 'messages/mergeDelta', key: threadKey({ connectionId: REMOTE_CONNECTION_ID, threadId: tid }), messages: msgs }),
    onStreamEvent: (tid, ev) => {
      const key = threadKey({ connectionId: REMOTE_CONNECTION_ID, threadId: tid });
      if (ev.kind === 'delta') dispatch({ type: 'messages/appendDelta', key, kind: 'delta', text: ev.text });
      else if (ev.kind === 'thinking') dispatch({ type: 'messages/appendDelta', key, kind: 'thinking', text: ev.text });
      else if (ev.kind === 'tool_call') dispatch({ type: 'messages/toolCall', key, id: ev.id, name: ev.name, args: ev.args });
      else if (ev.kind === 'tool_result') dispatch({ type: 'messages/toolResult', key, id: ev.id, name: ev.name, result: ev.result });
      else if (ev.kind === 'approval') dispatch({ type: 'approval/set', key, req: { ...ev.req, threadKey: key, threadId: tid } });
      else if (ev.kind === 'error') dispatch({ type: 'thread/error', key, error: ev.message });
      else if (ev.kind === 'done') dispatch({ type: 'messages/finishTurn', key, runtime: 'idle' });
    },
  };
}