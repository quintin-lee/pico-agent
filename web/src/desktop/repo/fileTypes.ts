/** Response shapes for the workspace/file/* host RPCs (Phase 5 Files browser). */

export type FileEntryKind = 'dir' | 'file';

export interface FileEntry {
  name: string;
  path: string;
  kind: FileEntryKind;
  size: number;
  mtimeMs: number;
}

export interface FileListResponse {
  entries: FileEntry[];
  parent: string;
  truncated: boolean;
}

export interface FileReadText {
  encoding: 'utf8';
  content: string;
  truncated: boolean;
  size: number;
}

export interface FileReadImage {
  encoding: 'base64';
  mime: string;
  content: string;
  size: number;
}

export interface FileReadUnsupported {
  encoding: 'binary-unsupported';
  size: number;
}

export type FileReadResult = FileReadText | FileReadImage | FileReadUnsupported;

/** Git status letters used by the Files tree overlay. */
export type GitStatusLetter = 'M' | 'A' | 'D' | 'R' | 'U';

/** Preview renderer categories chosen from path + read result. */
export type PreviewKind = 'code' | 'markdown' | 'image' | 'svg' | 'unsupported';