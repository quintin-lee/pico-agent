/**
 * @file test_session_fts.c
 * @brief Unit test for the CLI-session FTS5 trigram recall (P1-4).
 *
 * Verifies: save populates the FTS index, search finds a saved marker, and
 * deleting the session clears its FTS rows. Mirrors the temp-store pattern in
 * test_cli_vibe.c (PICO_AGENT_CLI_SESSIONS_DSN → isolated sessions.db).
 */
#include "cli/session/coding_session.h"
#include "cli/session/coding_session_store.h"
#include "csilk/csilk.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char* k_marker = "FTS_UNIQ_MARKER_ZULU";

static size_t
count_rows(csilk_json_t* rows)
{
    if (!rows || !csilk_json_is_array(rows)) {
        return 0;
    }
    return csilk_json_array_size(rows);
}

int
main(void)
{
    char ws[] = "/tmp/pico-fts-ws-XXXXXX";
    char sess[] = "/tmp/pico-fts-sess-XXXXXX";
    assert(mkdtemp(ws) != NULL);
    assert(mkdtemp(sess) != NULL);
    setenv("PICO_AGENT_SESSION_DIR", sess, 1);
    char sess_db[PATH_MAX + 32];
    snprintf(sess_db, sizeof(sess_db), "%s/sessions.db", sess);
    setenv("PICO_AGENT_CLI_SESSIONS_DSN", sess_db, 1);

    /* Build a session meta with a generated (safe) id. */
    pico_cli_session_meta_t m1;
    memset(&m1, 0, sizeof(m1));
    pico_cli_session_generate_id(m1.id, sizeof(m1.id));
    snprintf(m1.workspace_root, sizeof(m1.workspace_root), "%s", ws);
    snprintf(m1.provider, sizeof(m1.provider), "openai");
    snprintf(m1.model, sizeof(m1.model), "gpt-4o-mini");
    m1.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    m1.approval = AI_APPROVAL_ON_REQUEST;
    m1.updated_at = 1700000100;
    m1.message_count = 2;

    /* History with the unique marker in both turns. */
    csilk_json_t* h1 = csilk_json_array();
    csilk_json_t* u1 = csilk_json_object();
    csilk_json_add_string(u1, "role", "user");
    char u1c[128];
    snprintf(u1c, sizeof(u1c), "%s user turn", k_marker);
    csilk_json_add_string(u1, "content", u1c);
    csilk_json_array_append(h1, u1);
    csilk_json_t* a1 = csilk_json_object();
    csilk_json_add_string(a1, "role", "assistant");
    char a1c[128];
    snprintf(a1c, sizeof(a1c), "%s assistant turn", k_marker);
    csilk_json_add_string(a1, "content", a1c);
    csilk_json_array_append(h1, a1);

    assert(pico_cli_session_save(&m1, h1) == 0);
    csilk_json_free(h1);

    /* Search must find the saved marker. */
    csilk_json_t* rows = pico_cli_session_search(k_marker, 8);
    size_t        found = count_rows(rows);
    printf("search found=%zu\n", found);
    assert(found > 0);
    csilk_json_free(rows);

    /* A query that was never stored must return nothing. */
    csilk_json_t* miss = pico_cli_session_search("ZZZ_NEVER_STORED_QQQ", 8);
    assert(count_rows(miss) == 0);
    csilk_json_free(miss);

    /* Deleting the session clears its FTS rows. */
    assert(pico_cli_store_delete(m1.id) == 0);
    csilk_json_t* after = pico_cli_session_search(k_marker, 8);
    size_t        left = count_rows(after);
    printf("after delete left=%zu\n", left);
    assert(left == 0);
    csilk_json_free(after);

    pico_cli_store_shutdown();

    unlink(sess_db);
    rmdir(sess);
    rmdir(ws);
    printf("OK\n");
    return 0;
}
