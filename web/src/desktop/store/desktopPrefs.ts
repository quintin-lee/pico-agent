import { DEFAULT_UI_PREFS, type DesktopUiPrefs, type RightPanelTab } from './desktopState';

export const DESKTOP_PREFS_KEY = 'pico-desktop-ui-prefs-v1';

const VALID_RIGHT_TABS = new Set<RightPanelTab>([
  'diff',
  'worktrees',
  'checkpoints',
  'prs',
  'memories',
  'info',
]);

const VALID_PERSONALITIES = new Set(['pragmatic', 'friendly', 'terse']);

export function loadUiPrefs(): DesktopUiPrefs {
  try {
    const raw = window.localStorage.getItem(DESKTOP_PREFS_KEY);
    if (!raw) return DEFAULT_UI_PREFS;
    const parsed = JSON.parse(raw) as Partial<DesktopUiPrefs>;
    const tab =
      parsed.rightPanelTab && VALID_RIGHT_TABS.has(parsed.rightPanelTab)
        ? parsed.rightPanelTab
        : DEFAULT_UI_PREFS.rightPanelTab;
    const personality =
      parsed.turnPersonality && VALID_PERSONALITIES.has(parsed.turnPersonality)
        ? parsed.turnPersonality
        : undefined;
    return {
      sidebarWidth:
        typeof parsed.sidebarWidth === 'number'
          ? parsed.sidebarWidth
          : DEFAULT_UI_PREFS.sidebarWidth,
      sidebarCollapsed: Boolean(parsed.sidebarCollapsed),
      rightPanelOpen: parsed.rightPanelOpen !== undefined ? Boolean(parsed.rightPanelOpen) : true,
      rightPanelWidth:
        typeof parsed.rightPanelWidth === 'number'
          ? parsed.rightPanelWidth
          : DEFAULT_UI_PREFS.rightPanelWidth,
      rightPanelTab: tab,
      terminalOpen: Boolean(parsed.terminalOpen),
      preferredEditor:
        typeof parsed.preferredEditor === 'string' ? parsed.preferredEditor : undefined,
      turnPersonality: personality,
      turnWebSearch:
        typeof parsed.turnWebSearch === 'boolean' ? parsed.turnWebSearch : undefined,
      turnModel: typeof parsed.turnModel === 'string' ? parsed.turnModel : undefined,
      turnProvider: typeof parsed.turnProvider === 'string' ? parsed.turnProvider : undefined,
      turnEffort:
        typeof parsed.turnEffort === 'string' && parsed.turnEffort ? parsed.turnEffort : undefined,
      showSuggestions:
        typeof parsed.showSuggestions === 'boolean' ? parsed.showSuggestions : true,
      lastProjectId: typeof parsed.lastProjectId === 'string' ? parsed.lastProjectId : undefined,
      lastThreadKey: typeof parsed.lastThreadKey === 'string' ? parsed.lastThreadKey : undefined,
    };
  } catch {
    return DEFAULT_UI_PREFS;
  }
}

export function saveUiPrefs(prefs: DesktopUiPrefs): void {
  try {
    window.localStorage.setItem(DESKTOP_PREFS_KEY, JSON.stringify(prefs));
  } catch {
    // ignore storage errors
  }
}
