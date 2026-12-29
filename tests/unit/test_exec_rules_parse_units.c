/**
 * @file test_exec_rules_parse_units.c
 * @brief Direct unit tests for the Codex-compatible .rules parser
 *        (src/services/ai/coding/sandbox/coding_sandbox_exec_rules.c):
 *        prefix_rule pattern combos, decision parsing, quoted strings,
 *        comments, and rule-file validation. ExecPolicy gates every shell
 *        command, so parser regressions directly weaken the sandbox.
 */
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/sandbox/coding_sandbox_exec_policy_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Simple static path bookkeeping for cleanup. */
static char g_tmp_a[512];
static char g_tmp_b[512];

static void
write_tmp_at(char* buf, size_t cap, const char* content)
{
    assert(snprintf(buf, cap, "/tmp/pico-rules-test-%d", (int)(rand() % 100000)) > 0);
    FILE* f = fopen(buf, "w");
    assert(f != NULL);
    fputs(content, f);
    fclose(f);
}

static void
test_parse_basic_rules(void)
{
    ai_exec_policy_rule_t rules[8];
    memset(rules, 0, sizeof(rules));
    /* pattern = [a, b, c] is a Cartesian product of token slots (Codex
     * .rules idiom: ["rm", "-rf"] means "rm -rf ..."), so two slots with
     * two alternatives each yield four prefix rules. */
    const char* text =
        "# comment line\n"
        "prefix_rule(\n"
        "  pattern = [[\"git\", \"gh\"], [\"status\", \"log\"]],\n"
        "  decision = \"allow\",\n"
        "  justification = \"read-only git\"\n"
        ")\n"
        "prefix_rule(pattern = [\"rm\"], decision = \"forbid\")\n";
    size_t n = coding_exec_policy_parse_rules_text(text, rules, 8);
    assert(n == 5);
    /* Slot-product order: git status, git log, gh status, gh log. */
    assert(strcmp(rules[0].prefix, "git status") == 0);
    assert(strcmp(rules[1].prefix, "git log") == 0);
    assert(strcmp(rules[2].prefix, "gh status") == 0);
    assert(strcmp(rules[3].prefix, "gh log") == 0);
    assert(rules[0].action == AI_EXEC_RULE_ALLOW);
    assert(strcmp(rules[0].justification, "read-only git") == 0);
    assert(rules[4].action == AI_EXEC_RULE_FORBID);
    assert(strcmp(rules[4].prefix, "rm") == 0);
}

static void
test_parse_prompt_decision(void)
{
    ai_exec_policy_rule_t rules[4];
    memset(rules, 0, sizeof(rules));
    const char* text = "prefix_rule(pattern = [\"npm\"], decision = \"prompt\")\n";
    size_t n = coding_exec_policy_parse_rules_text(text, rules, 4);
    assert(n == 1);
    assert(rules[0].action == AI_EXEC_RULE_PROMPT);
    assert(strcmp(rules[0].prefix, "npm") == 0);
}

static void
test_parse_rejects_garbage(void)
{
    ai_exec_policy_rule_t rules[4];
    memset(rules, 0, sizeof(rules));
    /* No decision -> rule skipped. */
    assert(coding_exec_policy_parse_rules_text(
               "prefix_rule(pattern = [\"ls\"])\n", rules, 4) == 0);
    /* No pattern -> rule skipped. */
    assert(coding_exec_policy_parse_rules_text(
               "prefix_rule(decision = \"allow\")\n", rules, 4) == 0);
    /* Unknown token -> line skipped, no crash. */
    assert(coding_exec_policy_parse_rules_text(
               "garbage {{{ not a rule\nprefix_rule(pattern = [\"ls\"], decision = \"allow\")\n",
               rules, 4) == 1);
    /* NULL/empty inputs. */
    assert(coding_exec_policy_parse_rules_text(NULL, rules, 4) == 0);
    assert(coding_exec_policy_parse_rules_text("", rules, 4) == 0);
    assert(coding_exec_policy_parse_rules_text("prefix_rule(pattern=[\"ls\"],decision=\"allow\")",
                                               NULL, 0) == 0);
}

static void
test_parse_max_rules_cap(void)
{
    ai_exec_policy_rule_t rules[2];
    memset(rules, 0, sizeof(rules));
    const char* text =
        "prefix_rule(pattern = [\"a\"], decision = \"allow\")\n"
        "prefix_rule(pattern = [\"b\"], decision = \"allow\")\n"
        "prefix_rule(pattern = [\"c\"], decision = \"allow\")\n";
    /* Parsing must stop at max_rules without overflowing. */
    size_t n = coding_exec_policy_parse_rules_text(text, rules, 2);
    assert(n == 2);
}

static void
test_parse_file_and_validate(void)
{
    write_tmp_at(g_tmp_a, sizeof(g_tmp_a),
                 "# valid rules file\n"
                 "prefix_rule(pattern = [[\"git\"], [\"status\"]], decision = \"allow\")\n"
                 "prefix_rule(pattern = [\"rm -rf\"], decision = \"forbid\")\n");
    ai_exec_policy_rule_t rules[8];
    memset(rules, 0, sizeof(rules));
    size_t n = coding_exec_policy_parse_rules_file(g_tmp_a, rules, 8);
    assert(n == 2);

    size_t out_rules = 0, passed = 0, failed = 0;
    char err[256] = {0};
    assert(coding_exec_policy_validate_rules_file(g_tmp_a, &out_rules, &passed, &failed,
                                                  err, sizeof(err)) == 0);
    assert(out_rules == 2 && failed == 0);

    /* Malformed file: validation must fail cleanly, not crash. */
    write_tmp_at(g_tmp_b, sizeof(g_tmp_b), "prefix_rule(decision = \"allow\")\n");
    out_rules = passed = failed = 0;
    memset(err, 0, sizeof(err));
    int vrc = coding_exec_policy_validate_rules_file(g_tmp_b, &out_rules, &passed, &failed,
                                                     err, sizeof(err));
    /* A rule without patterns yields zero rules; the validator treats an
     * empty/failed file as an error outcome. */
    assert(vrc != 0 || (out_rules == 0 && failed > 0));

    /* Missing file is an error, never a crash. */
    out_rules = passed = failed = 0;
    assert(coding_exec_policy_validate_rules_file("/tmp/definitely-missing-rules-file.rules",
                                                  &out_rules, &passed, &failed,
                                                  err, sizeof(err)) != 0);

    unlink(g_tmp_a);
    unlink(g_tmp_b);
}

int
main(void)
{
    test_parse_basic_rules();
    test_parse_prompt_decision();
    test_parse_rejects_garbage();
    test_parse_max_rules_cap();
    test_parse_file_and_validate();
    printf("PASS test_exec_rules_parse_units\n");
    return 0;
}