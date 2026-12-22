import { useEffect, useRef, useState } from 'react';
import { api, chatStream } from '../api/client';
import type { Message } from '../api/types';

interface Props {
  sessionId: number;
  /** Messages pushed in by the cross-client poller. */
  externalMessages: Message[];
}

function messageKey(m: Message): string {
  return `${m.id}:${m.content.length}`;
}

export function Chat({ sessionId, externalMessages }: Props) {
  const [messages, setMessages] = useState<Message[]>([]);
  const [input, setInput] = useState('');
  const [error, setError] = useState('');
  const [streaming, setStreaming] = useState(false);
  const bottomRef = useRef<HTMLDivElement>(null);

  useEffect(() => {
    let alive = true;
    setMessages([]);
    setError('');
    api<Message[]>(`/api/ai/sessions/${sessionId}/messages?page=1&page_size=100`)
      .then((list) => {
        if (alive) setMessages(list);
      })
      .catch((err) => setError(String(err)));
    return () => {
      alive = false;
    };
  }, [sessionId]);

  // Merge polled messages from the other client, deduping by message id.
  useEffect(() => {
    if (externalMessages.length === 0) return;
    setMessages((prev) => {
      const known = new Set(prev.map((m) => m.id));
      const additions = externalMessages.filter((m) => !known.has(m.id));
      return additions.length ? [...prev, ...additions] : prev;
    });
  }, [externalMessages]);

  useEffect(() => {
    bottomRef.current?.scrollIntoView({ behavior: 'smooth' });
  }, [messages]);

  async function send() {
    const content = input.trim();
    if (!content || streaming) return;
    setInput('');
    setError('');
    setStreaming(true);

    const assistantId = -(Date.now());
    const placeholder: Message = {
      id: assistantId,
      session_id: sessionId,
      role: 'assistant',
      content: '',
      created_at: '',
    };
    setMessages((prev) => [...prev, placeholder]);

    try {
      for await (const frame of chatStream({
        session_id: sessionId,
        content,
      })) {
        if (frame.event === 'delta') {
          try {
            const payload = JSON.parse(frame.data) as { content?: string };
            const delta = payload.content ?? '';
            setMessages((prev) =>
              prev.map((m) => (m.id === assistantId ? { ...m, content: m.content + delta } : m)),
            );
          } catch {
            // Ignore malformed delta frames.
          }
        } else if (frame.event === 'assistant_message_id') {
          const realId = Number(frame.data);
          if (Number.isFinite(realId) && realId > 0) {
            setMessages((prev) =>
              prev.map((m) => (m.id === assistantId ? { ...m, id: realId } : m)),
            );
          }
        } else if (frame.event === 'error') {
          setError(frame.data || 'AI 请求失败');
        }
      }
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setStreaming(false);
    }
  }

  return (
    <section className="chat">
      <div className="messages">
        {messages.map((m) => (
          <div key={messageKey(m)} className={`message ${m.role}`}>
            <strong>{m.role === 'user' ? '我' : '助手'}</strong>
            <p>{m.content}</p>
          </div>
        ))}
        <div ref={bottomRef} />
      </div>
      {error && <p className="error">{error}</p>}
      <div className="composer">
        <textarea
          value={input}
          onChange={(e) => setInput(e.target.value)}
          onKeyDown={(e) => {
            if (e.key === 'Enter' && !e.shiftKey) {
              e.preventDefault();
              void send();
            }
          }}
          placeholder="输入消息，Enter 发送"
        />
        <button onClick={send} disabled={streaming || !input.trim()}>
          发送
        </button>
      </div>
    </section>
  );
}
