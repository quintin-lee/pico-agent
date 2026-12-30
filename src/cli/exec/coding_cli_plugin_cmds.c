#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config_priv.h"

#include "services/ai/coding/hooks/coding_plugin_hooks.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
plugin_print_status(const coding_plugin_hook_status_t* st)
{
    printf("%s (%zu hook%s, events: %s) [%s]\n",
           st->plugin_id,
           st->hook_count,
           st->hook_count == 1 ? "" : "s",
           st->events[0] ? st->events : "-",
           st->trusted ? "trusted" : "untrusted");
}

int
pico_cli_run_plugin(int argc, char** argv)
{
    if (argc < 1 || strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0) {
        printf("Usage:\n"
               "  pico-agent plugin list\n"
               "  pico-agent plugin trust <name|plugin@marketplace>\n"
               "  pico-agent plugin untrust <name|plugin@marketplace>\n");
        return argc < 1 ? 1 : 0;
    }
    char home[PATH_MAX];
    if (!pico_cfg_get_pico_home(home, sizeof(home))) {
        fprintf(stderr, "Error: cannot resolve PICO_AGENT_HOME\n");
        return 1;
    }
    coding_plugin_hook_trust_ensure_migrated(home);
    const char* sub = argv[0];
    if (strcmp(sub, "list") == 0) {
        coding_plugin_hook_status_t* sts = NULL;
        size_t n = 0;
        if (!coding_plugin_hook_discover(home, &sts, &n)) {
            fprintf(stderr, "Error: failed to scan plugins\n");
            return 1;
        }
        if (n == 0) {
            printf("No installed plugins ship hooks.\n");
        }
        for (size_t i = 0; i < n; i++) {
            plugin_print_status(&sts[i]);
        }
        coding_plugin_hook_status_list_free(sts, n);
        return 0;
    }
    if (strcmp(sub, "trust") == 0 || strcmp(sub, "untrust") == 0) {
        if (argc < 2 || !argv[1][0]) {
            fprintf(stderr, "Usage: pico-agent plugin %s <name|plugin@marketplace>\n", sub);
            return 1;
        }
        bool trust = (strcmp(sub, "trust") == 0);
        coding_plugin_hook_status_t st;
        memset(&st, 0, sizeof(st));
        char err[256] = {0};
        if (coding_plugin_hook_trust_plugin(home, argv[1], trust, &st, err, sizeof(err)) != 0) {
            fprintf(stderr, "Error: %s\n", err[0] ? err : "failed to update plugin hook trust");
            return 1;
        }
        if (trust) {
            printf("Trusted %zu hook%s from '%s' [%s].\n",
                   st.hook_count,
                   st.hook_count == 1 ? "" : "s",
                   st.plugin_id,
                   st.events[0] ? st.events : "-");
        } else {
            printf("Untrusted %zu hook%s from '%s'.\n",
                   st.hook_count,
                   st.hook_count == 1 ? "" : "s",
                   st.plugin_id);
        }
        return 0;
    }
    fprintf(stderr, "Error: unknown plugin subcommand '%s'\n", sub);
    return 1;
}
