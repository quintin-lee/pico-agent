import { useEffect, useRef, useState, type DragEvent } from 'react';
import { api, listRunners, respondApproval } from '../api/client';
import type { Message, ProviderModels, RunnerInfo, Session } from '../api/types';
import type { ApprovalDecision } from '../coding/components/ApprovalCard';
import { copyText } from '../platform';
import { ChatComposer } from './ChatComposer';
import { ChatHeader } from './ChatHeader';
import { ChatMessageItem } from './ChatMessageItem';
import { ChatWelcome } from './ChatWelcome';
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
  onExternalConsumed?: () => void;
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
  onExternalConsumed,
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
    onExternalConsumed,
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
          body: JSON.stringify({ model, provider }),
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
    await runStream({
      content: text,
      images: attached,
      onStreamStarted: () => {
        setInput('');
        setImages([]);
      },
    });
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
      <ChatHeader
        title={session?.title || 'New chat'}
        providers={providers}
        selectedModel={selectedModel}
        currentChoice={currentChoice}
        hasCurrentInList={hasCurrentInList}
        canExport={messages.length > 0}
        runners={runners}
        selectedRunnerId={selectedRunnerId}
        onToggleSidebar={onToggleSidebar}
        onModelChange={(val) => void handleModelChange(val)}
        onExport={() => exportSessionMarkdown(session?.title || 'New chat', messages)}
        onRunnerChange={setSelectedRunnerId}
        onRefreshRunners={() => void refreshRunners()}
      />

      <div
        className="messages-wrap"
        ref={messagesWrapRef}
        onScroll={handleMessagesScroll}
      >
        <div className="messages-inner">
          {loadingHistory ? (
            <div className="chat-center-hint">Loading conversation history...</div>
          ) : messages.length === 0 ? (
            <ChatWelcome
              onSelectPrompt={(prompt) => {
                setInput(prompt);
                textareaRef.current?.focus();
              }}
            />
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
