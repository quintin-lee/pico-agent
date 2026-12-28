export interface Envelope<T> {
  code: number;
  message: string;
  error_key?: string;
  data: T;
}

export interface Paginated<T> {
  list: T[];
  total: number;
  page: number;
  page_size: number;
}

export interface TokenResponse {
  token: string;
  expires_in: number;
  refresh_token?: string;
  refresh_expires_in?: number;
  device_session_id?: number;
  require_2fa?: boolean;
  temp_token?: string;
}

export interface UserProfile {
  id: number;
  username: string;
  role: string;
  is_admin: boolean;
  totp_enabled: boolean;
  oauth_provider: string;
  created_at: string;
}

export interface Session {
  id: number;
  user_id: number;
  title: string;
  model: string;
  provider: string;
  created_at: string;
  updated_at: string;
}

export interface ToolCallRecord {
  id: string;
  name: string;
  arguments: string;
  result?: string;
  output?: string;
  diff?: string;
  diffPath?: string;
  status?: 'running' | 'done';
}

export interface RunnerInfo {
  runner_id: string;
  name: string;
  hostname: string;
  os: string;
  workspace_root: string;
  sandbox_mode: string;
  approval_policy: string;
  online: boolean;
  last_seen_at: number;
}

export interface MemoryRefItem {
  id?: number;
  kind?: string;
  title?: string;
  memory_key?: string;
  pinned?: boolean;
  match_mode?: string;
  stale?: boolean;
  content?: string;
  summary?: string;
  category?: string;
  score?: number;
}

export interface MessageStats {
  finish_reason?: string;
  prompt_tokens?: number;
  completion_tokens?: number;
  total_tokens?: number;
  cost_usd?: number;
  elapsed_ms?: number;
  iterations?: number;
  tool_calls?: number;
}

export interface Message {
  id: number;
  session_id: number;
  role: 'user' | 'assistant';
  content: string;
  thinking_content?: string;
  tool_calls?: string;
  memory_refs?: string;
  model?: string;
  created_at: string;
  /** Client-only fields for stable React keys and parsed metadata. */
  _clientKey?: string;
  _toolCalls?: ToolCallRecord[];
  _memoryRefs?: MemoryRefItem[];
  _stats?: MessageStats;
  _streaming?: boolean;
}

export interface DeviceSession {
  id: number;
  device_id: string;
  device_name: string;
  last_used_at: number;
  created_at: number;
}

export interface ProviderModels {
  provider_id: string;
  provider_name: string;
  models: string[];
}

export interface AiProviderConfig {
  id: string;
  name: string;
  driver?: string;
  base_url: string;
  has_api_key?: boolean;
  api_key?: string;
  models: string[];
  price_input?: number;
  price_output?: number;
}

export interface AiSettings {
  providers: AiProviderConfig[];
  default_provider: string;
  default_model: string;
  context_size: number;
  system_prompt: string;
  privacy_mode: string;
  effective_privacy_mode?: string;
}

export interface TestConnectionResult {
  success: boolean;
  latency_ms: number;
  message: string;
}

export interface ChatStreamEvent {
  event?: string;
  data: string;
}

/** One cloud-automation run lifecycle event from the SSE stream. */
export interface CloudAutomationEvent {
  /** "run/started" | "run/finished" | "run/failed" */
  event: string;
  automation_id: string;
  session_id?: number | null;
  error?: string | null;
  started_at?: number;
  finished_at?: number;
}

export type SyncStatus = 'idle' | 'syncing' | 'synced' | 'offline';
