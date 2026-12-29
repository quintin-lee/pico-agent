import type { PersonalityMode } from '../model/types';

export type { PersonalityMode };

export interface SkillMeta {
  name: string;
  description: string;
  displayName: string;
  shortDescription: string;
  defaultPrompt: string;
  allowImplicitInvocation: boolean;
  path: string;
  source: 'workspace' | 'user' | string;
  editable: boolean;
}

export interface SaveSkillParams {
  name: string;
  scope: 'user' | 'workspace';
  projectId?: string;
  description?: string;
  content: string;
  displayName?: string;
  shortDescription?: string;
  defaultPrompt?: string;
  allowImplicitInvocation?: boolean;
}

export interface PluginInfo {
  id: string;
  name: string;
  version: string;
  category: string;
  description: string;
  author: string;
  source: 'builtin' | 'local';
  installed: boolean;
  enabled: boolean;
  installedAt?: number;
  skills: string[];
  sourcePath?: string;
}

export interface McpServerStatus {
  name: string;
  transport: string;
  target: string;
  enabled: boolean;
  lazyStartup: boolean;
  timeoutMs: number;
  startupState: string;
  authStatus: string;
  toolCount: number;
  resourceCount: number;
  lastError: string;
}

export interface ExecPolicyRule {
  prefix: string;
  action: 'allow' | 'prompt' | 'forbid';
  justification?: string;
}

export interface ExecPolicyCheckResult {
  command: string;
  decision: 'allow' | 'prompt' | 'forbid';
  needsApproval: boolean;
  matchedRule: string;
  safeReadonly: boolean;
  dangerous: boolean;
  chained: boolean;
  prefixKey: string;
  reason: string;
  justification: string;
}

export interface MemoryEntry {
  id: string;
  scope: 'workspace' | 'global';
  workspaceRoot: string;
  category: string;
  content: string;
  pinned: boolean;
  createdAt: number;
  updatedAt: number;
}

export interface ProactiveSuggestion {
  id: string;
  kind: 'action' | 'prompt' | 'skill';
  title: string;
  subtitle: string;
  action?: string;
  prompt?: string;
  skillName?: string;
}