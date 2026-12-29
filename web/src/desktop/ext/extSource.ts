import { automationSource } from './automationSource';
import { mcpSource } from './mcpSource';
import { workbenchSource } from './workbenchSource';

/**
 * Unified host-RPC facade for the desktop workbench.
 *
 * The concrete wrappers live in domain-split modules (workbenchSource.ts for
 * skills/plugins/config/exec-policy/memories/suggestions, mcpSource.ts for
 * MCP servers, automationSource.ts for the Phase 4 automation surface) to
 * keep each file under the TS size thresholds; this barrel composes them
 * behind the historical `extSource` import so consumers are unchanged.
 */
export const extSource = {
  ...workbenchSource,
  ...mcpSource,
  ...automationSource,
};

export function formatSkillInsertion(skill: { name: string; defaultPrompt?: string }): string {
  const prompt = skill.defaultPrompt?.trim();
  if (prompt) return prompt.includes(`$${skill.name}`) ? prompt : `$${skill.name} ${prompt}`;
  return `$${skill.name} `;
}