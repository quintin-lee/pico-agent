import { useState } from 'react';
import type { ConnectionCapabilities, ThreadRuntime, TurnInputPart } from '../model/types';

interface Props {
  runtime: ThreadRuntime;
  capabilities: ConnectionCapabilities;
  disabled?: boolean;
  onSend: (input: TurnInputPart[]) => void;
  onSteer: (message: string) => void;
  onCancel: () => void;
}

export function ThreadComposer({
  runtime,
  capabilities,
  disabled,
  onSend,
  onSteer,
  onCancel,
}: Props) {
  const [text, setText] = useState('');
  const [imagePath, setImagePath] = useState('');
  const [showImageInput, setShowImageInput] = useState(false);

  const isRunning =
    runtime === 'running' || runtime === 'waiting-approval' || runtime === 'waiting-input';

  const submit = () => {
    const trimmed = text.trim();
    const img = imagePath.trim();
    if (!trimmed && !img) return;
    if (isRunning && capabilities.steer && trimmed) {
      onSteer(trimmed);
      setText('');
      return;
    }
    const parts: TurnInputPart[] = [];
    if (trimmed) parts.push({ type: 'text', text: trimmed });
    if (img && capabilities.localImage) parts.push({ type: 'localImage', path: img });
    if (parts.length === 0) return;
    onSend(parts);
    setText('');
    setImagePath('');
    setShowImageInput(false);
  };

  return (
    <div className="ds-composer">
      {showImageInput && capabilities.localImage && (
        <div className="ds-image-row">
          <input
            value={imagePath}
            onChange={(e) => setImagePath(e.target.value)}
            placeholder="Absolute path to local image file..."
          />
          <button type="button" className="ds-btn" onClick={() => setShowImageInput(false)}>Close</button>
        </div>
      )}
      <textarea
        className="ds-composer-input"
        rows={3}
        disabled={disabled}
        value={text}
        onChange={(e) => setText(e.target.value)}
        placeholder={
          isRunning
            ? capabilities.steer
              ? 'Send steering message while running...'
              : 'Turn is running...'
            : 'Ask anything or describe a task...'
        }
        onKeyDown={(e) => {
          if (e.key === 'Enter' && !e.shiftKey) {
            e.preventDefault();
            submit();
          }
        }}
      />
      <div className="ds-composer-bar">
        <div className="ds-composer-left">
          <button
            type="button"
            className="ds-btn"
            disabled={!capabilities.localImage || disabled}
            title={capabilities.localImage ? 'Attach local image' : 'Images not supported on this connection'}
            onClick={() => setShowImageInput((v) => !v)}
          >
            Attach image
          </button>
        </div>
        <div className="ds-composer-right">
          {isRunning && (
            <button type="button" className="ds-btn ds-btn-danger" onClick={onCancel}>
              Cancel
            </button>
          )}
          <button
            type="button"
            className="ds-btn ds-btn-primary"
            disabled={disabled || (isRunning && !capabilities.steer) || (!text.trim() && !imagePath.trim())}
            onClick={submit}
          >
            {isRunning && capabilities.steer ? 'Steer' : 'Send'}
          </button>
        </div>
      </div>
    </div>
  );
}
