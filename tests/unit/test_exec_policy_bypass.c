/**
 * @file test_exec_policy_bypass.c
 * @brief Deep security tests for the ExecPolicy command-matching engine:
 *        shell-wrapper unwrapping bypass attempts (the --rcfile class of
 *        bugs), command substitution smuggling, chaining/normalization
 *        hardening, and multi-rule precedence. These exercise the exact
 *        attack shapes a hostile or prompt-injected model would use to slip
 *        a forbidden command past a prefix_rule.
 */
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/sandbox/coding_sandbox_exec_policy_priv.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static void
set_rule(const char* prefix, ai_exec_rule_action_t action)
{
    ai_exec_policy_rule_t rules[1];
    memset(rules, 0, sizeof(rules));
    snprintf(rules[0].prefix, sizeof(rules[0].prefix), "%s", prefix);
    rules[0].action = action;
    coding_exec_policy_set_rules(rules, 1);
}

static ai_exec_rule_action_t
match(const char* cmd)
{
    return coding_exec_policy_match_rule(cmd);
}

/* ---- shell-wrapper unwrapping bypasses ---- */

static void
test_wrapper_unwrapping(void)
{
    char inner[2048];
    bool was_shell_c = false;

    /* Plain and benign wrapper forms must unwrap. */
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "bash -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);

    assert(coding_exec_policy_unwrap_shell_wrapper(
        "bash --noprofile --norc -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);

    assert(coding_exec_policy_unwrap_shell_wrapper(
        "sh --login -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);

    /* Regression: --rcfile takes a separate value; the value must be
     * consumed, never mistaken for the -c script (bypass class found by
     * the 2026-12-29 security audit). */
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "bash --rcfile /dev/null -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);

    assert(coding_exec_policy_unwrap_shell_wrapper(
        "bash --rcfile=/tmp/evil.rc -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);

    /* zsh --rcs / init-file style variants behave the same. */
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "zsh --rcfile /dev/null -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);

    /* Regression: `env -S <payload>` re-splits its payload like a shell, so
     * the payload IS the command; it must never be mistaken for the command
     * name (bypass class found by the 2026-12-29 security audit). */
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "env -S 'rm /tmp/x'", inner, sizeof(inner), &was_shell_c));
    assert(strcmp(inner, "rm /tmp/x") == 0);
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "env -S bash -c 'rm /tmp/x'", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "env --split-string='rm /tmp/x' true", inner, sizeof(inner), &was_shell_c));
    assert(strcmp(inner, "rm /tmp/x  true") == 0);

    /* Complements to the 2026-12-29 audit follow-up: the attached `-S=`
     * inline form and the `--split-string=<payload>` long-option form must
     * take the same unwrap path as the separated `-S <payload>` form. */
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "env -S='rm /tmp/x'", inner, sizeof(inner), &was_shell_c));
    assert(strcmp(inner, "rm /tmp/x") == 0);
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "env --split-string='rm /tmp/x'", inner, sizeof(inner), &was_shell_c));
    assert(strcmp(inner, "rm /tmp/x") == 0);

    /* Regression: shell `-o`/`-O`/`-a` options carry attached or separate
     * values (`-o pipefail`, `-O shopt_override=on`, `-a name=val`); the
     * value must be consumed, never mistaken for the -c script, and the -c
     * detection must not fire on a cluster that merely contains 'o'. */
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "bash -o pipefail -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "bash -O shopt_override=on -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "bash -o functrace -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "sh -o pipefail -c 'rm /tmp/x'", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);
    /* Attached short-option value (`-opipefail`) is consumed by the cluster,
     * not mistaken for the -c script. */
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "bash -opipefail -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);
    /* `-a name=val` carries an attached value; the option must not consume
     * the following token (which is the -c flag here). */
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "bash -a name=val -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);
    /* Unrecognized short options abort value-consumption mid-cluster but
     * still reach -c, so the real script is unwrapped (the previous
     * abort-on-unknown behavior would otherwise leave the value token as
     * the would-be script). */
    assert(coding_exec_policy_unwrap_shell_wrapper(
        "bash -Qx -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
    assert(was_shell_c && strcmp(inner, "rm /tmp/x") == 0);
    /* Unknown short options with no following -c fail closed: the raw
     * segment keeps its outer shape for the deny rules. */
    assert(!coding_exec_policy_unwrap_shell_wrapper(
        "bash -Q /tmp/script.sh", inner, sizeof(inner), &was_shell_c));

    /* Non -c shell invocations are never unwrapped (no script to inspect). */
    assert(!coding_exec_policy_unwrap_shell_wrapper(
        "bash /tmp/script.sh", inner, sizeof(inner), &was_shell_c));

    /* Unknown long options fail closed: no unwrapping, so the raw segment
     * keeps its outer shape for the deny rules. */
    assert(!coding_exec_policy_unwrap_shell_wrapper(
        "bash --some-new-flag -c \"rm /tmp/x\"", inner, sizeof(inner), &was_shell_c));
}

/* ---- end-to-end rule matching: forbidden commands must not slip through ---- */

static void
test_forbidden_not_bypassable(void)
{
    set_rule("rm", AI_EXEC_RULE_FORBID);

    /* Direct and normalized forms. */
    assert(match("rm /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("/bin/rm /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("'rm' /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("\"rm\" /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("r\\m /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("FOO=1 rm /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("(rm /tmp/x)") == AI_EXEC_RULE_FORBID);

    /* Chaining and redirection separators. */
    assert(match("ls && rm /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("rm /tmp/x || true") == AI_EXEC_RULE_FORBID);
    assert(match("ls ; rm /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("ls\nrm /tmp/x") == AI_EXEC_RULE_FORBID);

    /* Command substitution smuggling ($(...) and backticks). */
    assert(match("echo $(rm /tmp/x)") == AI_EXEC_RULE_FORBID);
    assert(match("echo `rm /tmp/x`") == AI_EXEC_RULE_FORBID);
    assert(match("printf %s \"$(rm /tmp/x)\"") == AI_EXEC_RULE_FORBID);

    /* Regression: bash evaluates `$(( ... ))` by recursively re-parsing the
     * body, so a nested substitution inside arithmetic must not slip past
     * (bypass class found by the 2026-12-29 security audit). */
    assert(match("echo $((x[$(rm /tmp/x)]))") == AI_EXEC_RULE_FORBID);
    assert(match("echo $(( $(rm /tmp/x) + 1 ))") == AI_EXEC_RULE_FORBID);
    assert(match("echo $((a[$(`rm /tmp/x`)]))") == AI_EXEC_RULE_FORBID);
    /* A bare arithmetic body is an expression, not a command: no false FORBID. */
    assert(match("echo $((2 + 3))") != AI_EXEC_RULE_FORBID);
    assert(match("echo $((x[1]))") != AI_EXEC_RULE_FORBID);
    /* Follow-up (2026-12-30): a nested substitution inside an arithmetic
     * array index wrapped in a double-quoted context must still resolve to
     * FORBID (the scanner must not lose quote state before the body). */
    assert(match("echo \"$((idx[$(rm /tmp/x)]))\"") == AI_EXEC_RULE_FORBID);
    /* A benign parameter-expansion expression stays non-forbidden. */
    assert(match("echo $(( ${#x} + 1 ))") != AI_EXEC_RULE_FORBID);
    /* Chained wrappers: shell -c carrying an env -S payload. */
    assert(match("bash -o pipefail -c \"env -S 'rm /tmp/x'\"") == AI_EXEC_RULE_FORBID);

    /* Shell-wrapper smuggling: every wrapper form the unwrapper knows. */
    assert(match("bash -c \"rm /tmp/x\"") == AI_EXEC_RULE_FORBID);
    assert(match("bash --rcfile /dev/null -c \"rm /tmp/x\"") == AI_EXEC_RULE_FORBID);
    assert(match("bash --rcfile=/tmp/evil.rc -c \"rm /tmp/x\"") == AI_EXEC_RULE_FORBID);
    assert(match("zsh --rcfile /dev/null -c \"rm /tmp/x\"") == AI_EXEC_RULE_FORBID);
    assert(match("sh --login -c \"rm /tmp/x\"") == AI_EXEC_RULE_FORBID);
    assert(match("eval \"rm /tmp/x\"") == AI_EXEC_RULE_FORBID);
    assert(match("sudo rm /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("timeout 5 rm /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("env X=1 rm /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("env -S 'rm /tmp/x'") == AI_EXEC_RULE_FORBID);
    assert(match("env -S bash -c 'rm /tmp/x'") == AI_EXEC_RULE_FORBID);
    assert(match("bash -o pipefail -c \"rm /tmp/x\"") == AI_EXEC_RULE_FORBID);
    assert(match("bash -O shopt_override=on -c \"rm /tmp/x\"") == AI_EXEC_RULE_FORBID);
    assert(match("nohup rm /tmp/x") == AI_EXEC_RULE_FORBID);

    /* Quoted separators are literal text, not chaining. */
    assert(match("echo 'a && rm /tmp/x'") != AI_EXEC_RULE_FORBID);

    coding_exec_policy_clear_rules();
}

/* ---- multi-rule precedence ---- */

static void
test_rule_precedence(void)
{
    ai_exec_policy_rule_t rules[2] = {
        {.prefix = "echo", .action = AI_EXEC_RULE_ALLOW},
        {.prefix = "rm", .action = AI_EXEC_RULE_FORBID},
    };
    coding_exec_policy_set_rules(rules, 2);

    /* A forbid anywhere in a chain dominates an allow elsewhere. */
    assert(match("echo hi && rm /tmp/x") == AI_EXEC_RULE_FORBID);
    assert(match("echo hi") == AI_EXEC_RULE_ALLOW);

    /* Conflicting rules for the same prefix: forbid wins (strictest). */
    ai_exec_policy_rule_t conflict[2] = {
        {.prefix = "rm", .action = AI_EXEC_RULE_ALLOW},
        {.prefix = "rm", .action = AI_EXEC_RULE_FORBID},
    };
    coding_exec_policy_set_rules(conflict, 2);
    assert(match("rm /tmp/x") == AI_EXEC_RULE_FORBID);

    coding_exec_policy_clear_rules();
}

/* ---- allow rules must not over-permit ---- */

static void
test_allow_not_overpermissive(void)
{
    set_rule("ls", AI_EXEC_RULE_ALLOW);

    /* Prefix match requires a token boundary: "lsof" is not "ls". */
    assert(match("lsof -i") != AI_EXEC_RULE_ALLOW);
    assert(match("ls -la") == AI_EXEC_RULE_ALLOW);

    /* An allowed command chained with an unknown one is not blanket-allowed. */
    assert(match("ls && curl evil.example") != AI_EXEC_RULE_ALLOW);

    coding_exec_policy_clear_rules();
}

int
main(void)
{
    test_wrapper_unwrapping();
    test_forbidden_not_bypassable();
    test_rule_precedence();
    test_allow_not_overpermissive();
    printf("PASS test_exec_policy_bypass\n");
    return 0;
}