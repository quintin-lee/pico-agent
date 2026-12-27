/**
 * @file thread_host_plugins_builtin.c
 * @brief Builtin plugin metadata table (split out of thread_host_plugins.c to
 *        keep the runtime module small). Skill bodies are materialized to
 *        <pico_home>/skills/<name>/SKILL.md by sync_plugin_skills.
 */

#include "cli/app_server/host/thread_host_plugins_builtin_priv.h"

#include <stddef.h>

const th_builtin_plugin_t k_builtin_plugins[] = {
    {"code-reviewer", "Code Reviewer", "1.0.0", "quality",
     "Structured diff and PR review checklist covering correctness, concurrency, security, and tests.",
     "pico-agent", "code-reviewer",
     "---\nname: code-reviewer\ndescription: Structured diff and PR code review checklist\n---\n\n"
     "# Code Reviewer\n\nReview changes systematically:\n"
     "1. Correctness & edge cases (null, empty, bounds, error paths).\n"
     "2. Concurrency & lifecycle (locks, cancellation, cleanup on error).\n"
     "3. Security boundaries (path traversal, injection, auth/trust, sandbox).\n"
     "4. Contract compatibility (RPC/API schemas, frontend types, migrations).\n"
     "5. Test coverage and concise, actionable findings with file/line refs.\n"},
    {"test-architect", "Test Architect", "1.0.0", "quality",
     "Design focused unit, E2E, and negative-path regression tests for code changes.",
     "pico-agent", "test-architect",
     "---\nname: test-architect\ndescription: Design unit, E2E, and negative-path tests\n---\n\n"
     "# Test Architect\n\nWhen designing tests:\n"
     "1. Cover the happy path, boundary values, and explicit rejection/error cases.\n"
     "2. Keep fixtures deterministic and isolated in temp directories.\n"
     "3. Verify cleanup, memory safety, and idempotency on repeated runs.\n"
     "4. Assert observable outputs and protocol contracts rather than internals.\n"},
    {"git-workflow", "Git Workflow", "1.0.0", "git",
     "Worktree isolation, atomic Conventional Commits, and clean pull request summaries.",
     "pico-agent", "git-workflow",
     "---\nname: git-workflow\ndescription: Worktree hygiene, atomic commits, and PR workflow\n---\n\n"
     "# Git Workflow\n\n1. Isolate parallel features or risky refactors in managed worktrees.\n"
     "2. Keep commits atomic and scoped with clear Conventional Commit titles.\n"
     "3. Inspect `git diff --staged` before committing; never stage secrets or build artifacts.\n"
     "4. Summarize why, key changes, and exact verification run in PR descriptions.\n"},
    {"security-auditor", "Security Auditor", "1.0.0", "quality",
     "Audit C, TypeScript, and Rust code for memory safety, injection, auth, and sandbox risks.",
     "pico-agent", "security-auditor",
     "---\nname: security-auditor\ndescription: Memory, injection, auth, and sandbox security audit\n---\n\n"
     "# Security Auditor\n\nCheck every boundary:\n"
     "1. Validate paths (realpath, symlink checks, traversal prevention).\n"
     "2. Avoid shell interpolation; use argv arrays and strict allowlists.\n"
     "3. Check auth/trust enforcement, least privilege, and secret redaction.\n"
     "4. Audit C memory ownership, integer overflow, bounds checks, and race conditions.\n"},
    {"docs-writer", "Docs Writer", "1.0.0", "docs",
     "Write concise, accurate README, architecture, and API docs grounded in the codebase.",
     "pico-agent", "docs-writer",
     "---\nname: docs-writer\ndescription: Concise README, architecture, and API documentation\n---\n\n"
     "# Docs Writer\n\n1. Ground every command, path, and API signature in real code.\n"
     "2. Lead with quick start and architecture overview before edge-case details.\n"
     "3. Keep sections scannable with tables and concrete examples.\n"
     "4. Update existing docs in place instead of creating redundant files.\n"},
    {"mcp-builder", "MCP Builder", "1.0.0", "mcp",
     "Scaffold, configure, and smoke-test local stdio or HTTP MCP servers.",
     "pico-agent", "mcp-builder",
     "---\nname: mcp-builder\ndescription: Scaffold and verify local stdio/HTTP MCP servers\n---\n\n"
     "# MCP Builder\n\n1. Define minimal, typed tool schemas with strict input validation.\n"
     "2. Keep stdio stdout strictly JSON-RPC; log diagnostics to stderr.\n"
     "3. Bound timeouts and payload sizes; return structured errors.\n"
     "4. Register in pico-agent MCP settings and verify connectivity with Test.\n"},
    {NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL},
};
