#include "services/ai/coding/context/coding_execution_policy_internal.h"
#include "services/ai/coding/context/coding_execution_policy.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool
in_list(const char* value, const char* const* list, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (strcmp(value, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

static char*
lower_dup(const char* s)
{
    if (!s) {
        return strdup("");
    }
    size_t len = strlen(s);
    char*  out = (char*)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    for (size_t i = 0; i < len; i++) {
        out[i] = (char)tolower((unsigned char)s[i]);
    }
    out[len] = '\0';
    return out;
}

static bool
ends_with(const char* s, const char* suffix)
{
    size_t sl = strlen(s);
    size_t xl = strlen(suffix);
    return sl >= xl && strcmp(s + sl - xl, suffix) == 0;
}

static bool
argv_has(const char* const* args, int argc, const char* const* values, size_t nvalues)
{
    for (int i = 0; i < argc; i++) {
        if (args[i] && in_list(args[i], values, nvalues)) {
            return true;
        }
    }
    return false;
}

static bool
is_script_head(const char* head)
{
    static const char* const k_heads[] = {
        "bash", "sh", "zsh", "fish", "dash", "ksh", "cmd", "powershell", "pwsh",
        "python", "python3", "py", "node", "ruby", "perl", "eval", "source", "call",
        "xargs", "npx", "deno",
    };
    return in_list(head, k_heads, sizeof(k_heads) / sizeof(k_heads[0]));
}

static bool
is_script_ext(const char* basename)
{
    return ends_with(basename, ".sh") || ends_with(basename, ".bat") ||
           ends_with(basename, ".cmd") || ends_with(basename, ".ps1") ||
           ends_with(basename, ".py") || ends_with(basename, ".js") ||
           ends_with(basename, ".rb") || ends_with(basename, ".pl");
}

static bool
is_build_tool(const char* head)
{
    static const char* const k_tools[] = {
        "gradle", "gradlew", "mvn", "mvnw", "make", "cmake", "ninja", "msbuild",
        "rustc", "gcc", "g++", "clang", "clang++", "tsc", "javac",
    };
    return in_list(head, k_tools, sizeof(k_tools) / sizeof(k_tools[0]));
}

static unsigned
classify_package_manager(const char* const* args, int argc)
{
    static const char* const k_build[] = {"run", "build", "compile", "lint", "check"};
    static const char* const k_test[] = {"test", "tests"};
    unsigned flags = 0;
    if (argv_has(args, argc, k_build, sizeof(k_build) / sizeof(k_build[0]))) {
        flags |= CODING_EXEC_POLICY_NO_BUILD;
    }
    if (argv_has(args, argc, k_test, sizeof(k_test) / sizeof(k_test[0]))) {
        flags |= CODING_EXEC_POLICY_NO_TEST;
    }
    return flags;
}

unsigned
coding_exec_policy_classify_argv(const char* const* argv, int argc)
{
    if (!argv || argc <= 0 || !argv[0] || !argv[0][0]) {
        return 0;
    }
    const char* slash = NULL;
    for (const char* p = argv[0]; *p; p++) {
        if (*p == '/' || *p == '\\') {
            slash = p;
        }
    }
    const char* base_src = slash ? slash + 1 : argv[0];
    char*       base = lower_dup(base_src);
    if (!base) {
        return 0;
    }
    char head[256];
    snprintf(head, sizeof(head), "%s", base);
    size_t hlen = strlen(head);
    const char* exts[] = {".exe", ".bat", ".cmd"};
    for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); e++) {
        size_t el = strlen(exts[e]);
        if (hlen > el && strcmp(head + hlen - el, exts[e]) == 0) {
            head[hlen - el] = '\0';
            hlen -= el;
            break;
        }
    }
    while (head[0] == '.') {
        memmove(head, head + 1, strlen(head));
        hlen = strlen(head);
    }

    unsigned flags = 0;
    if (strchr(argv[0], '/') || strchr(argv[0], '\\') || is_script_head(head) ||
        is_script_ext(base)) {
        flags |= CODING_EXEC_POLICY_NO_SCRIPT;
    }

    const char* const* args = argv + 1;
    int                nargs = argc - 1;
    static const char* const k_cargo_build[] = {"build", "check", "clippy", "run", "bench", "install"};
    static const char* const k_cargo_test[] = {"test", "bench"};
    static const char* const k_pm[] = {"npm", "pnpm", "yarn", "bun"};
    static const char* const k_go_build[] = {"build", "run", "generate", "install"};
    static const char* const k_go_test[] = {"test", "bench"};
    static const char* const k_dotnet_build[] = {"build", "run", "publish", "pack"};
    static const char* const k_runner_build[] = {"build", "check", "compile", "lint"};
    static const char* const k_runner_test[] = {"test", "tests", "pytest"};

    if (strcmp(head, "cargo") == 0) {
        if (argv_has(args, nargs, k_cargo_build, sizeof(k_cargo_build) / sizeof(k_cargo_build[0]))) {
            flags |= CODING_EXEC_POLICY_NO_BUILD;
        }
        if (argv_has(args, nargs, k_cargo_test, sizeof(k_cargo_test) / sizeof(k_cargo_test[0]))) {
            flags |= CODING_EXEC_POLICY_NO_TEST;
        }
    } else if (in_list(head, k_pm, sizeof(k_pm) / sizeof(k_pm[0]))) {
        flags |= classify_package_manager(args, nargs);
    } else if (is_build_tool(head)) {
        flags |= CODING_EXEC_POLICY_NO_BUILD;
        if (argv_has(args, nargs, k_runner_test, sizeof(k_runner_test) / sizeof(k_runner_test[0]))) {
            flags |= CODING_EXEC_POLICY_NO_TEST;
        }
    } else if (strcmp(head, "pytest") == 0) {
        flags |= CODING_EXEC_POLICY_NO_TEST;
    } else if (strcmp(head, "go") == 0) {
        if (argv_has(args, nargs, k_go_build, sizeof(k_go_build) / sizeof(k_go_build[0]))) {
            flags |= CODING_EXEC_POLICY_NO_BUILD;
        }
        if (argv_has(args, nargs, k_go_test, sizeof(k_go_test) / sizeof(k_go_test[0]))) {
            flags |= CODING_EXEC_POLICY_NO_TEST;
        }
    } else if (strcmp(head, "dotnet") == 0) {
        if (argv_has(args, nargs, k_dotnet_build, sizeof(k_dotnet_build) / sizeof(k_dotnet_build[0]))) {
            flags |= CODING_EXEC_POLICY_NO_BUILD;
        }
        if (argv_has(args, nargs, k_runner_test, sizeof(k_runner_test) / sizeof(k_runner_test[0]))) {
            flags |= CODING_EXEC_POLICY_NO_TEST;
        }
    } else if (strcmp(head, "eval") == 0 || strcmp(head, "call") == 0 ||
               strcmp(head, "xargs") == 0) {
        if (argv_has(args, nargs, k_runner_build, sizeof(k_runner_build) / sizeof(k_runner_build[0]))) {
            flags |= CODING_EXEC_POLICY_NO_BUILD;
        }
        if (argv_has(args, nargs, k_runner_test, sizeof(k_runner_test) / sizeof(k_runner_test[0]))) {
            flags |= CODING_EXEC_POLICY_NO_TEST;
        }
    } else {
        if (strstr(head, "build") || strstr(head, "compile") || strstr(head, "check")) {
            flags |= CODING_EXEC_POLICY_NO_BUILD;
        }
        if (strstr(head, "test") || strstr(head, "pytest")) {
            flags |= CODING_EXEC_POLICY_NO_TEST;
        }
    }
    free(base);
    return flags;
}
