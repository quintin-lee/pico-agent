import { useEffect, useRef, useState, type DragEvent } from 'react';
import { api, listRunners, respondApproval } from '../api/client';
import type { Message, ProviderModels, RunnerInfo, Session } from '../api/types';
import type { ApprovalDecision } from '../coding/components/ApprovalCard';
import { copyText } from '../platform';
import { ChatComposer } from './ChatComposer';
import { ChatMessageItem } from './ChatMessageItem';
import {
  ALLOWED_IMAGE_TYPES,
  MAX_IMAGE_BYTES,
  MAX_IMAGES,
  decodeModelChoice,
  encodeModelChoice,
  exportSessionMarkdown,
  readImageAsDataUrl,
} from './chatUtils';
import { useChatStream } from './useChatStream';

interface Props {
  session: Session | null;
  externalMessages: Message[];
  providers: ProviderModels[];
  defaultProvider: string;
  defaultModel: string;
  onSessionCreated: (session: Session) => void;
  onSessionUpdated: () => void;
  onMessagesHydrated: (sessionId: number, lastId: number) => void;
  onToggleSidebar: () => void;
  onToast: (type: 'info' | 'success' | 'error', text: string) => void;
}

export function Chat({
  session,
  externalMessages,
  providers,
  defaultProvider,
  defaultModel,
  onSessionCreated,
  onSessionUpdated,
  onMessagesHydrated,
  onToggleSidebar,
  onToast,
}: Props) {
  const sessionId = session?.id ?? null;

  const [input, setInput] = useState('');
  const [images, setImages] = useState<string[]>([]);
  const [enableThinking, setEnableThinking] = useState(false);
  const [selectedProvider, setSelectedProvider] = useState(defaultProvider);
  const [selectedModel, setSelectedModel] = useState(defaultModel);
  const [dragOver, setDragOver] = useState(false);
  const [showScrollBtn, setShowScrollBtn] = useState(false);
  const [editingMsgId, setEditingMsgId] = useState<number | null>(null);
  const [editingContent, setEditingContent] = useState('');
  const [copiedKey, setCopiedKey] = useState<string | null>(null);
  const [runners, setRunners] = useState<RunnerInfo[]>([]);
  const [selectedRunnerId, setSelectedRunnerId] = useState('');
  const [approvalBusy, setApprovalBusy] = useState(false);

  const messagesWrapRef = useRef<HTMLDivElement>(null);
  const textareaRef = useRef<HTMLTextAreaElement>(null);
  const stickToBottomRef = useRef(true);

  const {
    messages,
    loadingHistory,
    loadingMore,
    total,
    error,
    setError,
    streaming,
    pendingApproval,
    setPendingApproval,
    loadOlderMessages,
    stopStreaming,
    runStream,
  } = useChatStream({
    sessionId,
    externalMessages,
    selectedModel,
    selectedProvider,
    selectedRunnerId,
    enableThinking,
    messagesWrapRef,
    stickToBottomRef,
    onSessionCreated,
    onSessionUpdated,
    onMessagesHydrated,
    onSessionReset: () => setEditingMsgId(null),
    onToast,
  });

  const refreshRunners = async () => {
    try {
      const list = await listRunners();
      const online = Array.isArray(list) ? list.filter((r) => r.online) : [];
      setRunners(online);
      setSelectedRunnerId((prev) =>
        prev && online.some((r) => r.runner_id === prev) ? prev : '',
      );
    } catch {
      // Ignore transient runner fetch errors.
    }
  };

  useEffect(() => {
    void refreshRunners();
  }, []);

  // Sync selected model with session or global defaults.
  useEffect(() => {
    if (session?.model) {
      setSelectedModel(session.model);
      setSelectedProvider(session.provider || defaultProvider);
    } else {
      setSelectedModel(defaultModel);
      setSelectedProvider(defaultProvider);
    }
  }, [session?.id, session?.model, session?.provider, defaultModel, defaultProvider]);

  // Smart auto-scroll to bottom when sticky.
  useEffect(() => {
    if (stickToBottomRef.current && messagesWrapRef.current) {
      const el = messagesWrapRef.current;
      el.scrollTop = el.scrollHeight;
    }
  }, [messages]);

  function handleMessagesScroll() {
    const el = messagesWrapRef.current;
    if (!el) return;
    const distance = el.scrollHeight - el.scrollTop - el.clientHeight;
    const sticky = distance < 120;
    stickToBottomRef.current = sticky;
    setShowScrollBtn(!sticky);
  }

  function scrollToBottom() {
    const el = messagesWrapRef.current;
    if (!el) return;
    stickToBottomRef.current = true;
    el.scrollTo({ top: el.scrollHeight, behavior: 'smooth' });
    setShowScrollBtn(false);
  }

  async function handleModelChange(val: string) {
    const { provider, model } = decodeModelChoice(val);
    setSelectedProvider(provider);
    setSelectedModel(model);
    if (sessionId && model) {
      try {
        await api(`/api/ai/sessions/${sessionId}`, {
          method: 'PUT',
          body: JSON.stringify({ model }),
        });
        onSessionUpdated();
      } catch (err) {
        onToast('error', err instanceof Error ? err.message : 'Failed to switch model');
      }
    }
  }

  async function attachFiles(files: FileList | File[]) {
    const list = Array.from(files);
    const remaining = MAX_IMAGES - images.length;
    if (remaining <= 0) {
      onToast('error', `At most ${MAX_IMAGES} images may be attached per turn`);
      return;
    }
    const next: string[] = [];
    for (const file of list.slice(0, remaining)) {
      if (!ALLOWED_IMAGE_TYPES.has(file.type)) {
        onToast('error', `Unsupported image format: ${file.name || file.type}`);
        continue;
      }
      if (file.size > MAX_IMAGE_BYTES) {
        onToast('error', `Image exceeds the 10MB limit: ${file.name}`);
        continue;
      }
      try {
        const dataUrl = await readImageAsDataUrl(file);
        next.push(dataUrl);
      } catch {
        onToast('error', `Failed to read image: ${file.name}`);
      }
    }
    if (next.length > 0) {
      setImages((prev) => [...prev, ...next].slice(0, MAX_IMAGES));
    }
  }

  function handleDrop(e: DragEvent<HTMLDivElement>) {
    e.preventDefault();
    setDragOver(false);
    const files = Array.from(e.dataTransfer.files).filter((f) => f.type.startsWith('image/'));
    if (files.length > 0) {
      void attachFiles(files);
    }
  }

  async function handleSend() {
    if (streaming) return;
    if (!input.trim() && images.length === 0) return;
    const text = input;
    const attached = images;
    setInput('');
    setImages([]);
    await runStream({ content: text, images: attached });
  }

  async function handleRegenerate() {
    if (streaming) return;
    const lastUser = [...messages].reverse().find((m) => m.role === 'user');
    if (!lastUser?.content?.trim()) {
      onToast('error', 'No user message found to regenerate');
      return;
    }
    await runStream({ content: lastUser.content, regenerate: true });
  }

  async function commitEditResend(msg: Message) {
    const text = editingContent.trim();
    if (!text || msg.id <= 0) return;
    setEditingMsgId(null);
    setEditingContent('');
    await runStream({ content: text, truncateFromId: msg.id });
  }

  async function handleCopyMessage(key: string, text: string) {
    const ok = await copyText(text);
    if (ok) {
      setCopiedKey(key);
      window.setTimeout(() => setCopiedKey((cur) => (cur === key ? null : cur)), 1600);
    }
  }

  const currentChoice = selectedModel
    ? encodeModelChoice(selectedProvider || defaultProvider, selectedModel)
    : '';
  const hasCurrentInList = providers.some((p) =>
    p.models.some((m) => encodeModelChoice(p.provider_id, m) === currentChoice),
  );
  const lastAssistantKey = [...messages]
    .reverse()
    .find((m) => m.role === 'assistant')?._clientKey;

  return (
    <section
      className={`chat ${dragOver ? 'drag-over' : ''}`}
      onDragOver={(e) => {
        e.preventDefault();
        setDragOver(true);
      }}
      onDragLeave={() => setDragOver(false)}
      onDrop={handleDrop}
    >
      <header className="chat-header">
        <div className="chat-header-left">
          <button
            type="button"
            className="icon-btn"
            onClick={onToggleSidebar}
            aria-label="Toggle sidebar"
            title="Toggle sidebar (Ctrl+B)"
          >
            ☰
          </button>
          <h2 className="chat-title">{session?.title || 'New chat'}</h2>
        </div>

        <div className="chat-header-right">
          {(providers.length > 0 || selectedModel) && (
            <select
              className="model-select"
              value={currentChoice}
              onChange={(e) => void handleModelChange(e.target.value)}
              aria-label="Select model"
            >
              {!hasCurrentInList && selectedModel && (
                <option value={currentChoice}>{selectedModel}</option>
              )}
              {providers.map((p) => (
                <optgroup key={p.provider_id} label={p.provider_name || p.provider_id}>
                  {p.models.map((m) => {
                    const val = encodeModelChoice(p.provider_id, m);
                    return (
                      <option key={val} value={val}>
                        {m}
                      </option>
                    );
                  })}
                </optgroup>
              ))}
            </select>
          )}
          {messages.length > 0 && (
            <button
              type="button"
              className="btn-secondary btn-sm"
              onClick={() => exportSessionMarkdown(session?.title || 'New chat', messages)}
              title="Export as Markdown"
            >
               Export
            </button>
          )}
        </div>
      </header>

      <div className="runner-bar">
        <span className="muted">Local executor:</span>
        <select
          aria-label="Select local Runner"
          value={selectedRunnerId}
          onChange={(e) => setSelectedRunnerId(e.target.value)}
        >
          <option value="">None (cloud chat only)</option>
          {runners.map((r) => (
            <option key={r.runner_id} value={r.runner_id}>
              {r.name} · {r.workspace_root} ({r.sandbox_mode})
            </option>
          ))}
        </select>
        <button
          type="button"
          className="btn-secondary btn-sm"
          onClick={() => void refreshRunners()}
        >
           Refresh
        </button>
      </div>

      <div
        className="messages-wrap"
        ref={messagesWrapRef}
        onScroll={handleMessagesScroll}
      >
        <div className="messages-inner">
          {loadingHistory ? (
            <div className="chat-center-hint">Loading conversation history...</div>
          ) : messages.length === 0 ? (
            <div className="welcome-view">
              <div className="welcome-icon" aria-hidden="true">
                <svg viewBox="0 0 64 64" width="44" height="44">
                  <defs>
                    <linearGradient id="wel-bg" x1="0" y1="0" x2="1" y2="1">
                      <stop offset="0%" stopColor="#4f46e5" />
                      <stop offset="100%" stopColor="#2563eb" />
                    </linearGradient>
                  </defs>
                  <rect x="2" y="2" width="60" height="60" rx="16" fill="url(#wel-bg)" />
                  <path
                    d="M32 13l4.6 13.4L50 31l-13.4 4.6L32 49l-4.6-13.4L14 31l13.4-4.6L32 13z"
                    fill="#fff"
                  />
                  <circle cx="46" cy="18" r="3" fill="#c7d2fe" />
                </svg>
              </div>
              <h3>How can I help you?</h3>
              <p className="muted">Supports multi-turn chat, deep thinking, tool calls, image recognition and real-time Web / desktop sync</p>
              <div className="quick-prompts">
                {[
                  'Summarize the key risks of a technical proposal for me',
                  'Write a Rust async timeout & retry example',
                  'Check my current task plan for anything missing',
                ].map((prompt) => (
                  <button
                    key={prompt}
                    type="button"
                    className="prompt-chip"
                    onClick={() => {
                      setInput(prompt);
                      textareaRef.current?.focus();
                    }}
                  >
                    {prompt}
                  </button>
                ))}
              </div>
            </div>
          ) : (
            <>
              {messages.length < total && (
                <div className="load-more-wrap">
                  <button
                    type="button"
                    className="btn-secondary btn-sm"
                    disabled={loadingMore}
                    onClick={() => void loadOlderMessages()}
                  >
                    {loadingMore
                      ? 'Loading...'
                      : `Load earlier messages (${total - messages.length} remaining)`}
                  </button>
                </div>
              )}

              {messages.map((m) => {
                const key = m._clientKey || `db-${m.id}`;
                const isUser = m.role === 'user';
                return (
                  <ChatMessageItem
                    key={key}
                    message={m}
                    itemKey={key}
                    isEditing={editingMsgId === m.id && m.id > 0}
                    editingContent={editingContent}
                    isLastAssistant={!isUser && key === lastAssistantKey}
                    streaming={streaming}
                    copied={copiedKey === key}
                    onEditingContentChange={setEditingContent}
                    onCommitEdit={(msg) => void commitEditResend(msg)}
                    onCancelEdit={() => setEditingMsgId(null)}
                    onCopy={(k, text) => void handleCopyMessage(k, text)}
                    onStartEdit={(msg) => {
                      setEditingMsgId(msg.id);
                      setEditingContent(msg.content);
                    }}
                    onRegenerate={() => void handleRegenerate()}
                  />
                );
              })}
            </>
          )}
        </div>
      </div>

      {showScrollBtn && (
        <button
          type="button"
          className="scroll-bottom-btn"
          onClick={scrollToBottom}
          aria-label="Back to bottom"
        >
          ↓ Back to bottom
        </button>
      )}

      <ChatComposer
        input={input}
        images={images}
        enableThinking={enableThinking}
        streaming={streaming}
        error={error}
        pendingApproval={pendingApproval}
        approvalBusy={approvalBusy}
        textareaRef={textareaRef}
        onInputChange={setInput}
        onAttachFiles={(files) => void attachFiles(files)}
        onRemoveImage={(idx) => setImages((prev) => prev.filter((_, i) => i !== idx))}
        onToggleThinking={() => setEnableThinking((v) => !v)}
        onSend={() => void handleSend()}
        onStop={stopStreaming}
        onDismissError={() => setError('')}
        onRespondApproval={(decision: ApprovalDecision, feedback: string) => {
          if (!pendingApproval) return;
          setApprovalBusy(true);
          void respondApproval(pendingApproval.request_id, decision, feedback)
            .then(() => setPendingApproval(null))
            .catch((err) =>
              onToast('error', err instanceof Error ? err.message : 'Failed to submit approval'),
            )
            .finally(() => setApprovalBusy(false));
        }}
      />
    </section>
  );
}
