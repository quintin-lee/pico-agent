export type MermaidTheme = 'light' | 'dark';

type MermaidModule = typeof import('mermaid');

let loaderPromise: Promise<MermaidModule> | null = null;
let renderQueue: Promise<void> = Promise.resolve();
let renderSeq = 0;
let initializedConfig = '';

const FALLBACK_FONT_FAMILY =
  'system-ui, -apple-system, "Segoe UI", "PingFang SC", "Microsoft YaHei", sans-serif';

function resolveMermaidFontFamily(): string {
  if (typeof window !== 'undefined' && typeof window.getComputedStyle === 'function') {
    const font = window.getComputedStyle(document.documentElement).fontFamily?.trim();
    if (font) return font;
  }
  return FALLBACK_FONT_FAMILY;
}

function abortError(): DOMException {
  return new DOMException('Mermaid render aborted', 'AbortError');
}

export function resolveTheme(): MermaidTheme {
  const attr = document.documentElement.dataset.theme;
  if (attr === 'dark') return 'dark';
  if (attr === 'light') return 'light';
  if (typeof window.matchMedia === 'function') {
    return window.matchMedia('(prefers-color-scheme: dark)').matches ? 'dark' : 'light';
  }
  return 'light';
}

export function subscribeTheme(onChange: () => void): () => void {
  const observer = new MutationObserver(onChange);
  observer.observe(document.documentElement, {
    attributes: true,
    attributeFilter: ['data-theme'],
  });
  const media =
    typeof window.matchMedia === 'function'
      ? window.matchMedia('(prefers-color-scheme: dark)')
      : null;
  media?.addEventListener('change', onChange);
  return () => {
    observer.disconnect();
    media?.removeEventListener('change', onChange);
  };
}

async function loadMermaid(theme: MermaidTheme): Promise<MermaidModule['default']> {
  loaderPromise ??= import('mermaid');
  const mod = await loaderPromise;
  const mermaid = mod.default;
  const fontFamily = resolveMermaidFontFamily();
  const configKey = `${theme}\n${fontFamily}`;
  if (initializedConfig !== configKey) {
    mermaid.initialize({
      startOnLoad: false,
      securityLevel: 'strict',
      theme: theme === 'dark' ? 'dark' : 'default',
      fontFamily,
      suppressErrorRendering: true,
    });
    initializedConfig = configKey;
  }
  return mermaid;
}

function cleanupMermaidArtifacts(id: string): void {
  for (const domId of [id, `d${id}`]) {
    document.getElementById(domId)?.remove();
  }
}

export function renderMermaid(
  code: string,
  theme: MermaidTheme,
  signal?: AbortSignal,
): Promise<string> {
  const job = renderQueue.then(async () => {
    if (signal?.aborted) throw abortError();
    const mermaid = await loadMermaid(theme);
    if (signal?.aborted) throw abortError();
    const id = `pico-mermaid-${++renderSeq}`;
    try {
      const { svg } = await mermaid.render(id, code);
      if (signal?.aborted) throw abortError();
      return svg;
    } finally {
      cleanupMermaidArtifacts(id);
    }
  });
  renderQueue = job.then(
    () => undefined,
    () => undefined,
  );
  return job;
}
