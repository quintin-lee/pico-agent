/**
 * @file test_auth_oauth_mock.c
 * @brief Regression tests for the OAuth mock hardening (2026-12-29 security
 *        audit): PICO_AGENT_TEST_OAUTH_MOCK=1 must NOT forge OAuth users in a
 *        production (non-test-mode) process. The mock switch is additionally
 *        gated by config_secret_is_test_mode(), so a stray variable leaking
 *        into a production environment cannot mint sessions.
 *
 * Matrix:
 *   - mock env set + test mode ON  -> mock callback succeeds (harness behavior preserved)
 *   - mock env set + test mode OFF -> mock rejected (code 1002), real exchange path taken
 */
#include "application/auth/usecases.h"
#include "common/db.h"
#include "domain/auth/repository.h"
#include "infrastructure/config/secret.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(void)
{
    char tmpl[] = "/tmp/pico-oauth-mock-XXXXXX";
    char* root = mkdtemp(tmpl);
    assert(root != NULL);
    size_t root_len = strlen(root);
    assert(root_len <= 32);

    /* Isolated SQLite database with the full migration chain. */
    char dsn[64];
    assert(snprintf(dsn, sizeof(dsn), "%.*s/oauth.db", (int)root_len, root) < (int)sizeof(dsn));
    setenv("PICO_AGENT_DB_DRIVER", "sqlite", 1);
    setenv("PICO_AGENT_DB_DSN", dsn, 1);
    /* Neutralize ambient test-mode triggers (GitHub Actions exports CI=true,
     * and CI/PICO_AGENT_TEST flip config_secret_is_test_mode() on via
     * init_test_mode_from_env). Case 1 below needs a genuinely production-like
     * environment, so clear both before the first config_secret_is_test_mode()
     * probe latches s_test_mode_initialized. */
    unsetenv("CI");
    unsetenv("PICO_AGENT_TEST");
    csilk_db_pool_t* pool = NULL;
    assert(db_init(&pool) == 0);
    assert(db_run_migrations(pool) == 0);

    /* Seed one OAuth state per provider so both callbacks reach the mock gate. */
    const char* providers[] = {"github", "oidc"};
    char states[2][64];
    for (int i = 0; i < 2; i++) {
        assert(snprintf(states[i], sizeof(states[i]), "st-%d", i) < 64);
        assert(mf_auth_repo_oauth_state_create(
                   pool, states[i], providers[i], "verifier", "nonce",
                   (int64_t)time(NULL) + 600, (int64_t)time(NULL)) == 0);
    }

    auth_usecase_result_t res = {0};
    csilk_json_t* data = NULL;
    oauth_callback_cmd_t cmd = {
        .provider = "github",
        .code = "mock_code_attacker",
        .state = states[0],
        .username = "attacker",
    };

    /* Case 1: production mode (test mode OFF) — the mock env var must be
     * ignored. The real GitHub exchange then fails (no client configured),
     * proving the mock branch was not taken. */
    setenv("PICO_AGENT_TEST_OAUTH_MOCK", "1", 1);
    config_secret_set_test_mode(false);
    auth_oauth_mock_reset();
    int rc = auth_usecase_oauth_callback(pool, &cmd, &data, &res);
    assert(rc != 0 && res.code == 1002);
    if (data) {
        csilk_json_free(data);
        data = NULL;
    }
    printf("[PASS] mock ignored outside test mode\n");

    /* Case 2: test mode ON — the harness mock still works (state was not
     * consumed by the rejected case above only if consume failed; the mock
     * rejection happens AFTER state consume, so re-seed). */
    assert(mf_auth_repo_oauth_state_create(
               pool, states[0], "github", "verifier", "nonce",
               (int64_t)time(NULL) + 600, (int64_t)time(NULL)) == 0);
    config_secret_set_test_mode(true);
    auth_oauth_mock_reset();
    rc = auth_usecase_oauth_callback(pool, &cmd, &data, &res);
    assert(rc == 0 && res.code == 0);
    assert(data != NULL);
    csilk_json_free(data);
    data = NULL;
    printf("[PASS] mock honored inside test mode\n");

    config_secret_set_test_mode(false);
    auth_oauth_mock_reset();
    unsetenv("PICO_AGENT_TEST_OAUTH_MOCK");

    char cleanup[64];
    assert(snprintf(cleanup, sizeof(cleanup), "rm -rf %.*s", (int)root_len, root) < 64);
    (void)system(cleanup);
    printf("PASS test_auth_oauth_mock\n");
    return 0;
}