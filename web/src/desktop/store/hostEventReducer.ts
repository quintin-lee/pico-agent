import type { Dispatch } from 'react';
import { LOCAL_CONNECTION_ID, threadKey } from '../model/normalize';
import type { Thread, ThreadRuntime } from '../model/types';
import type { HostEventPayload } from '../sources/hostBridge';
import type { DesktopAction, DesktopState } from './desktopReducer';

/**
 * Pure translation from thread-host JSON-RPC notifications to store actions.
 * Extracted from DesktopStoreProvider so the provider stays a thin composition
 * root (file-size budget) and the event mapping is unit-testable without React.
 */
export function reduceHostEvent(
  ev: HostEventPayload,
  state: DesktopState,
  dispatch: Dispatch<DesktopAction>,
): void {
  const p = ev.params ?? {};
  const tid = typeof p.threadId === 'string' ? p.threadId : '';
  const key = tid ? threadKey({ connectionId: LOCAL_CONNECTION_ID, threadId: tid }) : '';

  if (ev.method === 'host/exited') {
    dispatch({ type: 'conn/status', connectionId: LOCAL_CONNECTION_ID, status: 'offline' });
    dispatch({ type: 'host/warnings', warnings: state.hostWarnings, error: 'Local thread host exited' });
    return;
  }
  if (ev.method === 'thread/started' && p.thread) {
    dispatch({ type: 'threads/upsert', thread: p.thread as Thread });
    return;
  }
  if (ev.method === 'thread/updated' && key && p.patch) {
    dispatch({ type: 'threads/patch', key, patch: p.patch as Partial<Thread> });
    return;
  }
  if (ev.method === 'thread/archived' && key) {
    dispatch({ type: 'threads/patch', key, patch: { archived: Boolean(p.archived) } });
    return;
  }
  if (!key) return;
  if (ev.method === 'turn/started') {
    dispatch({ type: 'thread/error', key, error: null });
    dispatch({ type: 'threads/patch', key, patch: { runtime: 'running' } });
  } else if (ev.method === 'turn/delta' || ev.method === 'assistant/delta') {
    const text = streamText(p);
    if (text) dispatch({ type: 'messages/appendDelta', key, kind: 'delta', text });
  } else if (ev.method === 'turn/thinking' || ev.method === 'assistant/thinking') {
    const text = streamText(p);
    if (text) dispatch({ type: 'messages/appendDelta', key, kind: 'thinking', text });
  } else if (ev.method === 'tool/call') {
    dispatch({
      type: 'messages/toolCall',
      key,
      id: String(p.call_id || p.id || `tc_${Date.now()}`),
      name: String(p.name || 'tool'),
      args: typeof p.arguments === 'string' ? p.arguments : JSON.stringify(p.arguments ?? {}),
    });
  } else if (ev.method === 'tool/result') {
    dispatch({
      type: 'messages/toolResult',
      key,
      id: String(p.tool_call_id || p.call_id || p.id || ''),
      name: String(p.name || 'tool'),
      result: typeof p.result === 'string' ? p.result : JSON.stringify(p.result ?? {}),
    });
  } else if (ev.method === 'tool/output' && typeof p.chunk === 'string') {
    dispatch({
      type: 'messages/toolOutput',
      key,
      id: String(p.tool_call_id || p.call_id || p.id || ''),
      chunk: p.chunk,
    });
  } else if (ev.method === 'approval/request' && typeof p.request_id === 'string') {
    dispatch({
      type: 'approval/set',
      key,
      req: {
        threadKey: key,
        threadId: tid,
        turnId: typeof p.turnId === 'string' ? p.turnId : undefined,
        request_id: p.request_id,
        tool_name: String(p.tool_name || 'tool'),
        summary: String(p.summary || 'Approval required'),
        command: typeof p.command === 'string' ? p.command : undefined,
        path: typeof p.path === 'string' ? p.path : undefined,
        reason: typeof p.reason === 'string' ? p.reason : undefined,
        diff_preview: typeof p.diff_preview === 'string' ? p.diff_preview : undefined,
      },
    });
  } else if (ev.method === 'input/request' && typeof p.request_id === 'string') {
    dispatch({
      type: 'input/set',
      key,
      req: {
        threadKey: key,
        threadId: tid,
        turnId: typeof p.turnId === 'string' ? p.turnId : undefined,
        request_id: p.request_id,
        questions: Array.isArray(p.questions) ? (p.questions as never[]) : [],
      },
    });
  } else if (ev.method === 'mcpServer/elicitation/request' && typeof p.request_id === 'string') {
    dispatch({
      type: 'elicit/set',
      key,
      req: {
        threadKey: key,
        threadId: tid,
        turnId: typeof p.turnId === 'string' ? p.turnId : undefined,
        request_id: p.request_id,
        serverName: String(p.serverName || 'mcp'),
        message: typeof p.message === 'string' ? p.message : undefined,
        requestedSchema: (p.requestedSchema as Record<string, unknown> | undefined) ?? undefined,
      },
    });
  } else if (ev.method === 'turn/error') {
    dispatch({ type: 'thread/error', key, error: String(p.message || 'Turn error') });
  } else if (ev.method === 'turn/done') {
    const rt: ThreadRuntime = state.errorsByThread[key] ? 'error' : 'idle';
    dispatch({ type: 'messages/finishTurn', key, runtime: rt });
  }
}

/** Stream payloads vary between content/delta/text across app-server versions. */
function streamText(p: Record<string, unknown>): string {
  if (typeof p.content === 'string') return p.content;
  if (typeof p.delta === 'string') return p.delta;
  if (typeof p.text === 'string') return p.text;
  return '';
}