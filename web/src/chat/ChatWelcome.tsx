interface ChatWelcomeProps {
  onSelectPrompt: (prompt: string) => void;
}

const QUICK_PROMPTS = [
  'Summarize the key risks of a technical proposal for me',
  'Write a Rust async timeout & retry example',
  'Check my current task plan for anything missing',
];

export function ChatWelcome({ onSelectPrompt }: ChatWelcomeProps) {
  return (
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
        {QUICK_PROMPTS.map((prompt) => (
          <button
            key={prompt}
            type="button"
            className="prompt-chip"
            onClick={() => onSelectPrompt(prompt)}
          >
            {prompt}
          </button>
        ))}
      </div>
    </div>
  );
}
