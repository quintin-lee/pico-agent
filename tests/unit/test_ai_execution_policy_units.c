/**
 * @file test_ai_execution_policy_units.c
 * @brief Unit tests for per-turn natural-language execution policy guards.
 */
#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_execution_policy.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static csilk_json_t*
make_user_msg(const char* content, bool synthetic)
{
    csilk_json_t* m = csilk_json_object();
    csilk_json_add_string(m, "role", "user");
    if (content) {
        csilk_json_add_string(m, "content", content);
    }
    if (synthetic) {
        csilk_json_add_bool(m, "synthetic", true);
    }
    return m;
}

static csilk_json_t*
make_role_msg(const char* role, const char* content)
{
    csilk_json_t* m = csilk_json_object();
    csilk_json_add_string(m, "role", role);
    csilk_json_add_string(m, "content", content ? content : "");
    return m;
}

static void
test_policy_from_text(void)
{
    const unsigned all = CODING_EXEC_POLICY_NO_BUILD | CODING_EXEC_POLICY_NO_TEST |
                         CODING_EXEC_POLICY_NO_SCRIPT | CODING_EXEC_POLICY_NO_SHELL;
    assert(coding_exec_policy_from_text(NULL) == 0);
    assert(coding_exec_policy_from_text("") == 0);
    assert(coding_exec_policy_from_text("please fix the bug") == 0);

    assert(coding_exec_policy_from_text("只修改代码，不要运行任何命令") == all);
    assert(coding_exec_policy_from_text("Don't execute any command") == all);
    assert(coding_exec_policy_from_text("不要使用 shell") == all);

    assert((coding_exec_policy_from_text("修改一下，但不要编译") & CODING_EXEC_POLICY_NO_BUILD) != 0);
    assert((coding_exec_policy_from_text("do not build") & CODING_EXEC_POLICY_NO_BUILD) != 0);
    assert((coding_exec_policy_from_text("without compiling") & CODING_EXEC_POLICY_NO_BUILD) != 0);

    assert((coding_exec_policy_from_text("don't run tests") & CODING_EXEC_POLICY_NO_TEST) != 0);
    assert((coding_exec_policy_from_text("不要测试") & CODING_EXEC_POLICY_NO_TEST) != 0);
    assert((coding_exec_policy_from_text("skip tests") & CODING_EXEC_POLICY_NO_TEST) != 0);

    assert((coding_exec_policy_from_text("不要执行脚本") & CODING_EXEC_POLICY_NO_SCRIPT) != 0);
    assert((coding_exec_policy_from_text("do not run scripts") & CODING_EXEC_POLICY_NO_SCRIPT) != 0);

    const unsigned verify = CODING_EXEC_POLICY_NO_BUILD | CODING_EXEC_POLICY_NO_TEST |
                            CODING_EXEC_POLICY_NO_SCRIPT;
    assert((coding_exec_policy_from_text("只改代码，不做验证") & verify) == verify);
    assert((coding_exec_policy_from_text("只修改代码，不做验证") & verify) == verify);
    assert((coding_exec_policy_from_text("skip verification") & verify) == verify);

    /* Quoted examples are documentation, not instructions. */
    assert(coding_exec_policy_from_text("please explain \"do not run tests\" in docs") == 0);
    assert(coding_exec_policy_from_text("explain `do not build`") == 0);
    assert(coding_exec_policy_from_text("解释「不要运行测试」") == 0);
    assert(coding_exec_policy_from_text("keep the word “do not compile” in the README") == 0);

    printf("[PASS] execution policy text parsing\n");
}

static void
test_policy_from_messages(void)
{
    csilk_json_t* arr = csilk_json_array();
    csilk_json_array_append(arr, make_user_msg("fix the code", false));
    csilk_json_array_append(arr, make_role_msg("assistant", "ok"));
    csilk_json_array_append(arr, make_user_msg("don't run tests", false));
    csilk_json_array_append(arr, make_user_msg("<runtime-notice>Current date</runtime-notice>", false));
    csilk_json_array_append(arr, make_user_msg("don't run any command", true));
    csilk_json_array_append(arr, make_user_msg("", false));
    csilk_json_array_append(arr, make_user_msg(NULL, false));
    assert((coding_exec_policy_from_messages_json(arr) & CODING_EXEC_POLICY_NO_TEST) != 0);
    assert((coding_exec_policy_from_messages_json(arr) & CODING_EXEC_POLICY_NO_SHELL) == 0);

    csilk_json_array_append(arr, make_user_msg("go on", false));
    assert(coding_exec_policy_from_messages_json(arr) == 0);

    assert(coding_exec_policy_from_messages_json(NULL) == 0);
    csilk_json_free(arr);

    csilk_ai_message_t msgs[3];
    memset(msgs, 0, sizeof(msgs));
    msgs[0] = (csilk_ai_message_t){.role = "user", .content = "don't run tests"};
    msgs[1] = (csilk_ai_message_t){.role = "user",
                                   .content = "<runtime-notice>Current date</runtime-notice>"};
    msgs[2] = (csilk_ai_message_t){.role = "user", .content = ""};
    assert((coding_exec_policy_from_ai_messages(msgs, 3) & CODING_EXEC_POLICY_NO_TEST) != 0);
    printf("[PASS] execution policy message selection\n");
}

