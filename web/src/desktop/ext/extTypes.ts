/**
 * Shared workbench type barrel.
 *
 * The concrete type definitions live in domain-split modules
 * (automationTypes.ts, hostConfigTypes.ts, workbenchTypes.ts) to keep each
 * file under the TS size thresholds; this barrel re-exports them so existing
 * `from './extTypes'` imports keep working unchanged.
 */

export type { PersonalityMode } from '../model/types';

export type {
  AutomationDef,
  AutomationHeartbeat,
  ReviewItem,
  RunRecord,
  SaveAutomationParams,
  SaveThreadTemplateParams,
  Schedule,
  ThreadTemplate,
  WorktreeSpec,
} from './automationTypes';

export type {
  ConfigLayer,
  FeaturesMap,
  HostConfigRead,
  HostDoctorReport,
  HooksEvents,
  HooksListResponse,
  ModelItem,
  ModelProviderGroup,
  ModelsListResponse,
} from './hostConfigTypes';

export type {
  ExecPolicyCheckResult,
  ExecPolicyRule,
  MemoryEntry,
  McpServerStatus,
  PluginInfo,
  ProactiveSuggestion,
  SaveSkillParams,
  SkillMeta,
} from './workbenchTypes';