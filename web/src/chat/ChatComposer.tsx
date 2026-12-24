import { useEffect, useRef, type ClipboardEvent, type RefObject } from 'react';
import {
  ApprovalCard,
  type ApprovalDecision,
  type ApprovalRequestData,
} from '../coding/components/ApprovalCard';

interface ChatComposerProps {
  input: string;
  images: string[];
  enableThinking: boolean;
  streaming: boolean;
  error: string;
  pendingApproval: ApprovalRequestData | null;
  approvalBusy: boolean;
  textareaRef: RefObject<HTMLTextAreaElement | null>;
  onInputChange: (value: string) => void;
  onAttachFiles: (files: FileList | File[]) => void;
  onRemoveImage: (index: number) => void;
  onToggleThinking: () => void;
  onSend: () => void;
  onStop: () => void;
  onDismissError: () => void;
  onRespondApproval: (decision: ApprovalDecision, feedback: string) => void;
}

export function ChatComposer({
  input,
  images,
  enableThinking,
  streaming,
  error,
  pendingApproval,
  approvalBusy,
  textareaRef,
  onInputChange,
  onAttachFiles,
  onRemoveImage,
  onToggleThinking,
  onSend,
  onStop,
  onDismissError,
  onRespondApproval,
}: ChatComposerProps) {
  const fileInputRef = useRef<HTMLInputElement>(null);

  // Auto-resize composer textarea.
  useEffect(() => {
    const el = textareaRef.current;
    if (!el) return;
    el.style.height = 'auto';
    el.style.height = `${Math.min(el.scrollHeight, 180)}px`;
  }, [input, textareaRef]);

  function handlePaste(e: ClipboardEvent<HTMLTextAreaElement>) {
    const files: File[] = [];
    for (const item of Array.from(e.clipboardData.items)) {
      if (item.kind === 'file' && item.type.startsWith('image/')) {
        const f = item.getAsFile();
        if (f) files.push(f);
      }
    }
    if (files.length > 0) {
      onAttachFiles(files);
    }
  }

  return (
    <div className="composer-area">
      {pendingApproval && (
        <ApprovalCard
          request={pendingApproval}
          busy={approvalBusy}
          onRespond={onRespondApproval}
        />
      )}

      {error && (
        <div className="composer-error">
          <span>{error}</span>
          <button type="button" className="icon-btn" onClick={onDismissError} aria-label="Dismiss error">
            ✕
          </button>
        </div>
      )}

      <div className="composer-box">
        {images.length > 0 && (
          <div className="image-previews">
            {images.map((src, idx) => (
              <div key={idx} className="image-chip">
                <img src={src} alt={`Attachment ${idx + 1}`} />
                <button
                  type="button"
                  aria-label="Remove image"
                  onClick={() => onRemoveImage(idx)}
                >
                  ✕
                </button>
              </div>
            ))}
          </div>
        )}

        <textarea
          ref={textareaRef}
          value={input}
          rows={1}
          onChange={(e) => onInputChange(e.target.value)}
          onPaste={handlePaste}
          onKeyDown={(e) => {
            if (
              e.key === 'Enter' &&
              !e.shiftKey &&
              !e.nativeEvent.isComposing &&
              e.keyCode !== 229
            ) {
              e.preventDefault();
              onSend();
            }
          }}
          placeholder="Type a message, Enter to send, Shift+Enter for newline; paste/drop images supported"
        />

        <div className="composer-toolbar">
          <div className="composer-tools-left">
            <input
              ref={fileInputRef}
              type="file"
              accept="image/png,image/jpeg,image/webp,image/gif"
              multiple
              hidden
              onChange={(e) => {
                if (e.target.files) onAttachFiles(e.target.files);
                e.target.value = '';
              }}
            />
            <button
              type="button"
              className="tool-chip"
              onClick={() => fileInputRef.current?.click()}
              title="Attach image (max 3)"
            >
              🖼 Images{images.length > 0 ? ` (${images.length})` : ''}
            </button>
            <button
              type="button"
              className={`tool-chip ${enableThinking ? 'active' : ''}`}
              onClick={onToggleThinking}
              title="Toggle deep thinking mode"
            >
              ✦ Deep thinking
            </button>
          </div>

          {streaming ? (
            <button type="button" className="btn-danger send-btn" onClick={onStop}>
              ■ Stop
            </button>
          ) : (
            <button
              type="button"
              className="btn-primary send-btn"
              onClick={onSend}
              disabled={!input.trim() && images.length === 0}
            >
               Send ↑
            </button>
          )}
        </div>
      </div>
    </div>
  );
}
