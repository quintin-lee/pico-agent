import { getToolMeta } from './toolDisplay';

export interface ShellExecInfo {
  command: string;
  exitCode?: number;
  timedOut?: boolean;
  cancelled?: boolean;
  truncated?: boolean;
  sandboxBackend?: string;
  hint?: string;
  stdout?: string;
  stderr?: string;
  /** Live streaming chunks (tool_output events) while the command runs. */
  output?: string;
}

const SHELL_TOOLS = new Set(['shell_exec', 'shell_command', 'exec_command', 'shell_start']);

/**
 * Extract shell execution details (command / exit status / stdout / stderr)
 * from a tool call for terminal-style rendering. `liveOutput` carries the
 * streaming tool_output chunks accumulated while the command runs.
 * Returns null for non-shell tools or unparsable payloads so callers can
 * fall back to raw display.
 */
export function parseShellExec(
  name: string,
  args?: string,
  result?: string,
  liveOutput?: string,
): ShellExecInfo | null {
  if (!SHELL_TOOLS.has(name)) return null;
  const parse = (raw?: string): Record<string, unknown> | null => {
    if (!raw) return null;
    const t = raw.trim();
    if (!t || t[0] !== '{') return null;
    try {
      const v = JSON.parse(t);
      return v && typeof v === 'object' && !Array.isArray(v) ? (v as Record<string, unknown>) : null;
    } catch {
      return null;
    }
  };
  const ao = parse(args);
  const command =
    (typeof ao?.command === 'string' ? (ao.command as string) : '') ||
    (typeof ao?.cmd === 'string' ? (ao.cmd as string) : '');
  const ro = parse(result);
  const exitCode = typeof ro?.exit_code === 'number' ? (ro.exit_code as number) : undefined;
  const stdout = typeof ro?.stdout === 'string' ? (ro.stdout as string) : undefined;
  const stderr = typeof ro?.stderr === 'string' ? (ro.stderr as string) : undefined;
  const hint = typeof ro?.hint === 'string' ? (ro.hint as string) : undefined;
  const sandboxBackend =
    typeof ro?.sandbox_backend === 'string' ? (ro.sandbox_backend as string) : undefined;
  if (!command && exitCode === undefined && !stdout && !stderr && !liveOutput) return null;
  return {
    command,
    exitCode,
    timedOut: ro?.timed_out === true,
    cancelled: ro?.cancelled === true,
    truncated: ro?.truncated === true,
    sandboxBackend,
    hint,
    stdout,
    stderr,
    output: liveOutput,
  };
}

export function shellExitLabel(info: ShellExecInfo): string {
  const parts: string[] = [];
  if (info.cancelled) parts.push('cancelled');
  else if (info.timedOut) parts.push('timed out');
  else if (info.exitCode !== undefined) parts.push(info.exitCode === 0 ? 'exit 0' : `exit ${info.exitCode}`);
  if (info.truncated) parts.push('truncated');
  return parts.join(', ');
}

export function shellVerb(name: string): string {
  return getToolMeta(name).verb;
}