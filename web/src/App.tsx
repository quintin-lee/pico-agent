import { useEffect, useRef, useState } from 'react';
import { listen } from '@tauri-apps/api/event';
import { api, initClient, setTokens } from './api/client';
import type { Message, Session, TokenResponse } from './api/types';
import { Login } from './auth/Login';
import { DeviceShare } from './auth/DeviceShare';
import { getDeviceId } from './auth/store';
import { Chat } from './chat/Chat';
import { SessionList } from './chat/SessionList';
import { isTauri, platformName } from './platform';
import { SyncPoller } from './sync/poller';

export default function App() {
  const [ready, setReady] = useState(false);
  const [authed, setAuthed] = useState(false);
  const [sessions, setSessions] = useState<Session[]>([]);
  const [selected, setSelected] = useState<number | null>(null);
  const [external, setExternal] = useState<Message[]>([]);
  const [error, setError] = useState('');
  const selectedRef = useRef<number | null>(null);

  async function exchangeTicket(ticket: string) {
    setError('');
    try {
      const deviceId = await getDeviceId();
      const result = await api<TokenResponse>('/api/auth/device-ticket/exchange', {
        method: 'POST',
        body: JSON.stringify({
          ticket,
          device_id: deviceId,
          device_name: platformName(),
          platform: 'desktop',
        }),
      });
      await setTokens({
        token: result.token,
        refreshToken: result.refresh_token,
        deviceSessionId: result.device_session_id,
        deviceId,
      });
      setAuthed(true);
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    }
  }

  useEffect(() => {
    let alive = true;
    void (async () => {
      const tokens = await initClient();
      if (alive) {
        setAuthed(!!tokens?.token);
        setReady(true);
      }
    })();

    // Deep link: pico-agent://auth?ticket=... (Tauri emits `auth-ticket` from Rust)
    let unlisten: (() => void) | undefined;
    if (isTauri()) {
      void listen<string>('auth-ticket', (event) => void exchangeTicket(event.payload)).then(
        (fn) => {
          unlisten = fn;
        },
      );
    }
    return () => {
      alive = false;
      unlisten?.();
    };
  }, []);

  useEffect(() => {
    selectedRef.current = selected;
  }, [selected]);

  useEffect(() => {
    if (!authed) return;
    const poller = new SyncPoller(
      (list) =>
        setSessions((prev) => {
          const map = new Map(prev.map((s) => [s.id, s]));
          for (const s of list) map.set(s.id, s);
          return [...map.values()].sort((a, b) => b.updated_at.localeCompare(a.updated_at));
        }),
      (sessionId, messages) => {
        if (sessionId === selectedRef.current) {
          setExternal((prev) => [...prev, ...messages]);
        }
      },
    );
    poller.start();
    return () => poller.stop();
  }, [authed]);

  if (!ready) return <p className="loading">加载中...</p>;
  if (!authed) return <Login onLogin={() => setAuthed(true)} />;

  return (
    <div className="app">
      <header>
        <span>pico-agent</span>
        <DeviceShare />
      </header>
      {error && <p className="error">{error}</p>}
      <main>
        <SessionList
          sessions={sessions}
          selectedId={selected}
          onSelect={(id) => {
            setExternal([]);
            setSelected(id);
          }}
          onCreated={(s) => {
            setSessions((prev) => [s, ...prev]);
            setSelected(s.id);
          }}
        />
        {selected ? (
          <Chat sessionId={selected} externalMessages={external} />
        ) : (
          <section className="chat empty">请选择或新建一个会话</section>
        )}
      </main>
    </div>
  );
}
