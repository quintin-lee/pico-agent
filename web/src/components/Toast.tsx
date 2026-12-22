export type ToastType = 'info' | 'success' | 'error';

export interface ToastItem {
  id: number;
  type: ToastType;
  text: string;
}

interface Props {
  items: ToastItem[];
  onDismiss: (id: number) => void;
}

export function ToastStack({ items, onDismiss }: Props) {
  if (items.length === 0) return null;
  return (
    <div className="toast-stack" role="status" aria-live="polite">
      {items.map((item) => (
        <button
          key={item.id}
          type="button"
          className={`toast toast-${item.type}`}
          onClick={() => onDismiss(item.id)}
        >
          <span className="toast-dot" aria-hidden="true" />
          <span className="toast-text">{item.text}</span>
        </button>
      ))}
    </div>
  );
}
