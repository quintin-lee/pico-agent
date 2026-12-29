#include "services/ai/coding/context/coding_execution_policy.h"
#include "services/ai/coding/context/coding_execution_policy_internal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool
has_any(const char* hay, const char* const* pats, size_t count)
{
    if (!hay) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (strstr(hay, pats[i]) != NULL) {
            return true;
        }
    }
    return false;
}

static size_t
match_utf8_quote_open(const char* s)
{
    const unsigned char* p = (const unsigned char*)s;
    if (p[0] == 0xE2 && p[1] == 0x80 && p[2] == 0x9C) {
        return 3; /* U+201C left double quotation mark */
    }
    if (p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x8C) {
        return 3; /* U+300C left corner bracket */
    }
    if (p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x8E) {
        return 3; /* U+300E left white corner bracket */
    }
    return 0;
}

static bool
find_utf8_quote_close(const char* s, const char* closer, size_t* close_pos, size_t* close_len)
{
    const char* hit = strstr(s, closer);
    if (!hit) {
        return false;
    }
    *close_pos = (size_t)(hit - s);
    *close_len = 3;
    return true;
}

static char*
lower_and_strip_quoted(const char* text)
{
    size_t len = strlen(text);
    char*  lower = (char*)malloc(len + 1);
    if (!lower) {
        return NULL;
    }
    for (size_t i = 0; i < len; i++) {
        lower[i] = (char)tolower((unsigned char)text[i]);
    }
    lower[len] = '\0';

    char*  out = (char*)malloc(len + 1);
    if (!out) {
        free(lower);
        return NULL;
    }
    size_t w = 0;
    for (size_t i = 0; i < len;) {
        char c = lower[i];
        if (c == '"' || c == '`') {
            const char* close = strchr(lower + i + 1, c);
            if (close) {
                i = (size_t)(close - lower) + 1;
                continue;
            }
            out[w++] = lower[i++];
            continue;
        }
        size_t open_len = match_utf8_quote_open(lower + i);
        if (open_len > 0) {
            const char* closer = "\xE2\x80\x9D";
            if ((unsigned char)lower[i] == 0xE3 && (unsigned char)lower[i + 1] == 0x80 &&
                (unsigned char)lower[i + 2] == 0x8C) {
                closer = "\xE3\x80\x8D";
            } else if ((unsigned char)lower[i] == 0xE3 &&
                       (unsigned char)lower[i + 1] == 0x80 &&
                       (unsigned char)lower[i + 2] == 0x8E) {
                closer = "\xE3\x80\x8F";
            }
            size_t cpos = 0;
            size_t clen = 0;
            if (find_utf8_quote_close(lower + i + open_len, closer, &cpos, &clen)) {
                i += open_len + cpos + clen;
                continue;
            }
        }
        out[w++] = lower[i++];
    }
    out[w] = '\0';
    free(lower);
    return out;
}

