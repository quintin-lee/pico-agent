import { beforeEach, describe, expect, it, vi } from 'vitest';

const hostRpcMock = vi.fn();
vi.mock('../sources/hostBridge', () => ({
  hostRpc: (...args: unknown[]) => hostRpcMock(...args),
}));

import { extSource, formatSkillInsertion } from '../ext/extSource';
import { DESKTOP_PREFS_KEY, loadUiPrefs, saveUiPrefs } from '../store/desktopPrefs';
import { DEFAULT_UI_PREFS } from '../store/desktopState';

describe('Phase 3 desktop extensibility', () => {
  const store = new Map<string, string>();
  const mockLocalStorage = {
    getItem: (k: string) => store.get(k) ?? null,
    setItem: (k: string, v: string) => { store.set(k, v); },
    removeItem: (k: string) => { store.delete(k); },
    clear: () => { store.clear(); },
  };

  beforeEach(() => {
    hostRpcMock.mockReset();
    store.clear();
    vi.stubGlobal('window', { localStorage: mockLocalStorage });
  });

  it('formats skill composer insertions cleanly', () => {
    expect(formatSkillInsertion({ name: 'code-reviewer' })).toBe('$code-reviewer ');
    expect(
      formatSkillInsertion({ name: 'code-reviewer', defaultPrompt: 'Review staged diff' }),
    ).toBe('$code-reviewer Review staged diff');
    expect(
      formatSkillInsertion({ name: 'code-reviewer', defaultPrompt: 'Use $code-reviewer on HEAD' }),
    ).toBe('Use $code-reviewer on HEAD');
  });

  it('persists and validates desktop UI preferences including Phase 3 fields', () => {
    expect(loadUiPrefs().showSuggestions).toBe(true);
    saveUiPrefs({
      ...DEFAULT_UI_PREFS,
      rightPanelTab: 'memories',
      turnPersonality: 'terse',
      turnWebSearch: true,
      showSuggestions: false,
    });
    const loaded = loadUiPrefs();
    expect(loaded.rightPanelTab).toBe('memories');
    expect(loaded.turnPersonality).toBe('terse');
    expect(loaded.turnWebSearch).toBe(true);
    expect(loaded.showSuggestions).toBe(false);

    window.localStorage.setItem(
      DESKTOP_PREFS_KEY,
      JSON.stringify({ rightPanelTab: 'bogus', turnPersonality: 'wild' }),
    );
    const sanitized = loadUiPrefs();
    expect(sanitized.rightPanelTab).toBe('diff');
    expect(sanitized.turnPersonality).toBeUndefined();
  });

  it('calls expected host RPC methods in extSource', async () => {
    hostRpcMock.mockResolvedValue({ skills: [] });
    await extSource.listSkills({ projectId: 'p1' });
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/skills/list', { projectId: 'p1' });

    hostRpcMock.mockResolvedValue({ ok: true, plugin: { id: 'code-reviewer' } });
    await extSource.installPlugin({ id: 'code-reviewer' });
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/plugins/install', { id: 'code-reviewer' });

    hostRpcMock.mockResolvedValue({ rules: [] });
    await extSource.addExecRule({ prefix: 'git status', action: 'allow' });
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/execPolicy/add', {
      prefix: 'git status',
      action: 'allow',
    });

    hostRpcMock.mockResolvedValue({ ok: true, id: 'm1' });
    await extSource.saveMemory({
      projectId: 'p1',
      scope: 'workspace',
      category: 'build',
      content: 'Run tests',
      pinned: true,
    });
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/memories/save', {
      projectId: 'p1',
      scope: 'workspace',
      category: 'build',
      content: 'Run tests',
      pinned: true,
    });

    hostRpcMock.mockResolvedValue({ suggestions: [] });
    await extSource.getSuggestions({ projectId: 'p1', threadId: 't1' });
    expect(hostRpcMock).toHaveBeenCalledWith('workspace/suggestions', {
      projectId: 'p1',
      threadId: 't1',
    });
  });
});
