/**
 * Client-side 5-field cron expression validation shared by the cloud
 * automations form (pre-submit check mirroring the server's schedule rules
 * in cloud_automation_controller.c). Scheduling itself is server-owned;
 * this helper only validates expressions in the UI.
 */

/** Standard 5-field cron (minute hour dom month dow, `*`, lists, ranges, steps). */
const CRON_FIELD = /^(\*|\d+(-\d+)?)(\/(\d+))?(,(\*|\d+(-\d+)?)(\/\d+)?)*$/;

export function cronExprValid(expr: string): boolean {
  const fields = expr.trim().split(/\s+/);
  if (fields.length !== 5) return false;
  return fields.every((f) => CRON_FIELD.test(f));
}