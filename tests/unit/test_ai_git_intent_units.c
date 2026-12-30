/**
 * @file test_ai_git_intent_units.c
 * @brief Unit tests for the pure git mutation intent classifier.
 */
#include "services/ai/coding/context/coding_git_intent.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
expect(const char* command, coding_git_intent_t want)
{
    coding_git_intent_t got = coding_git_intent_classify(command);
    if (got != want) {
        fprintf(stderr, "command `%s`: got %d want %d\n", command ? command : "<null>", (int)got, (int)want);
    }
    assert(got == want);
}

int
main(void)
{
    /* Remote mutations. */
    expect("git push origin main", CODING_GIT_INTENT_REMOTE);
    expect("git pull --rebase", CODING_GIT_INTENT_REMOTE);
    expect("git fetch --all --prune", CODING_GIT_INTENT_REMOTE);
    expect("git clone https://example.com/a.git", CODING_GIT_INTENT_REMOTE);
    expect("git remote update", CODING_GIT_INTENT_REMOTE);
    expect("git submodule update --init", CODING_GIT_INTENT_REMOTE);
    expect("git ls-remote origin", CODING_GIT_INTENT_REMOTE);
    expect("sudo git fetch", CODING_GIT_INTENT_REMOTE);
    expect("env FOO=1 /usr/bin/git -C /repo push", CODING_GIT_INTENT_REMOTE);
    expect("nice -n 5 git.exe push", CODING_GIT_INTENT_REMOTE);

    /* Ref updates. */
    expect("git commit -m 'feat: x'", CODING_GIT_INTENT_REFS);
    expect("git rebase origin/beta", CODING_GIT_INTENT_REFS);
    expect("git merge --no-ff feature", CODING_GIT_INTENT_REFS);
    expect("git reset --hard HEAD~1", CODING_GIT_INTENT_REFS);
    expect("git cherry-pick abc123", CODING_GIT_INTENT_REFS);
    expect("git revert abc123", CODING_GIT_INTENT_REFS);
    expect("git checkout -b new-branch", CODING_GIT_INTENT_REFS);
    expect("git switch main", CODING_GIT_INTENT_REFS);
    expect("git tag v1.0.0", CODING_GIT_INTENT_REFS);
    expect("git -c user.name=x commit -am fix", CODING_GIT_INTENT_REFS);
    expect("cd /repo && git COMMIT -am fix", CODING_GIT_INTENT_REFS);

    /* Worktree/index changes. */
    expect("git add -A", CODING_GIT_INTENT_WORKTREE_OR_INDEX);
    expect("git add .", CODING_GIT_INTENT_WORKTREE_OR_INDEX);
    expect("git stash", CODING_GIT_INTENT_WORKTREE_OR_INDEX);
    expect("git stash pop", CODING_GIT_INTENT_WORKTREE_OR_INDEX);
    expect("git rm file", CODING_GIT_INTENT_WORKTREE_OR_INDEX);
    expect("git mv a b", CODING_GIT_INTENT_WORKTREE_OR_INDEX);
    expect("git clean -fd", CODING_GIT_INTENT_WORKTREE_OR_INDEX);
    expect("git restore file.c", CODING_GIT_INTENT_WORKTREE_OR_INDEX);

    /* Read-only/unknown/empty. */
    expect("git status", CODING_GIT_INTENT_NONE);
    expect("git log --oneline", CODING_GIT_INTENT_NONE);
    expect("git diff HEAD", CODING_GIT_INTENT_NONE);
    expect("git rev-parse HEAD", CODING_GIT_INTENT_NONE);
    expect("git --version", CODING_GIT_INTENT_NONE);
    expect("ls -la", CODING_GIT_INTENT_NONE);
    expect("cargo test --workspace", CODING_GIT_INTENT_NONE);
    expect("echo 'git commit'", CODING_GIT_INTENT_NONE);
    expect("echo git", CODING_GIT_INTENT_NONE);
    expect("", CODING_GIT_INTENT_NONE);
    expect(NULL, CODING_GIT_INTENT_NONE);
    expect("git status && git diff", CODING_GIT_INTENT_NONE);

    /* Strongest intent across chained segments. */
    expect("git add -A && git commit -m x", CODING_GIT_INTENT_REFS);
    expect("git commit -m x && git push", CODING_GIT_INTENT_REMOTE);
    expect("git add . && git status", CODING_GIT_INTENT_WORKTREE_OR_INDEX);
    expect("git log; git push origin main", CODING_GIT_INTENT_REMOTE);
    expect("echo 'a; git push'; git add .", CODING_GIT_INTENT_WORKTREE_OR_INDEX);
    expect("git push | cat", CODING_GIT_INTENT_REMOTE);
    expect("git -C /repo status; git -C /repo commit -m x", CODING_GIT_INTENT_REFS);

    /* needs_fetch policy. */
    assert(coding_git_intent_needs_fetch(CODING_GIT_INTENT_REMOTE));
    assert(coding_git_intent_needs_fetch(CODING_GIT_INTENT_REFS));
    assert(!coding_git_intent_needs_fetch(CODING_GIT_INTENT_WORKTREE_OR_INDEX));
    assert(!coding_git_intent_needs_fetch(CODING_GIT_INTENT_NONE));
    assert(strcmp(coding_git_intent_name(CODING_GIT_INTENT_REMOTE), "remote") == 0);
    assert(strcmp(coding_git_intent_name(CODING_GIT_INTENT_REFS), "refs") == 0);
    assert(strcmp(coding_git_intent_name(CODING_GIT_INTENT_WORKTREE_OR_INDEX), "worktree") == 0);
    assert(strcmp(coding_git_intent_name(CODING_GIT_INTENT_NONE), "none") == 0);

    /* Shell tool call extraction and result continuation helpers. */
    coding_git_intent_pending_t pending;
    memset(&pending, 0, sizeof(pending));
    assert(coding_git_intent_shell_call("call-1",
                                        "shell_exec",
                                        "{\"command\":\"git push origin main\"}",
                                        &pending));
    assert(strcmp(pending.call_id, "call-1") == 0);
    assert(strcmp(pending.command, "git push origin main") == 0);
    assert(pending.intent == CODING_GIT_INTENT_REMOTE);

    memset(&pending, 0, sizeof(pending));
    assert(coding_git_intent_shell_call("call-2",
                                        "exec_command",
                                        "{\"cmd\":\"git add -A && git commit -m x\"}",
                                        &pending));
    assert(pending.intent == CODING_GIT_INTENT_REFS);

    assert(coding_git_intent_shell_call("call-3",
                                        "shell_start",
                                        "{\"command\":\"git status\"}",
                                        &pending) == false);
    assert(coding_git_intent_shell_call("call-4",
                                        "read_file",
                                        "{\"path\":\"git push\"}",
                                        &pending) == false);
    assert(coding_git_intent_shell_call("call-5",
                                        "shell_exec",
                                        "{not json",
                                        &pending) == false);
    assert(coding_git_intent_shell_result_related("shell_exec"));
    assert(coding_git_intent_shell_result_related("write_stdin"));
    assert(coding_git_intent_shell_result_related("shell_poll"));
    assert(!coding_git_intent_shell_result_related("read_file"));
    assert(coding_git_intent_result_running("{\"running\":true,\"output\":\"\"}"));
    assert(!coding_git_intent_result_running("{\"running\":false,\"exit_code\":0}"));
    assert(!coding_git_intent_result_running("{\"exit_code\":0}"));
    assert(!coding_git_intent_result_running(NULL));

    printf("ALL git intent unit tests PASSED\n");
    return 0;
}
