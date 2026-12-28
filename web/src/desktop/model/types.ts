export type ThreadRuntime =
  | 'idle'
  | 'running'
  | 'waiting-approval'
  | 'waiting-input'
  | 'error';

export type SandboxMode = 'read-only' | 'workspace-write' | 'danger-full-access';
export type ApprovalPolicy = 'untrusted' | 'on-request' | 'on-failure' | 'never';

export interface ConnectionCapabilities {
  threads: boolean;
  files: boolean;
  worktrees: boolean;
  skills: boolean;
  automations: boolean;
  steer: boolean;
  fork: boolean;
  userInput: boolean;
  approval: boolean;
  localImage: boolean;
}

export interface Connection {
  id: string;
  kind: 'local' | 'remote-serve' | 'remote-host';
  label: string;
  endpoint?: string;
  status: 'connecting' | 'ready' | 'offline' | 'auth-required';
  capabilities: ConnectionCapabilities;
}

export interface Project {
  id: string;
  connectionId: string;
  kind: 'local' | 'remote-serve';
  name: string;
  path?: string;
  addedAt: number;
  lastOpenedAt: number;
  sortOrder: number;
}

export interface ThreadRef {
  connectionId: string;
  threadId: string;
}

export interface Thread {
  ref: ThreadRef;
  projectId: string;
  cwd?: string;
  worktreePath?: string;
  title: string;
  preview?: string;
  createdAt: number;
  updatedAt: number;
  gitBranch?: string;
  gitCommit?: string;
  forkedFrom?: string;
  model?: string;
  provider?: string;
  sandboxMode?: SandboxMode;
  approvalPolicy?: ApprovalPolicy;
  pinned: boolean;
  sectionId?: string | null;
  archived: boolean;
  lastViewedAt?: number;
  runtime: ThreadRuntime;
  messageCount?: number;
  totalTokens?: number;
}

export interface Section {
  id: string;
  name: string;
  appearance?: { color?: string | null; icon?: string | null } | null;
  sortOrder?: number;
}

export interface ThreadEntry {
  connectionId: string;
  threadId: string;
  pinned: boolean;
  sectionId?: string | null;
  archived: boolean;
  lastViewedAt?: number;
  sortOrder: number;
  sandboxMode?: SandboxMode;
  approvalPolicy?: ApprovalPolicy;
}

export interface ThreadToolCall {
  id: string;
  name: string;
  arguments: string;
  result?: string;
  /** Live streaming output chunks while a shell/background tool runs. */
  output?: string;
  status: 'running' | 'done' | 'error';
}

export interface ThreadMessage {
  id: string;
  role: 'user' | 'assistant' | 'system' | 'tool';
  content: string;
  thinkingContent?: string;
  toolCalls?: ThreadToolCall[];
  model?: string;
  createdAt?: number;
  streaming?: boolean;
}

export interface PendingApproval {
  threadKey: string;
  threadId: string;
  turnId?: string;
  request_id: string;
  tool_name: string;
  summary: string;
  command?: string;
  path?: string;
  reason?: string;
  diff_preview?: string;
}

export interface PendingUserInputQuestion {
  id: string;
  header?: string;
  question: string;
  options?: Array<{ label: string; description?: string }>;
}

export interface PendingUserInput {
  threadKey: string;
  threadId: string;
  turnId?: string;
  request_id: string;
  questions: PendingUserInputQuestion[];
}

export interface PendingElicitation {
  threadKey: string;
  threadId: string;
  turnId?: string;
  request_id: string;
  serverName: string;
  message?: string;
  requestedSchema?: Record<string, unknown>;
}

export type PersonalityMode = 'pragmatic' | 'friendly' | 'terse';

export interface TurnStartOptions {
  model?: string;
  provider?: string;
  reasoningEffort?: string;
  personality?: PersonalityMode;
  webSearch?: boolean;
}

export type TurnInputPart =
  | { type: 'text'; text: string }
  | { type: 'localImage'; path: string };

export interface ThreadSource {
  readonly connectionId: string;
  readonly kind: Connection['kind'];
  readonly capabilities: ConnectionCapabilities;
  listThreads(params?: { projectId?: string; searchTerm?: string; archived?: boolean }): Promise<Thread[]>;
  readThread(threadId: string): Promise<{ thread: Thread; messages: ThreadMessage[] }>;
  startThread(params: { projectId?: string; cwd?: string; title?: string }): Promise<Thread>;
  renameThread(threadId: string, name: string): Promise<void>;
  deleteThread(threadId: string): Promise<void>;
  sendTurn(
    threadId: string,
    input: TurnInputPart[],
    opts?: TurnStartOptions,
  ): Promise<void>;
  cancelTurn(threadId: string): Promise<void>;
  respondApproval?(
    threadId: string,
    requestId: string,
    decision: 'deny' | 'allow_once' | 'allow_session',
    feedback?: string,
  ): Promise<void>;
}
