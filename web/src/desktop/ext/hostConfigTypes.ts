import type { PersonalityMode } from '../model/types';

export interface FeaturesMap {
  web_search: boolean;
  hooks: boolean;
  mcp_pool: boolean;
  mcp_lazy_startup: boolean;
  lsp: boolean;
  auto_compact: boolean;
  bell: boolean;
  thinking: boolean;
  subagents: boolean;
  memories: boolean;
}

export interface ConfigLayer {
  type: string;
  path: string;
}

export interface HostConfigRead {
  workspaceRoot: string;
  hasProject: boolean;
  profile: string;
  provider: string;
  model: string;
  reasoningEffort: string;
  serviceTier: string;
  modelReasoningSummary: string;
  personality: PersonalityMode;
  modelVerbosity: string;
  sandboxMode: string;
  approvalPolicy: string;
  sandboxBackend: string;
  bwrapAvailable: boolean;
  landlockAvailable: boolean;
  landlockAbi: number;
  sandboxNetworkAccess: boolean;
  trustLevel: string;
  restricted: boolean;
  webSearch: boolean;
  autoCompactPct: number;
  autoContinue: boolean;
  maxSegments: number;
  taskTimeoutSec: number;
  taskTokenBudget: number;
  taskCostBudgetUsd: number;
  subagentAutoMode: string;
  features: FeaturesMap;
  instructionFiles: string[];
  hooksCount: number;
  requirements: Record<string, unknown> | null;
  layers: ConfigLayer[];
}

export interface HooksEvents {
  pre_tool_use: string[];
  pre_tool_matchers: string[];
  post_tool_use: string[];
  post_tool_matchers: string[];
  stop: string[];
  pre_compact: string[];
  post_compact: string[];
  session_start: string[];
  session_end: string[];
  user_prompt_submit: string[];
  subagent_start: string[];
  subagent_start_matchers: string[];
  subagent_stop: string[];
  subagent_stop_matchers: string[];
  permission_request: string[];
  permission_request_matchers: string[];
  notification: string[];
  notification_matchers: string[];
  elicitation: string[];
  elicitation_matchers: string[];
}

export interface HooksListResponse {
  enabled: boolean;
  totalCount: number;
  events: HooksEvents;
}

export interface ModelProviderGroup {
  providerId: string;
  providerName: string;
  models: string[];
}

export interface ModelItem {
  provider: string;
  model: string;
  contextWindow: number;
}

export interface ModelsListResponse {
  defaultProvider: string;
  defaultModel: string;
  providers: ModelProviderGroup[];
  models: ModelItem[];
}

export interface HostDoctorReport {
  ok: boolean;
  workspaceRoot: string;
  providerReady: boolean;
  provider: string;
  model: string;
  providerWarning: string;
  bwrapAvailable: boolean;
  landlockAvailable: boolean;
  landlockAbi: number;
  sandboxBackend: string;
  contextWindow: number;
  trustLevel: string;
  restricted: boolean;
  sandboxNetworkAccess: boolean;
  instructionFiles: number;
  skills: number;
  prompts: number;
  mcpServers: number;
  subagentDefs: number;
  execPolicyRules: number;
  hooks: number;
}