unsigned
coding_exec_policy_from_text(const char* text)
{
    if (!text || !text[0]) {
        return 0;
    }
    char* lower = lower_and_strip_quoted(text);
    if (!lower) {
        return 0;
    }
    static const char* const k_no_shell[] = {
        "不要运行任何命令", "不要执行任何命令", "禁止运行任何命令", "禁止执行任何命令",
        "不许运行任何命令", "不许执行任何命令", "别运行任何命令", "别执行任何命令",
        "不要运行命令", "不要执行命令", "不要使用shell", "不要使用 shell", "不要用shell",
        "不要用 shell", "不要使用bash", "不要使用 bash", "不要用bash", "不要用 bash",
        "do not run any command", "don't run any command", "do not execute any command",
        "don't execute any command", "do not run commands", "don't run commands",
        "do not use shell", "don't use shell", "do not use bash", "don't use bash",
        "no shell command",
    };
    if (has_any(lower, k_no_shell, sizeof(k_no_shell) / sizeof(k_no_shell[0]))) {
        free(lower);
        return CODING_EXEC_POLICY_ALL;
    }

    unsigned flags = 0;
    static const char* const k_no_build[] = {
        "不要编译", "禁止编译", "不许编译", "别编译", "无需编译", "不用编译",
        "不要构建", "禁止构建", "不许构建", "别构建", "无需构建", "不用构建",
        "do not compile", "don't compile", "without compiling", "do not build",
        "don't build", "without building", "skip the build", "skip build",
    };
    static const char* const k_no_test[] = {
        "不要测试", "禁止测试", "不许测试", "别测试", "无需测试", "不用测试",
        "不做测试", "不要跑测试", "不要运行测试", "不要执行测试", "禁止运行测试",
        "禁止执行测试", "不许运行测试", "不许执行测试", "别运行测试", "别执行测试",
        "无需运行测试", "不用运行测试", "不用跑测试",
        "do not test", "don't test", "do not run tests", "don't run tests",
        "do not run test", "don't run test", "do not run any tests", "don't run any tests",
        "without testing", "without running tests", "skip the tests", "skip tests",
        "skip the test", "skip test",
    };
    static const char* const k_no_script[] = {
        "不要执行脚本", "不要执行任何脚本", "不要运行脚本", "不要运行任何脚本",
        "禁止执行脚本", "禁止执行任何脚本", "禁止运行脚本", "禁止运行任何脚本",
        "不许执行脚本", "不许执行任何脚本", "不许运行脚本", "不许运行任何脚本",
        "别执行脚本", "别执行任何脚本", "别运行脚本", "别运行任何脚本",
        "do not run scripts", "don't run scripts", "do not run script", "don't run script",
        "do not run any script", "don't run any script", "do not execute scripts",
        "don't execute scripts", "do not execute script", "don't execute script",
        "do not execute any script", "don't execute any script", "without running scripts",
        "without executing scripts",
    };
    static const char* const k_no_verify[] = {
        "只改代码，不做验证", "只修改代码，不做验证", "不做任何验证", "不要做任何验证",
        "不做验证", "不要验证", "无需验证", "不用验证", "skip verification",
        "without verification", "no verification",
    };
    if (has_any(lower, k_no_build, sizeof(k_no_build) / sizeof(k_no_build[0]))) {
        flags |= CODING_EXEC_POLICY_NO_BUILD;
    }
    if (has_any(lower, k_no_test, sizeof(k_no_test) / sizeof(k_no_test[0]))) {
        flags |= CODING_EXEC_POLICY_NO_TEST;
    }
    if (has_any(lower, k_no_script, sizeof(k_no_script) / sizeof(k_no_script[0]))) {
        flags |= CODING_EXEC_POLICY_NO_SCRIPT;
    }
    if (has_any(lower, k_no_verify, sizeof(k_no_verify) / sizeof(k_no_verify[0]))) {
        flags |= CODING_EXEC_POLICY_NO_BUILD | CODING_EXEC_POLICY_NO_TEST |
                 CODING_EXEC_POLICY_NO_SCRIPT;
    }
    free(lower);
    return flags;
}

static bool
is_synthetic_text(const char* text)
{
    while (*text && isspace((unsigned char)*text)) {
        text++;
    }
    static const char* const k_prefixes[] = {
        "<runtime-notice>", "<system-reminder>", "[compacted conversation summary",
        "[runtime notice]", "[system ",
    };
    for (size_t i = 0; i < sizeof(k_prefixes) / sizeof(k_prefixes[0]); i++) {
        size_t plc = strlen(k_prefixes[i]);
        bool   match = true;
        for (size_t j = 0; j < plc; j++) {
            if (!text[j] ||
                tolower((unsigned char)text[j]) != (unsigned char)k_prefixes[i][j]) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

static bool
is_real_user_content(const char* content)
{
    if (!content) {
        return false;
    }
    const char* p = content;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (!*p) {
        return false;
    }
    return !is_synthetic_text(p);
}

unsigned
coding_exec_policy_from_messages_json(const csilk_json_t* messages)
{
    if (!messages || !csilk_json_is_array(messages)) {
        return 0;
    }
    size_t n = csilk_json_array_size(messages);
    for (size_t idx = n; idx > 0; idx--) {
        const csilk_json_t* m = csilk_json_array_get(messages, idx - 1);
        if (!m || !csilk_json_is_object(m)) {
            continue;
        }
        const char* role = csilk_json_get_string(m, "role");
        if (!role || strcasecmp(role, "user") != 0) {
            continue;
        }
        const csilk_json_t* syn = csilk_json_get(m, "synthetic");
        if (syn && csilk_json_is_bool(syn) && csilk_json_bool_value(syn)) {
            continue;
        }
        const char* content = csilk_json_get_string(m, "content");
        if (!is_real_user_content(content)) {
            continue;
        }
        return coding_exec_policy_from_text(content);
    }
    return 0;
}

unsigned
coding_exec_policy_from_ai_messages(const csilk_ai_message_t* msgs, size_t count)
{
    if (!msgs || count == 0) {
        return 0;
    }
    for (size_t idx = count; idx > 0; idx--) {
        const csilk_ai_message_t* m = &msgs[idx - 1];
        if (!m->role || strcasecmp(m->role, "user") != 0) {
            continue;
        }
        if (!is_real_user_content(m->content)) {
            continue;
        }
        return coding_exec_policy_from_text(m->content);
    }
    return 0;
}

bool
coding_exec_policy_command_blocked(unsigned policy, const char* command)
{
    return coding_exec_policy_shell_blocked(policy, command);
}
