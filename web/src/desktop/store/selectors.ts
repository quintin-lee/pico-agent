import { sortThreads } from '../model/normalize';
import type { Project, Thread } from '../model/types';
import type { DesktopState } from './desktopReducer';

export interface ProjectGroup {
  project: Project;
  threads: Thread[];
}

export function selectOrderedProjects(state: DesktopState): Project[] {
  return Object.values(state.projects).sort((a, b) => {
    if (a.kind !== b.kind) return a.kind === 'local' ? -1 : 1;
    if (a.sortOrder !== b.sortOrder) return a.sortOrder - b.sortOrder;
    return b.lastOpenedAt - a.lastOpenedAt;
  });
}

export function selectFilteredProjectGroups(state: DesktopState): ProjectGroup[] {
  const q = state.searchQuery.trim().toLowerCase();
  const projects = selectOrderedProjects(state);
  const byProject = new Map<string, Thread[]>();
  for (const p of projects) byProject.set(p.id, []);

  for (const t of Object.values(state.threads)) {
    if (t.archived !== state.showArchived) continue;
    const proj = state.projects[t.projectId];
    if (!proj) continue;
    if (q) {
      const hay = `${t.title} ${t.ref.threadId} ${t.gitBranch ?? ''} ${proj.name} ${proj.path ?? ''}`.toLowerCase();
      if (!hay.includes(q)) continue;
    }
    byProject.get(proj.id)?.push(t);
  }
  return projects.map((project) => ({
    project,
    threads: sortThreads(byProject.get(project.id) ?? []),
  }));
}

export function selectActiveThread(state: DesktopState): Thread | null {
  if (!state.selectedThreadKey) return null;
  return state.threads[state.selectedThreadKey] ?? null;
}

export function hasRunningTurnInProject(state: DesktopState, projectId: string): boolean {
  return Object.values(state.threads).some(
    (t) =>
      t.projectId === projectId &&
      (t.runtime === 'running' || t.runtime === 'waiting-approval' || t.runtime === 'waiting-input'),
  );
}
