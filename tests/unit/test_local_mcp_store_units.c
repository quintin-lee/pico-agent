/**
 * @file test_local_mcp_store_units.c
 * @brief Direct unit tests for the local MCP server store
 *        (src/services/ai/coding/mcp/coding_local_mcp_store.c): server name
 *        validation (the guard that keeps entries addressable in the JSON
 *        map and the mcp__<id>__<tool> route namespace), add/update with
 *        env/header/timeout handling, enable/disable, removal, and listing.
 *        All IO is redirected to a throwaway PICO_AGENT_HOME.
 */
#include "services/ai/coding/mcp/coding_local_mcp.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_home[512];

static void
setup_home(void)
{
    strcpy(g_home, "/tmp/pico-lmcp-test-XXXXXX");
    assert(mkdtemp(g_home) != NULL);
    assert(setenv("PICO_AGENT_HOME", g_home, 1) == 0);
}

static void
teardown_home(void)
{
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_home);
    if (system(cmd) != 0) {
        /* best effort */
    }
    unsetenv("PICO_AGENT_HOME");
    coding_local_mcp_invalidate_cache();
}

static void
test_name_validation(void)
{
    char err[128];
    /* Valid names. */
    assert(coding_local_mcp_add_server("demo", "/bin/true", NULL, 0, false, err, sizeof(err)) == 0);
    coding_local_mcp_remove_server("demo", err, sizeof(err));

    /* Empty / NULL names rejected. */
    assert(coding_local_mcp_add_server("", "/bin/true", NULL, 0, false, err, sizeof(err)) == -1);
    assert(strcmp(err, "invalid server name") == 0);
    assert(coding_local_mcp_add_server(NULL, "/bin/true", NULL, 0, false, err, sizeof(err)) == -1);

    /* Route-namespace and path-hostile characters rejected. */
    const char* bad[] = {"has:colon", "has/slash", "has space", "has\ttab", "has\nnewline"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(coding_local_mcp_add_server(bad[i], "/bin/true", NULL, 0, false, err, sizeof(err)) == -1);
        assert(strstr(err, "invalid server name") != NULL);
    }

    /* Over-length name rejected. */
    char big[128];
    memset(big, 'a', 120);
    big[120] = '\0';
    assert(coding_local_mcp_add_server(big, "/bin/true", NULL, 0, false, err, sizeof(err)) == -1);

    /* Missing command/url rejected. */
    assert(coding_local_mcp_add_server("nocommand", "", NULL, 0, false, err, sizeof(err)) == -1);
    assert(strcmp(err, "command or url is required") == 0);
    assert(coding_local_mcp_add_server("nullcmd", NULL, NULL, 0, false, err, sizeof(err)) == -1);
}

static void
test_add_stdio_and_http(void)
{
    char err[128];
    const char* args[] = {"--flag", "value"};
    assert(coding_local_mcp_add_server_ex(
               "stdio_srv", "/usr/bin/python3", args, 2, false,
               NULL, 0, NULL, 0, 9000, err, sizeof(err)) == 0);

    const char* envs[] = {"FOO=bar", "=novalue", "noeq"};
    const char* hdrs[] = {"Authorization: Bearer tok", "  X-Trim  :  v  ", "badheader"};
    assert(coding_local_mcp_add_server_ex(
               "http_srv", "https://example.com/mcp", NULL, 0, true,
               envs, 3, hdrs, 3, 300000, err, sizeof(err)) == 0);

    coding_local_mcp_server_info_t infos[8];
    size_t n = coding_local_mcp_list_servers(NULL, infos, 8);
    assert(n == 2);

    int found_stdio = 0, found_http = 0;
    for (size_t i = 0; i < n; i++) {
        if (strcmp(infos[i].name, "stdio_srv") == 0) {
            found_stdio = 1;
            assert(strcmp(infos[i].transport, "stdio") == 0);
            assert(strcmp(infos[i].target, "/usr/bin/python3") == 0);
            assert(infos[i].enabled == true);
            assert(infos[i].timeout_ms == 9000);
        } else if (strcmp(infos[i].name, "http_srv") == 0) {
            found_http = 1;
            assert(strcmp(infos[i].transport, "http") == 0);
            assert(strcmp(infos[i].target, "https://example.com/mcp") == 0);
            /* An out-of-range timeout clamps to the 15s default. */
            assert(infos[i].timeout_ms == 15000);
        }
    }
    assert(found_stdio && found_http);

    /* Verify the on-disk document kept env/headers (get_server_json returns
     * only the normalized view, so read mcp.json directly). */
    char mcp_path[600];
    snprintf(mcp_path, sizeof(mcp_path), "%s/mcp.json", g_home);
    FILE* f = fopen(mcp_path, "r");
    assert(f != NULL);
    char doc[8192];
    size_t rd = fread(doc, 1, sizeof(doc) - 1, f);
    doc[rd] = '\0';
    fclose(f);
    assert(strstr(doc, "FOO") != NULL);
    assert(strstr(doc, "Bearer tok") != NULL);
    /* Malformed env/header entries were skipped, not stored. */
    assert(strstr(doc, "novalue") == NULL);

    coding_local_mcp_remove_server("stdio_srv", err, sizeof(err));
    coding_local_mcp_remove_server("http_srv", err, sizeof(err));
}

static void
test_update_existing(void)
{
    char err[128];
    assert(coding_local_mcp_add_server("upd", "/bin/echo", NULL, 0, false, err, sizeof(err)) == 0);
    /* Re-adding the same name replaces the entry (http form). */
    assert(coding_local_mcp_add_server("upd", "https://updated.example", NULL, 0, true,
                                       err, sizeof(err)) == 0);
    coding_local_mcp_server_info_t infos[8];
    size_t n = coding_local_mcp_list_servers(NULL, infos, 8);
    assert(n == 1);
    assert(strcmp(infos[0].name, "upd") == 0);
    assert(strcmp(infos[0].transport, "http") == 0);
    assert(strcmp(infos[0].target, "https://updated.example") == 0);
    coding_local_mcp_remove_server("upd", err, sizeof(err));
}

static void
test_set_enabled_and_remove(void)
{
    char err[128];
    assert(coding_local_mcp_add_server("toggle", "/bin/true", NULL, 0, false, err, sizeof(err)) == 0);

    assert(coding_local_mcp_set_enabled("toggle", false, err, sizeof(err)) == 0);
    coding_local_mcp_server_info_t infos[8];
    size_t n = coding_local_mcp_list_servers(NULL, infos, 8);
    assert(n == 1);
    assert(infos[0].enabled == false);

    assert(coding_local_mcp_set_enabled("toggle", true, err, sizeof(err)) == 0);
    n = coding_local_mcp_list_servers(NULL, infos, 8);
    assert(n == 1 && infos[0].enabled == true);

    /* Unknown server: set/remove fail cleanly. */
    assert(coding_local_mcp_set_enabled("ghost", true, err, sizeof(err)) == -1);
    assert(coding_local_mcp_remove_server("ghost", err, sizeof(err)) == -1);
    assert(coding_local_mcp_set_enabled(NULL, true, err, sizeof(err)) == -1);

    assert(coding_local_mcp_remove_server("toggle", err, sizeof(err)) == 0);
    n = coding_local_mcp_list_servers(NULL, infos, 8);
    assert(n == 0);
}

int
main(void)
{
    setup_home();
    test_name_validation();
    test_add_stdio_and_http();
    test_update_existing();
    test_set_enabled_and_remove();
    teardown_home();
    printf("PASS test_local_mcp_store_units\n");
    return 0;
}