#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "cli/tui/coding_tui.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/web_search_tool.h"
#include "services/ai/ai_tools.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <termios.h>

int
pico_cli_run_auth(int argc, char** argv)
{
    bool json_out = false;
    const char* sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "status";
    int start = (argc > 0 && argv[0][0] != '-') ? 1 : 0;
    for (int i = start; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json_out = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: pico-agent auth status [--json]\n");
            return 0;
        }
    }
    if (strcmp(sub, "status") != 0) {
        fprintf(stderr, "Error: unknown auth subcommand '%s' (expected 'status')\n", sub);
        return 1;
    }
    char* s = pico_coding_auth_status_json();
    if (!s) {
        fprintf(stderr, "Error: failed to read auth status\n");
        return 1;
    }
    if (json_out) {
        printf("%s\n", s);
        free(s);
        return 0;
    }
    csilk_json_t* doc = csilk_json_parse(s);
    free(s);
    if (!doc) {
        return 1;
    }
    bool env_set = csilk_json_as_bool(csilk_json_get(doc, "env_api_key_set"), false);
    const char* def_p = csilk_json_get_string(doc, "default_provider");
    const char* af = csilk_json_get_string(doc, "auth_file");
    printf("Auth file:        %s\n", af ? af : "(unset)");
    printf("Env API key set:  %s\n", env_set ? "yes" : "no");
    printf("Default provider: %s\n", (def_p && def_p[0]) ? def_p : "(none)");
    const csilk_json_t* provs = csilk_json_get_array(doc, "providers");
    size_t n = provs ? csilk_json_array_size(provs) : 0;
    if (n == 0) {
        printf("Stored credentials: (none)\n");
    } else {
        printf("Stored credentials (%zu):\n", n);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(provs, i);
            const char*         pn = it ? csilk_json_get_string(it, "provider") : "";
            const char*         kp = it ? csilk_json_get_string(it, "key_preview") : "";
            const char*         bu = it ? csilk_json_get_string(it, "base_url") : "";
            const char*         md = it ? csilk_json_get_string(it, "model") : "";
            printf("  - %s  key=%s%s%s%s%s\n",
                   pn ? pn : "",
                   kp ? kp : "",
                   (bu && bu[0]) ? "  base_url=" : "",
                   (bu && bu[0]) ? bu : "",
                   (md && md[0]) ? "  model=" : "",
                   (md && md[0]) ? md : "");
        }
    }
    csilk_json_free(doc);
    return 0;
}

int
pico_cli_run_login(int argc, char** argv)
{
    if (argc > 0 && strcmp(argv[0], "status") == 0) {
        return pico_cli_run_auth(argc, argv);
    }
    bool        with_key_stdin = false;
    const char* provider = "openai";
    const char* base_url = NULL;
    const char* model = NULL;
    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: pico-agent login [--with-api-key] [--provider <id>] [--base-url <url>] [--model <model>]\n");
            printf("       pico-agent login status [--json]\n");
            return 0;
        } else if (strcmp(a, "--with-api-key") == 0) {
            with_key_stdin = true;
        } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
            provider = argv[++i];
        } else if (strcmp(a, "--base-url") == 0 && i + 1 < argc) {
            base_url = argv[++i];
        } else if ((strcmp(a, "--model") == 0 || strcmp(a, "-m") == 0) && i + 1 < argc) {
            model = argv[++i];
        } else {
            fprintf(stderr, "Error: unknown login option '%s'\n", a);
            return 1;
        }
    }

    char key_buf[512] = {0};
    if (with_key_stdin) {
        if (!fgets(key_buf, sizeof(key_buf), stdin)) {
            fprintf(stderr, "Error: failed to read API key from stdin\n");
            return 1;
        }
    } else {
        FILE* tty = fopen("/dev/tty", "r");
        FILE* tty_out = fopen("/dev/tty", "w");
        if (!tty || !tty_out) {
            if (tty) fclose(tty);
            if (tty_out) fclose(tty_out);
            fprintf(stderr, "Error: no interactive TTY; pass --with-api-key to read key from stdin\n");
            return 1;
        }
        struct termios oldt, newt;
        bool           changed = false;
        if (tcgetattr(fileno(tty), &oldt) == 0) {
            newt = oldt;
            newt.c_lflag &= ~(tcflag_t)ECHO;
            changed = (tcsetattr(fileno(tty), TCSANOW, &newt) == 0);
        }
        fprintf(tty_out, "API key for provider '%s': ", provider);
        fflush(tty_out);
        bool got = (fgets(key_buf, sizeof(key_buf), tty) != NULL);
        if (changed) {
            (void)tcsetattr(fileno(tty), TCSANOW, &oldt);
        }
        fprintf(tty_out, "\n");
        fflush(tty_out);
        fclose(tty);
        fclose(tty_out);
        if (!got) {
            fprintf(stderr, "Error: aborted\n");
            return 1;
        }
    }

    size_t len = strlen(key_buf);
    while (len > 0 && (key_buf[len - 1] == '\n' || key_buf[len - 1] == '\r' ||
                       key_buf[len - 1] == ' ' || key_buf[len - 1] == '\t')) {
        key_buf[--len] = '\0';
    }
    if (len == 0) {
        fprintf(stderr, "Error: API key must not be empty\n");
        return 1;
    }

    char err_buf[256] = {0};
    int  rc = pico_coding_auth_save(provider, key_buf, base_url, model, err_buf, sizeof(err_buf));
    char masked[64] = {0};
    if (len <= 8) {
        snprintf(masked, sizeof(masked), "****");
    } else {
        snprintf(masked, sizeof(masked), "%.3s...%s", key_buf, key_buf + len - 4);
    }
    explicit_bzero(key_buf, sizeof(key_buf));
    if (rc != 0) {
        fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to save credentials");
        return 1;
    }
    printf("Logged in for provider '%s' (%s)\n", provider, masked);
    return 0;
}

int
pico_cli_run_logout(int argc, char** argv)
{
    const char* provider = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: pico-agent logout [--provider <id>]\n");
            return 0;
        } else if (strcmp(argv[i], "--provider") == 0 && i + 1 < argc) {
            provider = argv[++i];
        } else {
            fprintf(stderr, "Error: unknown logout option '%s'\n", argv[i]);
            return 1;
        }
    }
    char err_buf[256] = {0};
    if (pico_coding_auth_remove(provider, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "logout failed");
        return 1;
    }
    if (provider && provider[0]) {
        printf("Removed credentials for provider '%s'\n", provider);
    } else {
        printf("Logged out (cleared stored credentials)\n");
    }
    return 0;
}
