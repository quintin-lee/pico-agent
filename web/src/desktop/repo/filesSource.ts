import type { RepoTarget } from './repoSource';
import { hostRpc } from '../sources/hostBridge';
import type {
  FileEntry,
  FileListResponse,
  FileReadResult,
  GitStatusLetter,
} from './fileTypes';

/** Thin wrappers over the workspace/file/* host RPCs with response-shape
 * checks, mirroring the repoSource.ts style. */

function isEntry(v: unknown): v is FileEntry {
  if (typeof v !== 'object' || v === null) return false;
  const o = v as Record<string, unknown>;
  return (
    typeof o.name === 'string' &&
    typeof o.path === 'string' &&
    (o.kind === 'dir' || o.kind === 'file') &&
    typeof o.size === 'number'
  );
}

export const filesSource = {
  async listFiles(target: RepoTarget, path = ''): Promise<FileListResponse> {
    const res = await hostRpc<Record<string, unknown>>('workspace/file/list', {
      ...target,
      path,
    });
    const raw = Array.isArray(res.entries) ? res.entries : [];
    const entries = raw.filter(isEntry);
    return {
      entries,
      parent: typeof res.parent === 'string' ? res.parent : '',
      truncated: Boolean(res.truncated),
    };
  },

  async readFile(target: RepoTarget, path: string): Promise<FileReadResult> {
    const res = await hostRpc<Record<string, unknown>>('workspace/file/read', {
      ...target,
      path,
    });
    const encoding = res.encoding;
    const size = typeof res.size === 'number' ? res.size : 0;
    if (encoding === 'utf8' && typeof res.content === 'string') {
      return {
        encoding: 'utf8',
        content: res.content,
        truncated: Boolean(res.truncated),
        size,
      };
    }
    if (encoding === 'base64' && typeof res.content === 'string') {
      return {
        encoding: 'base64',
        mime: typeof res.mime === 'string' ? res.mime : 'application/octet-stream',
        content: res.content,
        size,
      };
    }
    return { encoding: 'binary-unsupported', size };
  },
};

/**
 * Build a workspace-relative `path -> status` map from `git status --porcelain`
 * style lines. XY two-letter codes: first letter = index status, second =
 * worktree status; renames (`R`) map both old and new paths. Pure function so
 * it is unit-testable without a host.
 */
export function buildGitStatusMap(statusText: string): Map<string, GitStatusLetter> {
  const map = new Map<string, GitStatusLetter>();
  const apply = (p: string, letter: GitStatusLetter) => {
    if (!p) return;
    const prev = map.get(p);
    // Worktree changes win over index-only changes for the badge.
    if (prev === 'M' && letter === 'A') return;
    map.set(p, letter);
  };
  for (const rawLine of statusText.split('\n')) {
    const line = rawLine.replace(/\r$/, '');
    if (line.length < 4) continue;
    const x = line[0];
    const y = line[1];
    if (x === ' ' && y === ' ') continue;
    let rest = line.slice(3);
    if (x === 'R' || y === 'R') {
      const arrow = rest.indexOf(' -> ');
      if (arrow >= 0) {
        const newPath = rest.slice(arrow + 4).trim().replace(/^"|"$/g, '');
        apply(newPath, 'R');
        rest = rest.slice(0, arrow).replace(/^"|"$/g, '');
      }
    } else {
      rest = rest.replace(/^"|"$/g, '');
    }
    if (y !== ' ' && y !== '?') apply(rest, y === 'M' ? 'M' : (y as GitStatusLetter));
    else if (y === '?') apply(rest, 'U');
    else if (x !== ' ') apply(rest, x === 'A' ? 'A' : (x as GitStatusLetter));
  }
  return map;
}

/** Pick the preview renderer category for a file path + read result. */
export function classifyPreview(
  path: string,
  result: FileReadResult,
): 'code' | 'markdown' | 'image' | 'svg' | 'unsupported' {
  if (result.encoding === 'base64') return 'image';
  if (result.encoding === 'binary-unsupported') return 'unsupported';
  const lower = path.toLowerCase();
  if (lower.endsWith('.svg')) return 'svg';
  if (lower.endsWith('.md') || lower.endsWith('.markdown')) return 'markdown';
  return 'code';
}

export interface VisibleFileRow {
  entry: FileEntry;
  depth: number;
  expanded?: boolean;
}

/**
 * Flatten loaded file-tree nodes for rendering with root and recursive
 * descendant filtering. Empty filters return all loaded visible nodes.
 */
export function buildVisibleTreeRows(
  rootEntries: FileEntry[] | null,
  children: Record<string, FileEntry[]>,
  expanded: Record<string, boolean>,
  filter: string,
): VisibleFileRow[] {
  if (!rootEntries) return [];
  const q = filter.trim().toLowerCase();
  const sortEntries = (list: FileEntry[]) =>
    [...list].sort((a, b) => {
      if (a.kind !== b.kind) return a.kind === 'dir' ? -1 : 1;
      return a.name.toLowerCase().localeCompare(b.name.toLowerCase());
    });
  const matchesSelf = (e: FileEntry) =>
    e.path.toLowerCase().includes(q) || e.name.toLowerCase().includes(q);
  const descendantCache = new Map<string, boolean>();
  const hasMatchingDescendant = (dirPath: string): boolean => {
    const cached = descendantCache.get(dirPath);
    if (cached !== undefined) return cached;
    const kids = children[dirPath];
    if (!kids || kids.length === 0) {
      descendantCache.set(dirPath, false);
      return false;
    }
    const found = kids.some(
      (k) => matchesSelf(k) || (k.kind === 'dir' && hasMatchingDescendant(k.path)),
    );
    descendantCache.set(dirPath, found);
    return found;
  };
  const out: VisibleFileRow[] = [];
  const walk = (entries: FileEntry[], depth: number) => {
    for (const e of sortEntries(entries)) {
      if (q && !matchesSelf(e) && !(e.kind === 'dir' && hasMatchingDescendant(e.path))) {
        continue;
      }
      const isDir = e.kind === 'dir';
      const isOpen = isDir ? Boolean(expanded[e.path]) : undefined;
      out.push({ entry: e, depth, expanded: isOpen });
      if (isDir && isOpen && children[e.path]) {
        walk(children[e.path], depth + 1);
      }
    }
  };
  walk(rootEntries, 0);
  return out;
}