static void
test_command_classification(void)
{
    const unsigned build = CODING_EXEC_POLICY_NO_BUILD;
    const unsigned test = CODING_EXEC_POLICY_NO_TEST;
    const unsigned script = CODING_EXEC_POLICY_NO_SCRIPT;
    const unsigned shell = CODING_EXEC_POLICY_NO_SHELL;

    assert(!coding_exec_policy_command_blocked(0, "cargo build"));
    assert(!coding_exec_policy_command_blocked(0, "echo 'unterminated"));

    assert(coding_exec_policy_command_blocked(build, "cargo build"));
    assert(coding_exec_policy_command_blocked(build, "cargo.exe +nightly check"));
    assert(coding_exec_policy_command_blocked(build, "npm --prefix app run build"));
    assert(coding_exec_policy_command_blocked(build, ".\\gradlew.bat :app:compileAppDebugKotlin"));
    assert(coding_exec_policy_command_blocked(build, "call gradlew.bat build"));
    assert(coding_exec_policy_command_blocked(build, "sudo -E make -j4"));
    assert(coding_exec_policy_command_blocked(build, "env FOO=1 gcc -c foo.c"));
    assert(coding_exec_policy_command_blocked(build, "git status && cargo build"));
    assert(coding_exec_policy_command_blocked(build, "bash -c 'cd app && cargo build'"));
    assert(!coding_exec_policy_command_blocked(build, "git status && ls"));
    assert(coding_exec_policy_command_blocked(build, "(cargo build)"));
    assert(coding_exec_policy_command_blocked(build, "if true; then cargo build; fi"));
    assert(coding_exec_policy_command_blocked(build, "nohup cargo build"));
    assert(coding_exec_policy_command_blocked(build, "env -S 'cargo build'"));
    assert(coding_exec_policy_command_blocked(build, "cargo build>/dev/null"));

    assert(coding_exec_policy_command_blocked(test, "cargo +nightly test"));
    assert(coding_exec_policy_command_blocked(test, "xargs cargo test"));
    assert(coding_exec_policy_command_blocked(test, "go test ./..."));
    assert(coding_exec_policy_command_blocked(test, "pytest -q"));
    assert(coding_exec_policy_command_blocked(test, "dotnet test"));
    assert(coding_exec_policy_command_blocked(test, "make test"));
    assert(!coding_exec_policy_command_blocked(test, "cargo build"));

    assert(coding_exec_policy_command_blocked(script, "eval 'cargo test'"));
    assert(coding_exec_policy_command_blocked(script, "python scripts/check.py"));
    assert(coding_exec_policy_command_blocked(script, "./verify.sh"));
    assert(coding_exec_policy_command_blocked(script, "node app.js"));
    assert(coding_exec_policy_command_blocked(script, "bash -c 'echo hi'"));

    assert(coding_exec_policy_command_blocked(shell, "ls -la"));
    assert(coding_exec_policy_command_blocked(shell | build, "echo hi"));
    assert(coding_exec_policy_command_blocked(build | shell, ""));

    /* Restrictive policy fails closed on ambiguous shell syntax. */
    assert(coding_exec_policy_command_blocked(build, "echo $(cargo build)"));
    assert(coding_exec_policy_command_blocked(build, "echo `cargo build`"));
    assert(coding_exec_policy_command_blocked(build, "echo 'unterminated"));
    assert(coding_exec_policy_command_blocked(build, "cargo build \\"));

    printf("[PASS] execution policy command classification\n");
}

static void
test_tool_blocking(void)
{
    csilk_json_t* args = csilk_json_object();
    csilk_json_add_string(args, "command", "cargo test");
    char reason[256] = {0};
    assert(coding_exec_policy_tool_blocked(
        CODING_EXEC_POLICY_NO_TEST, "shell_exec", args, reason, sizeof(reason)));
    assert(strstr(reason, "execution restriction") != NULL);
    assert(!coding_exec_policy_tool_blocked(
        CODING_EXEC_POLICY_NO_BUILD, "shell_exec", args, reason, sizeof(reason)));
    assert(!coding_exec_policy_tool_blocked(CODING_EXEC_POLICY_NO_SHELL,
                                            "read_file",
                                            args,
                                            reason,
                                            sizeof(reason)));
    csilk_json_free(args);

    csilk_json_t* exec_args = csilk_json_object();
    csilk_json_add_string(exec_args, "cmd", "npm test");
    assert(coding_exec_policy_tool_blocked(
        CODING_EXEC_POLICY_NO_TEST, "exec_command", exec_args, reason, sizeof(reason)));
    csilk_json_free(exec_args);

    csilk_json_t* checks = csilk_json_object();
    csilk_json_t* cmds = csilk_json_array();
    csilk_json_t* item = csilk_json_object();
    csilk_json_add_string(item, "name", "unit");
    csilk_json_add_string(item, "command", "go test ./...");
    csilk_json_array_append(cmds, item);
    csilk_json_add_array(checks, "commands", cmds);
    assert(coding_exec_policy_tool_blocked(
        CODING_EXEC_POLICY_NO_TEST, "run_checks", checks, reason, sizeof(reason)));
    assert(coding_exec_policy_tool_blocked(
        CODING_EXEC_POLICY_NO_SHELL, "run_checks", checks, reason, sizeof(reason)));

    csilk_json_t* write_args = csilk_json_object();
    csilk_json_add_string(write_args, "command", "echo hi");
    assert(coding_exec_policy_tool_blocked(
        CODING_EXEC_POLICY_NO_SHELL, "write_stdin", write_args, reason, sizeof(reason)));
    csilk_json_free(write_args);
    csilk_json_free(checks);

    char* json = coding_exec_policy_blocked_json(
        "Blocked by the current user's execution restriction for this turn.");
    assert(json != NULL);
    assert(strstr(json, "\"error\":\"execution_policy_blocked\"") != NULL);
    assert(strstr(json, "execution restriction") != NULL);
    free(json);
    printf("[PASS] execution policy tool blocking\n");
}

int
main(void)
{
    test_policy_from_text();
    test_policy_from_messages();
    test_command_classification();
    test_tool_blocking();
    printf("ALL execution policy unit tests PASSED\n");
    return 0;
}
