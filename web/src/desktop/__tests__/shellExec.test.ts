import { describe, expect, it } from 'vitest';
import { parseShellExec, shellExitLabel } from '../../utils/shellExec';

describe('parseShellExec', () => {
  it('extracts command, exit status and streams from a shell_exec result', () => {
    const info = parseShellExec(
      'shell_exec',
      '{"command":"make test","workdir":"/ws"}',
      '{"exit_code":0,"stdout":"all good\\n","stderr":"","truncated":false,"sandbox_backend":"bwrap"}',
    );
    expect(info).not.toBeNull();
    expect(info!.command).toBe('make test');
    expect(info!.exitCode).toBe(0);
    expect(info!.stdout).toBe('all good\n');
    expect(info!.truncated).toBe(false);
    expect(info!.sandboxBackend).toBe('bwrap');
    expect(shellExitLabel(info!)).toBe('exit 0');
  });

  it('flags failures, timeouts, cancellation and truncation', () => {
    const fail = parseShellExec(
      'shell_command',
      '{"cmd":"rm -rf /"}',
      '{"exit_code":127,"stdout":"","stderr":"not found"}',
    );
    expect(fail!.exitCode).toBe(127);
    expect(fail!.stderr).toBe('not found');
    expect(shellExitLabel(fail!)).toBe('exit 127');

    const timeout = parseShellExec('shell_exec', '{"command":"sleep 999"}', '{"exit_code":-1,"timed_out":true}');
    expect(timeout!.timedOut).toBe(true);
    expect(shellExitLabel(timeout!)).toBe('timed out');

    const cancelled = parseShellExec('shell_exec', '{}', '{"exit_code":130,"cancelled":true}');
    expect(shellExitLabel(cancelled!)).toBe('cancelled');

    const truncated = parseShellExec('shell_exec', '{}', '{"exit_code":0,"truncated":true,"stdout":"head"}');
    expect(shellExitLabel(truncated!)).toBe('exit 0, truncated');
  });

  it('falls back to the cmd alias and keeps live streaming output', () => {
    const info = parseShellExec('shell_exec', '{"cmd":"ls -la"}', undefined, 'total 0\n');
    expect(info!.command).toBe('ls -la');
    expect(info!.output).toBe('total 0\n');
  });

  it('returns null for non-shell tools and unparsable payloads', () => {
    expect(parseShellExec('read_file', '{"path":"a.c"}', '{"content":"x"}')).toBeNull();
    expect(parseShellExec('shell_exec', 'not json', 'also not json')).toBeNull();
    expect(parseShellExec('shell_exec', '{}', '')).toBeNull();
  });

  it('survives malformed result JSON without throwing', () => {
    const info = parseShellExec('shell_exec', '{"command":"echo hi"}', '{broken');
    expect(info!.command).toBe('echo hi');
    expect(info!.exitCode).toBeUndefined();
    expect(shellExitLabel(info!)).toBe('');
  });
});