import { api } from '../api/client';
import type { Session } from '../api/types';

interface Props {
  sessions: Session[];
  selectedId: number | null;
  onSelect: (id: number) => void;
  onCreated: (session: Session) => void;
}

export function SessionList({ sessions, selectedId, onSelect, onCreated }: Props) {
  async function create() {
    const data = await api<{ id: number }>('/api/ai/sessions', {
      method: 'POST',
      body: JSON.stringify({ title: '新对话' }),
    });
    onCreated({
      id: data.id,
      user_id: 0,
      title: '新对话',
      model: '',
      provider: '',
      created_at: '',
      updated_at: '',
    });
  }

  return (
    <aside className="sessions">
      <button onClick={create}>新对话</button>
      <ul>
        {sessions.map((s) => (
          <li key={s.id}>
            <button
              className={s.id === selectedId ? 'active' : ''}
              onClick={() => onSelect(s.id)}
            >
              {s.title || '新对话'}
            </button>
          </li>
        ))}
      </ul>
    </aside>
  );
}
