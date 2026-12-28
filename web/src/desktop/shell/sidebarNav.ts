import type { DesktopView } from '../store/desktopState';

/**
 * Sidebar footer navigation entries. Keeping the table here means adding a
 * view never touches the sidebar component's render logic (file-size budget
 * and single-responsibility).
 */
export interface SidebarNavEntry {
  view: DesktopView;
  /** Static label, or a function for labels with live connection status. */
  label: (localStatus?: string, remoteStatus?: string) => string;
}

export const SIDEBAR_NAV: SidebarNavEntry[] = [
  { view: 'skills', label: () => 'Skills & Plugins' },
  { view: 'automations', label: () => 'Automations' },
  { view: 'automation-inbox', label: () => 'Inbox' },
  { view: 'board', label: () => 'Board' },
  { view: 'remote-automations', label: () => 'Cloud runs' },
  { view: 'connections', label: (local, remote) => `Connections (${local}/${remote})` },
  { view: 'settings', label: () => 'Settings' },
];