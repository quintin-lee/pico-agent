#include "cli/exec/coding_cli.h"
#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "cli/session/coding_session_store.h"
#include "cli/tui/coding_tui_priv.h"
#include "services/ai/model/provider.h"
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/web_search_tool.h"
#include "services/ai/tools/web_search_internal.h"
#include "services/ai/policy/permission.h"

#include <assert.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static size_t
strip_ansi_to_buf(const char* src, char* dst, size_t cap)
{
    size_t i = 0, o = 0;
    while (src && src[i] && o + 1 < cap) {
        if (src[i] == '\x1b' && src[i + 1] == '[') {
            i += 2;
            while (src[i] && ((unsigned char)src[i] < 0x40 || (unsigned char)src[i] > 0x7e)) {
                i++;
            }
            if (src[i]) {
                i++;
            }
            continue;
        }
        dst[o++] = src[i++];
    }
    if (cap > 0) {
        dst[o] = '\0';
    }
    return o;
}

typedef struct {
    int saved_fd;
    int rfd;
} stdout_capture_t;

static stdout_capture_t
stdout_capture_begin(void)
{
    stdout_capture_t cap = {.saved_fd = -1, .rfd = -1};
    int              pfd[2];
    fflush(stdout);
    assert(pipe(pfd) == 0);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    }
    cap.saved_fd = dup(STDOUT_FILENO);
    assert(cap.saved_fd >= 0);
    assert(dup2(pfd[1], STDOUT_FILENO) == STDOUT_FILENO);
    close(pfd[1]);
    cap.rfd = pfd[0];
    return cap;
}

static size_t
stdout_capture_end(stdout_capture_t* cap, char* out, size_t out_cap)
{
    fflush(stdout);
    assert(dup2(cap->saved_fd, STDOUT_FILENO) == STDOUT_FILENO);
    close(cap->saved_fd);
    cap->saved_fd = -1;
    size_t total = 0;
    while (total + 1 < out_cap) {
        ssize_t n = read(cap->rfd, out + total, out_cap - 1 - total);
        if (n <= 0) {
            break;
        }
        total += (size_t)n;
    }
    close(cap->rfd);
    cap->rfd = -1;
    if (out_cap > 0) {
        out[total] = '\0';
    }
    return total;
}

static stdout_capture_t
stderr_capture_begin(void)
{
    stdout_capture_t cap = {.saved_fd = -1, .rfd = -1};
    int              pfd[2];
    fflush(stderr);
    assert(pipe(pfd) == 0);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    }
    cap.saved_fd = dup(STDERR_FILENO);
    assert(cap.saved_fd >= 0);
    assert(dup2(pfd[1], STDERR_FILENO) == STDERR_FILENO);
    close(pfd[1]);
    cap.rfd = pfd[0];
    return cap;
}

static size_t
stderr_capture_end(stdout_capture_t* cap, char* out, size_t out_cap)
{
    fflush(stderr);
    assert(dup2(cap->saved_fd, STDERR_FILENO) == STDERR_FILENO);
    close(cap->saved_fd);
    cap->saved_fd = -1;
    size_t total = 0;
    while (total + 1 < out_cap) {
        ssize_t n = read(cap->rfd, out + total, out_cap - 1 - total);
        if (n <= 0) {
            break;
        }
        total += (size_t)n;
    }
    close(cap->rfd);
    cap->rfd = -1;
    if (out_cap > 0) {
        out[total] = '\0';
    }
    return total;
}

static void
restore_env_var(const char* name, const char* saved)
{
    if (saved) {
        setenv(name, saved, 1);
    } else {
        unsetenv(name);
    }
}

static void
write_file(const char* path, const char* content, size_t len)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    if (len > 0) {
        assert(fwrite(content, 1, len, fp) == len);
    }
    fclose(fp);
}

static char*
read_file(const char* path)
{
    FILE* fp = fopen(path, "rb");
    assert(fp != NULL);
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char* buf = (char*)malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t n = (sz > 0) ? fread(buf, 1, (size_t)sz, fp) : 0;
    buf[n] = '\0';
    fclose(fp);
    return buf;
}

int
main(void)
{
    ai_tool_registry_init();
    ai_permission_set_user_role(1, AI_USER_ROLE_ADMIN);

    char tmpl_ws[] = "/tmp/pico-vibe-ws-XXXXXX";
    char* ws = mkdtemp(tmpl_ws);
    assert(ws != NULL);

    char tmpl_sess[] = "/tmp/pico-vibe-sess-XXXXXX";
    char* sess_dir = mkdtemp(tmpl_sess);
    assert(sess_dir != NULL);
    setenv("PICO_AGENT_SESSION_DIR", sess_dir, 1);
    /* Isolate the CLI session SQLite store inside the temp dir (default would be
     * the sibling /tmp/sessions.db, shared across test runs). */
    char sess_db[PATH_MAX + 32];
    snprintf(sess_db, sizeof(sess_db), "%s/sessions.db", sess_dir);
    setenv("PICO_AGENT_CLI_SESSIONS_DSN", sess_db, 1);

    /* Create workspace files */
    char f_a[512], f_bin[512], f_agents[512], d_git[512], d_src[512], f_src[512], f_new[512];
    snprintf(f_a, sizeof(f_a), "%s/alpha.txt", ws);
    snprintf(f_bin, sizeof(f_bin), "%s/blob.bin", ws);
    snprintf(f_agents, sizeof(f_agents), "%s/AGENTS.md", ws);
    snprintf(d_git, sizeof(d_git), "%s/.git", ws);
    snprintf(d_src, sizeof(d_src), "%s/src", ws);
    snprintf(f_src, sizeof(f_src), "%s/src/hello.c", ws);
    snprintf(f_new, sizeof(f_new), "%s/created.txt", ws);
    mkdir(d_git, 0755);
    mkdir(d_src, 0755);

    write_file(f_a, "original alpha\n", 15);
    const char bin_bytes[8] = {'A', 'B', '\0', 'C', 'D', 'E', 'F', 'G'};
    write_file(f_bin, bin_bytes, sizeof(bin_bytes));
    write_file(f_agents, "# Rules\nUNIQUE_AGENTS_MARKER_VIBE\n", 34);
    write_file(f_src, "int main(void) { return 0; }\n", 29);

    /* 1. Session persistence */
    pico_cli_session_meta_t m1;
    memset(&m1, 0, sizeof(m1));
    pico_cli_session_generate_id(m1.id, sizeof(m1.id));
    snprintf(m1.workspace_root, sizeof(m1.workspace_root), "%s", ws);
    snprintf(m1.provider, sizeof(m1.provider), "openai");
    snprintf(m1.model, sizeof(m1.model), "gpt-4o-mini");
    m1.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    m1.approval = AI_APPROVAL_ON_REQUEST;
    m1.updated_at = 1700000100;
    m1.total_tokens = 123;
    m1.prompt_tokens = 70;
    m1.completion_tokens = 40;
    m1.cached_tokens = 10;
    m1.reasoning_tokens = 3;
    m1.total_cost = 0.0123;

    csilk_json_t* h1 = csilk_json_array();
    csilk_json_t* u1 = csilk_json_object();
    csilk_json_add_string(u1, "role", "user");
    csilk_json_add_string(u1, "content", "Fix my build");
    csilk_json_array_append(h1, u1);
    csilk_json_t* a1 = csilk_json_object();
    csilk_json_add_string(a1, "role", "assistant");
    csilk_json_add_string(a1, "content", "Done!");
    csilk_json_array_append(h1, a1);

    assert(pico_cli_session_save(&m1, h1) == 0);
    assert(pico_cli_estimate_history_tokens(h1) > 0);

    char latest_id[64] = {0};
    assert(pico_cli_session_find_latest(ws, latest_id, sizeof(latest_id)) == 0);
    assert(strcmp(latest_id, m1.id) == 0);

    pico_cli_session_meta_t list[4];
    assert(pico_cli_session_list(ws, list, 4) == 1);
    assert(strcmp(list[0].title, "Fix my build") == 0);

    /* Load by prefix */
    char prefix[16];
    snprintf(prefix, sizeof(prefix), "%.10s", m1.id);
    pico_cli_session_meta_t loaded_meta;
    csilk_json_t*           loaded_hist = NULL;
    assert(pico_cli_session_load(prefix, &loaded_meta, &loaded_hist) == 0);
    assert(strcmp(loaded_meta.id, m1.id) == 0);
    assert(loaded_meta.total_tokens == 123);
    /* Token breakdown + cost must survive the SQLite round-trip (the old JSON
     * store dropped these columns on save/load). */
    assert(loaded_meta.prompt_tokens == 70);
    assert(loaded_meta.completion_tokens == 40);
    assert(loaded_meta.cached_tokens == 10);
    assert(loaded_meta.reasoning_tokens == 3);
    assert(loaded_meta.total_cost == 0.0123);
    assert(loaded_meta.message_count == 2);
    /* Message payload order is preserved by seq. */
    assert(csilk_json_array_size(loaded_hist) == 2);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(loaded_hist, 0), "role"), "user") == 0);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(loaded_hist, 1), "role"), "assistant") == 0);
    csilk_json_free(loaded_hist);
    csilk_json_free(h1);

    /* 1b. Re-save preserves created_at, updates stats, and replaces messages. */
    {
        pico_cli_session_meta_t reloaded;
        csilk_json_t*           rhist = NULL;
        assert(pico_cli_session_load(m1.id, &reloaded, &rhist) == 0);
        int64_t orig_created = reloaded.created_at;
        assert(orig_created > 0);
        reloaded.total_tokens = 200;
        /* Replace the history with a single new message. */
        csilk_json_t* nh = csilk_json_array();
        csilk_json_t* nm = csilk_json_object();
        csilk_json_add_string(nm, "role", "user");
        csilk_json_add_string(nm, "content", "updated turn");
        csilk_json_array_append(nh, nm);
        assert(pico_cli_session_save(&reloaded, nh) == 0);
        csilk_json_free(nh);
        pico_cli_session_meta_t after;
        csilk_json_t*           after_hist = NULL;
        assert(pico_cli_session_load(m1.id, &after, &after_hist) == 0);
        assert(after.created_at == orig_created); /* created_at preserved on update */
        assert(after.total_tokens == 200);
        assert(after.message_count == 1);
        assert(csilk_json_array_size(after_hist) == 1);
        assert(strcmp(csilk_json_get_string(csilk_json_array_get(after_hist, 0), "content"),
                       "updated turn") == 0);
        csilk_json_free(after_hist);
        csilk_json_free(rhist);
    }

    /* 2. Undo stack: overwrite + create + restore */
    pico_undo_stack_t undo;
    pico_undo_stack_init(&undo);
    pico_undo_begin_turn(&undo, 2);
    pico_undo_snapshot_file(&undo, ws, "alpha.txt");
    pico_undo_snapshot_file(&undo, ws, "created.txt");
    /* Duplicate snapshot in same turn must keep ORIGINAL content */
    write_file(f_a, "modified once\n", 14);
    pico_undo_snapshot_file(&undo, ws, "alpha.txt");
    write_file(f_a, "modified twice\n", 15);
    write_file(f_new, "brand new\n", 10);
    pico_undo_commit_turn(&undo);

    char   usum[256] = {0};
    size_t hlen = 99;
    int    restored = pico_undo_pop_and_restore(&undo, usum, sizeof(usum), &hlen);
    assert(restored == 2);
    assert(hlen == 2);
    assert(strstr(usum, "alpha.txt") != NULL);
    assert(strstr(usum, "created.txt") != NULL);
    char* a_after = read_file(f_a);
    assert(strcmp(a_after, "original alpha\n") == 0);
    free(a_after);
    assert(access(f_new, F_OK) != 0);

    /* 2b. pico_undo_discard_turn does not push a restorable entry */
    pico_undo_begin_turn(&undo, 2);
    pico_undo_snapshot_file(&undo, ws, "alpha.txt");
    pico_undo_discard_turn(&undo);
    assert(pico_undo_pop_and_restore(&undo, usum, sizeof(usum), &hlen) == 0);
    pico_undo_stack_free(&undo);

    /* 3. @file mention expansion (valid, traversal blocked, binary skipped) */
    char  attached[256] = {0};
    char* expanded = pico_cli_expand_at_mentions(
        ws, "Check @src/hello.c, @blob.bin and @../../etc/passwd please.", attached, sizeof(attached));
    assert(expanded != NULL);
    assert(strstr(expanded, "[REFERENCED FILES]") != NULL);
    assert(strstr(expanded, "int main(void)") != NULL);
    assert(strstr(expanded, "blob.bin") == NULL || strstr(attached, "blob.bin") == NULL);
    assert(strstr(attached, "src/hello.c") != NULL);
    assert(strstr(attached, "passwd") == NULL);
    free(expanded);

    /* 4. Workspace file discovery skips .git */
    char* found[16] = {0};
    size_t fcnt = pico_cli_find_workspace_files(ws, "hello", found, 16);
    assert(fcnt == 1);
    assert(strcmp(found[0], "src/hello.c") == 0);
    free(found[0]);

    /* 4b. Fuzzy subsequence @file matching */
    size_t fz_cnt = pico_cli_find_workspace_files(ws, "shc", found, 16);
    assert(fz_cnt >= 1);
    assert(strcmp(found[0], "src/hello.c") == 0);
    for (size_t i = 0; i < fz_cnt; i++) {
        free(found[i]);
    }

    /* 4c. Persistent input history round-trip */
    assert(pico_cli_history_append("first prompt\nline 2") == 0);
    assert(pico_cli_history_append("first prompt\nline 2") == 0);
    assert(pico_cli_history_append("second prompt") == 0);
    char* hitems[8] = {0};
    size_t hcnt = pico_cli_history_load(hitems, 8);
    assert(hcnt == 2);
    assert(strcmp(hitems[0], "first prompt\nline 2") == 0);
    assert(strcmp(hitems[1], "second prompt") == 0);
    for (size_t i = 0; i < hcnt; i++) {
        free(hitems[i]);
    }

    /* 4d. Legacy history.jsonl is imported once into SQLite (fresh DSN so the
     * import runs against an empty table; consecutive duplicate lines collapse
     * and the original file is kept as a backup). */
    {
        const char* hist_json =
            "{\"text\":\"legacy one\"}\n{\"text\":\"legacy one\"}\n{\"text\":\"legacy two\"}\n";
        char hist_file[PATH_MAX + 32];
        snprintf(hist_file, sizeof(hist_file), "%s/legacy_history.jsonl", sess_dir);
        write_file(hist_file, hist_json, strlen(hist_json));

        char old_dsn[PATH_MAX + 64];
        snprintf(old_dsn, sizeof(old_dsn), "%s", getenv("PICO_AGENT_CLI_SESSIONS_DSN"));
        pico_cli_store_shutdown(); /* force a reopen so the history importer runs */
        char new_dsn[PATH_MAX + 64];
        snprintf(new_dsn, sizeof(new_dsn), "%s/sessions_hist.db", sess_dir);
        setenv("PICO_AGENT_CLI_SESSIONS_DSN", new_dsn, 1);
        setenv("PICO_AGENT_HISTORY_FILE", hist_file, 1);

        char* hist_items2[8] = {0};
        size_t hn = pico_cli_history_load(hist_items2, 8);
        assert(hn == 2);
        assert(strcmp(hist_items2[0], "legacy one") == 0);
        assert(strcmp(hist_items2[1], "legacy two") == 0);
        for (size_t i = 0; i < hn; i++) {
            free(hist_items2[i]);
            hist_items2[i] = NULL;
        }
        /* Append dedups against the most recent entry. */
        assert(pico_cli_history_append("legacy two") == 0);
        assert(pico_cli_history_append("legacy three") == 0);
        hn = pico_cli_history_load(hist_items2, 8);
        assert(hn == 3);
        assert(strcmp(hist_items2[0], "legacy one") == 0);
        assert(strcmp(hist_items2[2], "legacy three") == 0);
        for (size_t i = 0; i < hn; i++) {
            free(hist_items2[i]);
            hist_items2[i] = NULL;
        }
        /* Reopen on the same DSN: the import marker must prevent re-import. */
        pico_cli_store_shutdown();
        hn = pico_cli_history_load(hist_items2, 8);
        assert(hn == 3);
        for (size_t i = 0; i < hn; i++) {
            free(hist_items2[i]);
        }
        assert(access(hist_file, F_OK) == 0); /* original kept as backup */
        pico_cli_store_shutdown();
        setenv("PICO_AGENT_CLI_SESSIONS_DSN", old_dsn, 1);
        unsetenv("PICO_AGENT_HISTORY_FILE");
    }

    /* 5. Tool call & result formatting (no false-positive error on file text containing "error") */
    char tbuf[256];
    pico_cli_format_tool_call("read_file", "{\"path\":\"src/main.c\",\"start_line\":10,\"end_line\":20}", tbuf, sizeof(tbuf));
    assert(strcmp(tbuf, "src/main.c:10-20") == 0);

    bool is_err = true;
    pico_cli_format_tool_result(
        "read_file",
        "{\"path\":\"a.c\",\"start_line\":1,\"end_line\":5,\"total_lines\":50,\"content\":\"if (error) return;\"}",
        tbuf,
        sizeof(tbuf),
        &is_err);
    assert(!is_err);
    assert(strstr(tbuf, "lines 1-5 of 50") != NULL);

    is_err = false;
    pico_cli_format_tool_result(
        "shell_exec",
        "{\"exit_code\":2,\"timed_out\":false,\"cancelled\":false}",
        tbuf,
        sizeof(tbuf),
        &is_err);
    assert(is_err);
    assert(strstr(tbuf, "exit 2") != NULL);

    is_err = false;
    pico_cli_format_tool_result(
        "apply_patch",
        "{\"error\":\"patch_failed\",\"reason\":\"mismatch\"}",
        tbuf,
        sizeof(tbuf),
        &is_err);
    assert(is_err);

    pico_cli_format_tool_call(
        "update_plan",
        "{\"explanation\":\"Phase 4\",\"plan\":[{\"step\":\"A\",\"status\":\"completed\"},{\"step\":\"B\",\"status\":\"in_progress\"},{\"step\":\"C\",\"status\":\"pending\"}]}",
        tbuf,
        sizeof(tbuf));
    assert(strstr(tbuf, "1/3 · B") != NULL);
    assert(strstr(tbuf, "{\"plan\"") == NULL);

    is_err = true;
    pico_cli_format_tool_result(
        "update_plan",
        "{\"ok\":true,\"steps\":3,\"completed\":1}",
        tbuf,
        sizeof(tbuf),
        &is_err);
    assert(!is_err);
    assert(strcmp(tbuf, "1/3 completed") == 0);

    pico_cli_format_tool_call(
        "spawn_agent",
        "{\"role\":\"explorer\",\"task\":\"Analyze C backend:\\n1. src/domain/\\n2. English long-text test\"}",
        tbuf,
        sizeof(tbuf));
    assert(strstr(tbuf, "[explorer]") != NULL);
    assert(strchr(tbuf, '\n') == NULL && strchr(tbuf, '\r') == NULL);

    /* 6. loop_prepare_env prepends system prompt + AGENTS.md when messages[0] is user */
    char cfg_path[512];
    snprintf(cfg_path, sizeof(cfg_path), "%s/ai.json", ws);
    const char* test_cfg =
        "{\"default_provider\":\"ollama\",\"default_model\":\"qwen\",\"system_prompt\":\"SYS_BASE_TEST\","
        "\"providers\":[{\"id\":\"ollama\",\"name\":\"Ollama\",\"driver\":\"ollama\","
        "\"base_url\":\"http://127.0.0.1:11434/v1\",\"models\":[\"qwen\"]}]}";
    write_file(cfg_path, test_cfg, strlen(test_cfg));
    setenv("AI_CONFIG", cfg_path, 1);
    ai_config_provider_init(NULL);

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = 1;
    rctx.enable_coding_tools = true;
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", ws);
    rctx.sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;
    rctx.approval_policy = AI_APPROVAL_ON_REQUEST;
    csilk_json_t* msgs = csilk_json_array();
    csilk_json_t* um = csilk_json_object();
    csilk_json_add_string(um, "role", "user");
    csilk_json_add_string(um, "content", "hello world");
    csilk_json_array_append(msgs, um);
    csilk_json_free(rctx.messages);
    rctx.messages = msgs;

    loop_exec_env_t     env;
    ai_runtime_status_t st = loop_prepare_env(&rctx, NULL, NULL, &env);
    assert(st.code == AI_RUNTIME_ERR_OK);
    assert(env.mc == 2);
    assert(env.msgs[0].role && strcmp(env.msgs[0].role, "system") == 0);
    assert(env.msgs[0].content && strstr(env.msgs[0].content, "SYS_BASE_TEST") != NULL);
    assert(env.msgs[0].content && strstr(env.msgs[0].content, "UNIQUE_AGENTS_MARKER_VIBE") != NULL);
    assert(env.msgs[0].content && strstr(env.msgs[0].content, "[CODING AGENT INSTRUCTIONS]") != NULL);
    assert(env.msgs[1].role && strcmp(env.msgs[1].role, "user") == 0);
    assert(env.msgs[1].content && strcmp(env.msgs[1].content, "hello world") == 0);
    if (env.auto_created_trace && env.trace) {
        ai_trace_destroy(env.trace);
    }
    loop_cleanup_env(&env);
    ai_runtime_context_free(&rctx);
    ai_config_provider_shutdown();

    /* 7. Placeholder API key "REPLACE_WITH_YOUR_API_KEY" falls back to AI_API_KEY */
    ai_provider_t placeholder_prov;
    memset(&placeholder_prov, 0, sizeof(placeholder_prov));
    snprintf(placeholder_prov.id, sizeof(placeholder_prov.id), "openai");
    snprintf(placeholder_prov.driver, sizeof(placeholder_prov.driver), "openai");
    snprintf(placeholder_prov.api_key, sizeof(placeholder_prov.api_key), "REPLACE_WITH_YOUR_API_KEY");
    setenv("AI_API_KEY", "sk-env-fallback-test", 1);
    char resolved_key[128] = {0};
    assert(ai_provider_resolve_api_key(&placeholder_prov, resolved_key, sizeof(resolved_key)) == 0);
    assert(strcmp(resolved_key, "sk-env-fallback-test") == 0);
    unsetenv("AI_API_KEY");
    assert(ai_provider_resolve_api_key(&placeholder_prov, resolved_key, sizeof(resolved_key)) != 0);

    /* 7b. ${ENV_VAR} provider api_key resolves from environment without fallback */
    ai_config_t envkey_cfg;
    const char* envkey_json =
        "{\"default_provider\":\"gateway\",\"default_model\":\"gpt-test\","
        "\"providers\":[{\"id\":\"gateway\",\"name\":\"Gateway\",\"driver\":\"openai\","
        "\"api_key\":\"${GATEWAY_API_KEY}\",\"base_url\":\"https://ai.quintin.top/v1\","
        "\"models\":[\"gpt-test\"]}]}";
    assert(ai_config_load_json(envkey_json, &envkey_cfg) == 0);
    ai_provider_t* envkey_prov = ai_config_default_provider(&envkey_cfg);
    assert(envkey_prov != NULL);
    unsetenv("GATEWAY_API_KEY");
    setenv("AI_API_KEY", "sk-unrelated-fallback-must-not-be-used", 1);
    char envkey_resolved[128] = {0};
    assert(ai_provider_resolve_api_key(envkey_prov, envkey_resolved, sizeof(envkey_resolved)) != 0);
    setenv("GATEWAY_API_KEY", "sk-gateway-env-ref-test", 1);
    assert(ai_provider_resolve_api_key(envkey_prov, envkey_resolved, sizeof(envkey_resolved)) == 0);
    assert(strcmp(envkey_resolved, "sk-gateway-env-ref-test") == 0);
    unsetenv("GATEWAY_API_KEY");
    unsetenv("AI_API_KEY");
    ai_config_free(&envkey_cfg);

    /* 8. Session fork & offline compact_history fallback */
    pico_cli_session_meta_t src_meta;
    memset(&src_meta, 0, sizeof(src_meta));
    pico_cli_session_generate_id(src_meta.id, sizeof(src_meta.id));
    snprintf(src_meta.workspace_root, sizeof(src_meta.workspace_root), "%s", ws);
    csilk_json_t* src_hist = csilk_json_array();
    for (int i = 0; i < 6; i++) {
        csilk_json_t* m = csilk_json_object();
        csilk_json_add_string(m, "role", (i % 2 == 0) ? "user" : "assistant");
        char txt[64];
        snprintf(txt, sizeof(txt), "fork_msg_%d", i);
        csilk_json_add_string(m, "content", txt);
        csilk_json_array_append(src_hist, m);
    }
    assert(pico_cli_session_save(&src_meta, src_hist) == 0);
    pico_cli_session_meta_t forked_meta;
    csilk_json_t*           forked_hist = NULL;
    assert(pico_cli_session_fork(src_meta.id, &forked_meta, &forked_hist) == 0);
    assert(strcmp(forked_meta.id, src_meta.id) != 0);
    assert(forked_hist && csilk_json_array_size(forked_hist) == 6);
    bool used_llm = true;
    assert(pico_cli_compact_history(&forked_hist, "tests", NULL, NULL, false, &used_llm) == 0);
    assert(!used_llm);
    /* 1 summary + 1 assistant bridge (tail starts with user) + 4 kept messages */
    assert(csilk_json_array_size(forked_hist) == 6);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(forked_hist, 0), "role"), "user") ==
           0);
    const char* sum_txt = csilk_json_get_string(csilk_json_array_get(forked_hist, 0), "content");
    assert(sum_txt && strstr(sum_txt, "Compacted conversation summary") != NULL &&
           strstr(sum_txt, "focus: tests") != NULL);
    /* Verify source session untouched */
    csilk_json_t* src_reload = NULL;
    assert(pico_cli_session_load(src_meta.id, NULL, &src_reload) == 0);
    assert(csilk_json_array_size(src_reload) == 6);
    csilk_json_free(src_reload);
    csilk_json_free(forked_hist);
    csilk_json_free(src_hist);

    /* 8b. Same-second session tie-breaking prefers updated_at_ms, then file mtime_ns */
    {
        const char*             ws_tie = "/tmp/pico-tie-ws";
        csilk_json_t*           tie_hist = csilk_json_array();
        pico_cli_session_meta_t meta_a;
        pico_cli_session_meta_t meta_a_loaded;
        pico_cli_session_meta_t meta_b;
        pico_cli_session_meta_t meta_c;
        char                    latest_id[64] = {0};

        memset(&meta_a, 0, sizeof(meta_a));
        snprintf(meta_a.id, sizeof(meta_a.id), "20261223-120000-ffff");
        snprintf(meta_a.workspace_root, sizeof(meta_a.workspace_root), "%s", ws_tie);
        assert(pico_cli_session_save(&meta_a, tie_hist) == 0);
        assert(pico_cli_session_load(meta_a.id, &meta_a_loaded, NULL) == 0);
        assert(meta_a_loaded.updated_at_ms > 0);

        usleep(5000);
        memset(&meta_b, 0, sizeof(meta_b));
        snprintf(meta_b.id, sizeof(meta_b.id), "20261223-120000-0001");
        snprintf(meta_b.workspace_root, sizeof(meta_b.workspace_root), "%s", ws_tie);
        meta_b.updated_at = meta_a_loaded.updated_at;
        meta_b.updated_at_ms = meta_a_loaded.updated_at_ms + 5;
        assert(pico_cli_session_save(&meta_b, tie_hist) == 0);
        assert(pico_cli_session_find_latest(ws_tie, latest_id, sizeof(latest_id)) == 0);
        assert(strcmp(latest_id, "20261223-120000-0001") == 0);

        usleep(5000);
        memset(&meta_c, 0, sizeof(meta_c));
        snprintf(meta_c.id, sizeof(meta_c.id), "20261223-120000-0000");
        snprintf(meta_c.workspace_root, sizeof(meta_c.workspace_root), "%s", ws_tie);
        meta_c.updated_at = meta_a_loaded.updated_at;
        meta_c.updated_at_ms = meta_b.updated_at_ms;
        assert(pico_cli_session_save(&meta_c, tie_hist) == 0);
        assert(pico_cli_session_find_latest(ws_tie, latest_id, sizeof(latest_id)) == 0);
        assert(strcmp(latest_id, "20261223-120000-0000") == 0);

        csilk_json_free(tie_hist);
    }

    /* 9. Real JSON Schema validation for exec --output-schema */
    csilk_json_t* schema = csilk_json_parse(
        "{\"type\":\"object\",\"required\":[\"status\",\"count\"],\"additionalProperties\":false,"
        "\"properties\":{\"status\":{\"type\":\"string\",\"enum\":[\"ok\",\"fail\"]},"
        "\"count\":{\"type\":\"integer\",\"minimum\":1},"
        "\"tags\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}}}");
    char verr[256] = {0};
    assert(schema != NULL);
    assert(pico_cli_validate_json_schema("{\"status\":\"ok\",\"count\":2,\"tags\":[\"a\"]}", schema, verr, sizeof(verr)));
    assert(pico_cli_validate_json_schema("```json\n{\"status\":\"fail\",\"count\":1}\n```", schema, verr, sizeof(verr)));
    assert(!pico_cli_validate_json_schema("{\"status\":\"ok\"}", schema, verr, sizeof(verr)));
    assert(!pico_cli_validate_json_schema("{\"status\":\"bad\",\"count\":2}", schema, verr, sizeof(verr)));
    assert(!pico_cli_validate_json_schema("{\"status\":\"ok\",\"count\":1.5}", schema, verr, sizeof(verr)));
    assert(!pico_cli_validate_json_schema("{\"status\":\"ok\",\"count\":2,\"extra\":true}", schema, verr, sizeof(verr)));
    assert(!pico_cli_validate_json_schema("{\"status\":\"ok\",\"count\":2,\"tags\":[123]}", schema, verr, sizeof(verr)));
    csilk_json_free(schema);

    /* 10. Extended config.json fields & -c overrides */
    char cfg_home[512];
    snprintf(cfg_home, sizeof(cfg_home), "%s/home", ws);
    mkdir(cfg_home, 0700);
    setenv("PICO_AGENT_HOME", cfg_home, 1);
    pico_coding_config_t defcfg;
    pico_coding_config_load(ws, NULL, &defcfg);
    assert(defcfg.tui_mouse_scroll);
    char ext_cfg_path[600];
    snprintf(ext_cfg_path, sizeof(ext_cfg_path), "%s/config.json", cfg_home);
    const char* ext_cfg =
        "{\"web_search\":true,\"auto_compact_pct\":75,\"bell\":true,\"tui_mouse_scroll\":false,"
        "\"notify\":\"echo done\","
        "\"shell_environment_policy\":{\"inherit\":\"none\",\"include\":[\"FOO\"],\"exclude\":[\"BAR\"],\"set\":{\"BAZ\":\"1\"}}}";
    write_file(ext_cfg_path, ext_cfg, strlen(ext_cfg));
    pico_coding_config_t ecfg;
    pico_coding_config_load(ws, NULL, &ecfg);
    assert(ecfg.has_web_search && ecfg.web_search);
    assert(ecfg.auto_compact_pct == 75);
    assert(ecfg.has_bell && ecfg.bell);
    assert(!ecfg.tui_mouse_scroll);
    assert(strcmp(ecfg.notify_cmd, "echo done") == 0);
    assert(ecfg.has_env_policy && ecfg.env_policy.mode == AI_ENV_POLICY_NONE);
    assert(ecfg.env_policy.include_count == 1 && strcmp(ecfg.env_policy.include[0], "FOO") == 0);
    assert(ecfg.env_policy.exclude_count == 1 && strcmp(ecfg.env_policy.exclude[0], "BAR") == 0);
    assert(ecfg.env_policy.set_count == 1 && strcmp(ecfg.env_policy.set_keys[0], "BAZ") == 0);
    assert(pico_coding_config_apply_override(&ecfg, "web_search=false") == 0 && !ecfg.web_search);
    assert(strcmp(ecfg.web_search_mode, "disabled") == 0);
    assert(pico_coding_config_apply_override(&ecfg, "web_search=cached") == 0 && ecfg.web_search);
    assert(strcmp(ecfg.web_search_mode, "cached") == 0);
    assert(pico_coding_config_apply_override(&ecfg, "features.web_search=false") == 0 && !ecfg.web_search);
    assert(strcmp(ecfg.web_search_mode, "disabled") == 0);
    assert(pico_coding_config_apply_override(&ecfg, "features.web_search=true") == 0 && ecfg.web_search);
    assert(strcmp(ecfg.web_search_mode, "live") == 0);
    assert(pico_coding_config_apply_override(&ecfg, "auto_compact_pct=0") == 0 && ecfg.auto_compact_pct == -1);
    assert(pico_coding_config_apply_override(&ecfg, "bell=off") == 0 && !ecfg.bell);
    assert(pico_coding_config_apply_override(&ecfg, "tui_mouse_scroll=on") == 0 && ecfg.tui_mouse_scroll);
    assert(pico_coding_config_apply_override(&ecfg, "tui_mouse_scroll=false") == 0 && !ecfg.tui_mouse_scroll);
    assert(pico_coding_config_apply_override(&ecfg, "tui_mouse_scroll=maybe") != 0);
    assert(pico_coding_config_apply_override(&ecfg, "env_policy=all") == 0 && ecfg.env_policy.mode == AI_ENV_POLICY_ALL);
    assert(pico_coding_config_apply_override(&ecfg, "auto_compact_pct=10") != 0);

    /* 11. Codex config.toml sandbox_workspace_write, project_doc_*, verbosity, hide_agent_reasoning, history */
    char toml_path[600];
    snprintf(toml_path, sizeof(toml_path), "%s/config.toml", cfg_home);
    char extra_dir[512];
    snprintf(extra_dir, sizeof(extra_dir), "%s/extra_wroot", ws);
    mkdir(extra_dir, 0700);
    unlink(ext_cfg_path);
    char toml_body[1024];
    snprintf(toml_body,
             sizeof(toml_body),
             "model_verbosity = \"low\"\n"
             "hide_agent_reasoning = true\n"
             "project_doc_max_bytes = 8192\n"
             "project_doc_fallback_filenames = [\"TEAM_GUIDE.md\"]\n"
             "[sandbox_workspace_write]\n"
             "writable_roots = [\"%s\"]\n"
             "network_access = true\n"
             "[history]\n"
             "persistence = \"none\"\n",
             extra_dir);
    write_file(toml_path, toml_body, strlen(toml_body));
    pico_coding_config_t tcfg;
    pico_coding_config_load(ws, NULL, &tcfg);
    assert(strcmp(tcfg.model_verbosity, "low") == 0);
    assert(tcfg.has_thinking && !tcfg.enable_thinking);
    assert(tcfg.project_doc_max_bytes == 8192);
    assert(tcfg.project_doc_fallback_count == 1 &&
           strcmp(tcfg.project_doc_fallback_filenames[0], "TEAM_GUIDE.md") == 0);
    assert(tcfg.has_sandbox_network && tcfg.sandbox_network_access);
    assert(tcfg.extra_writable_dir_count == 1);
    assert(tcfg.history_disabled);
    assert(pico_coding_config_apply_override(&tcfg, "model_verbosity=high") == 0 &&
           strcmp(tcfg.model_verbosity, "high") == 0);
    assert(pico_coding_config_apply_override(&tcfg, "model_verbosity=bad") != 0);
    assert(pico_coding_config_apply_override(&tcfg, "project_doc_max_bytes=16384") == 0 &&
           tcfg.project_doc_max_bytes == 16384);
    assert(pico_coding_config_apply_override(&tcfg, "project_doc_max_bytes=100") != 0);
    assert(pico_coding_config_apply_override(&tcfg, "sandbox_workspace_write.network_access=false") == 0 &&
           !tcfg.sandbox_network_access);
    assert(pico_coding_config_apply_override(&tcfg, "history.persistence=save-all") == 0 &&
           !tcfg.history_disabled);
    assert(pico_coding_config_apply_override(&tcfg, "hide_agent_reasoning=false") == 0 &&
           tcfg.enable_thinking);

    /* Untrusted workspace must restrict writable_roots and network_access = true */
    char ws_codex_dir[512];
    snprintf(ws_codex_dir, sizeof(ws_codex_dir), "%s/.codex", ws);
    mkdir(ws_codex_dir, 0700);
    char ws_toml_path[600];
    snprintf(ws_toml_path, sizeof(ws_toml_path), "%s/config.toml", ws_codex_dir);
    unlink(toml_path);
    write_file(ws_toml_path, toml_body, strlen(toml_body));
    char terr[256] = {0};
    assert(pico_coding_config_set_trust(ws, false, terr, sizeof(terr)) == 0);
    pico_coding_config_t ucfg;
    pico_coding_config_load(ws, NULL, &ucfg);
    assert(ucfg.workspace_trust_restricted);
    assert(!ucfg.sandbox_network_access);
    assert(ucfg.extra_writable_dir_count == 0);
    unlink(ws_toml_path);
    rmdir(ws_codex_dir);
    unsetenv("PICO_AGENT_HOME");

    /* 12. @file:L2-L3 and @file:2 line-range expansion */
    char range_file[512];
    snprintf(range_file, sizeof(range_file), "%s/lines.txt", ws);
    const char* lines_body = "line_one\nline_two\nline_three\nline_four\n";
    write_file(range_file, lines_body, strlen(lines_body));
    char rsum[256] = {0};
    char* rexp = pico_cli_expand_at_mentions(ws, "Check @lines.txt:L2-L3 and @lines.txt:4.", rsum, sizeof(rsum));
    assert(rexp != NULL);
    assert(strstr(rexp, "--- lines.txt:L2-L3 ---") != NULL);
    assert(strstr(rexp, "   2: line_two\n") != NULL);
    assert(strstr(rexp, "   3: line_three\n") != NULL);
    assert(strstr(rexp, "line_one") == NULL);
    assert(strstr(rexp, "--- lines.txt:L4 ---") != NULL);
    assert(strstr(rexp, "   4: line_four\n") != NULL);
    assert(strstr(rsum, "lines.txt:L2-L3") != NULL && strstr(rsum, "lines.txt:L4") != NULL);
    free(rexp);

    /* 13. User-level ~/.pico-agent/ai.json takes precedence over cwd config/ai.json */
    char user_home_tmpl[] = "/tmp/pico-vibe-home-XXXXXX";
    char* user_home = mkdtemp(user_home_tmpl);
    assert(user_home != NULL);
    char user_cwd_tmpl[] = "/tmp/pico-vibe-cwd-XXXXXX";
    char* user_cwd = mkdtemp(user_cwd_tmpl);
    assert(user_cwd != NULL);
    char user_dir[512];
    char user_cfg[600];
    char user_cwd_dir[512];
    char user_cwd_cfg[600];
    snprintf(user_dir, sizeof(user_dir), "%s/.pico-agent", user_home);
    snprintf(user_cfg, sizeof(user_cfg), "%s/ai.json", user_dir);
    snprintf(user_cwd_dir, sizeof(user_cwd_dir), "%s/config", user_cwd);
    snprintf(user_cwd_cfg, sizeof(user_cwd_cfg), "%s/ai.json", user_cwd_dir);
    assert(mkdir(user_dir, 0700) == 0);
    assert(mkdir(user_cwd_dir, 0755) == 0);
    const char* user_json =
        "{\"default_provider\":\"ollama\",\"default_model\":\"user-model\","
        "\"providers\":[{\"id\":\"ollama\",\"name\":\"Ollama\",\"driver\":\"ollama\","
        "\"base_url\":\"http://127.0.0.1:11434/v1\",\"models\":[\"user-model\"]}]}";
    const char* cwd_json =
        "{\"default_provider\":\"ollama\",\"default_model\":\"cwd-model\","
        "\"providers\":[{\"id\":\"ollama\",\"name\":\"Ollama\",\"driver\":\"ollama\","
        "\"base_url\":\"http://127.0.0.1:11434/v1\",\"models\":[\"cwd-model\"]}]}";
    write_file(user_cfg, user_json, strlen(user_json));
    write_file(user_cwd_cfg, cwd_json, strlen(cwd_json));
    char old_cwd[512];
    assert(getcwd(old_cwd, sizeof(old_cwd)) != NULL);
    char saved_home[512] = {0};
    const char* old_home = getenv("HOME");
    if (old_home && old_home[0]) {
        snprintf(saved_home, sizeof(saved_home), "%s", old_home);
    }
    char saved_ai_config[512] = {0};
    const char* old_ai_config = getenv("AI_CONFIG");
    if (old_ai_config && old_ai_config[0]) {
        snprintf(saved_ai_config, sizeof(saved_ai_config), "%s", old_ai_config);
    }
    unsetenv("AI_CONFIG");
    setenv("HOME", user_home, 1);
    assert(chdir(user_cwd) == 0);
    char init_err[256] = {0};
    assert(pico_local_runtime_init(NULL, init_err, sizeof(init_err)) == 0);
    const char* selected_cfg = getenv("AI_CONFIG");
    assert(selected_cfg != NULL && strstr(selected_cfg, "/.pico-agent/ai.json") != NULL);
    pico_local_runtime_shutdown();
    assert(chdir(old_cwd) == 0);
    if (saved_home[0]) {
        setenv("HOME", saved_home, 1);
    } else {
        unsetenv("HOME");
    }
    if (saved_ai_config[0]) {
        setenv("AI_CONFIG", saved_ai_config, 1);
    } else {
        unsetenv("AI_CONFIG");
    }

    /* 14. Pinned Plan + Subagent dock renderer */
    {
        tui_app_t* dapp = (tui_app_t*)calloc(1, sizeof(tui_app_t));
        assert(dapp != NULL);
        dapp->turn_running = true;
        dapp->turn_plan_active = true;
        snprintf(dapp->active_plan_json,
                 sizeof(dapp->active_plan_json),
                 "{\"explanation\":\"Analyze repo\",\"plan\":["
                 "{\"step\":\"Read layout\",\"status\":\"completed\"},"
                 "{\"step\":\"Explore backend\",\"status\":\"in_progress\"},"
                 "{\"step\":\"Explore frontend\",\"status\":\"pending\"},"
                 "{\"step\":\"Write report\",\"status\":\"pending\"}]}");

        coding_subagent_info_t sa[5];
        memset(sa, 0, sizeof(sa));
        snprintf(sa[0].agent_id, sizeof(sa[0].agent_id), "sa-1");
        snprintf(sa[0].role, sizeof(sa[0].role), "explorer");
        snprintf(sa[0].current_tool, sizeof(sa[0].current_tool), "read_file");
        sa[0].status = CODING_SUBAGENT_RUNNING;
        sa[0].tool_calls_count = 2;
        snprintf(sa[1].agent_id, sizeof(sa[1].agent_id), "sa-2");
        snprintf(sa[1].role, sizeof(sa[1].role), "explorer");
        sa[1].status = CODING_SUBAGENT_RUNNING;
        snprintf(sa[2].agent_id, sizeof(sa[2].agent_id), "sa-3");
        snprintf(sa[2].role, sizeof(sa[2].role), "explorer");
        sa[2].status = CODING_SUBAGENT_RUNNING;
        snprintf(sa[3].agent_id, sizeof(sa[3].agent_id), "sa-4");
        snprintf(sa[3].role, sizeof(sa[3].role), "explorer");
        sa[3].status = CODING_SUBAGENT_COMPLETED;
        /* Prior-turn finished subagent should be ignored */
        snprintf(sa[4].agent_id, sizeof(sa[4].agent_id), "sa-old");
        snprintf(sa[4].role, sizeof(sa[4].role), "worker");
        sa[4].status = CODING_SUBAGENT_COMPLETED;
        snprintf(dapp->turn_ignored_sa_ids[0], sizeof(dapp->turn_ignored_sa_ids[0]), "sa-old");
        dapp->turn_ignored_sa_count = 1;

        vlines_t dl = {0};
        bool     shows_plan = false;
        bool     has_run = false;
        tui_render_build_dock_lines_locked(dapp, sa, 5, &dl, 80, 12, 0, &shows_plan, &has_run);
        assert(shows_plan && has_run);
        assert(dl.count >= 6 && dl.count <= 12);
        bool saw_plan = false;
        bool saw_sa = false;
        bool saw_bot = false;
        bool saw_old = false;
        for (size_t i = 0; i < dl.count; i++) {
            if (strstr(dl.items[i].text, "Plan (1/4)") != NULL) {
                saw_plan = true;
            }
            if (strstr(dl.items[i].text, "Subagents (3 running · 1 done)") != NULL) {
                saw_sa = true;
            }
            if (strstr(dl.items[i].text, "╰─") != NULL) {
                saw_bot = true;
            }
            if (strstr(dl.items[i].text, "sa-old") != NULL) {
                saw_old = true;
            }
        }
        assert(saw_plan && saw_sa && saw_bot && !saw_old);
        vl_free(&dl);

        /* Compact 2-row fallback */
        shows_plan = false;
        has_run = false;
        tui_render_build_dock_lines_locked(dapp, sa, 5, &dl, 80, 2, 1, &shows_plan, &has_run);
        assert(shows_plan && has_run);
        assert(dl.count == 2);
        assert(strstr(dl.items[0].text, "▸ ") != NULL && strstr(dl.items[0].text, "Plan (1/4)") != NULL);
        assert(strstr(dl.items[1].text, "▸ ") != NULL && strstr(dl.items[1].text, "Subagents") != NULL);
        vl_free(&dl);

        /* Narrow width (cols = 40) */
        tui_render_build_dock_lines_locked(dapp, sa, 5, &dl, 40, 8, 2, &shows_plan, &has_run);
        assert(dl.count > 0 && dl.count <= 8);
        vl_free(&dl);

        /* Task finished -> dock hides completely */
        dapp->turn_running = false;
        sa[0].status = CODING_SUBAGENT_COMPLETED;
        sa[1].status = CODING_SUBAGENT_COMPLETED;
        sa[2].status = CODING_SUBAGENT_COMPLETED;
        shows_plan = true;
        has_run = true;
        tui_render_build_dock_lines_locked(dapp, sa, 5, &dl, 80, 12, 0, &shows_plan, &has_run);
        assert(dl.count == 0 && !shows_plan && !has_run);
        vl_free(&dl);
        free(dapp);
    }

    /* 14. Web search/fetch helpers, formatting, previews & transcript head preview */
    {
        char* u1 = pico_ws_mf_ddg_unpack_url(
            "//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.com%2Fdocs%3Fv%3D1&rut=abc");
        assert(u1 && strcmp(u1, "https://example.com/docs?v=1") == 0);
        free(u1);
        char* u2 = pico_ws_mf_ddg_unpack_url("https://example.com/direct");
        assert(u2 && strcmp(u2, "https://example.com/direct") == 0);
        free(u2);
        char* u3 = pico_ws_mf_ddg_unpack_url("//example.com/proto");
        assert(u3 && strcmp(u3, "https://example.com/proto") == 0);
        free(u3);

        const char* ddg_html =
            "<div class=\"result\"><a class=\"result__a\" "
            "href=\"//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.com%2Fone&amp;rut=1\">"
            "Example <b>One</b></a>"
            "<a class=\"result__snippet\">First result snippet here.</a></div>"
            "<div class=\"result\"><a class=\"result__a\" "
            "href=\"https://example.org/two\">Second Title</a>"
            "<div class=\"result__snippet\">Second snippet text.</div></div>";
        csilk_json_t* ddg_res = pico_ws_mf_ddg_html_parse(ddg_html, 5);
        assert(ddg_res && csilk_json_is_array(ddg_res) && csilk_json_array_size(ddg_res) == 2);
        const csilk_json_t* r0 = csilk_json_array_get(ddg_res, 0);
        const csilk_json_t* r1 = csilk_json_array_get(ddg_res, 1);
        assert(strstr(csilk_json_get_string(r0, "title"), "Example") != NULL);
        assert(strstr(csilk_json_get_string(r0, "title"), "One") != NULL);
        assert(strcmp(csilk_json_get_string(r0, "url"), "https://example.com/one") == 0);
        assert(strstr(csilk_json_get_string(r0, "snippet"), "First result") != NULL);
        assert(strcmp(csilk_json_get_string(r1, "title"), "Second Title") == 0);
        assert(strcmp(csilk_json_get_string(r1, "url"), "https://example.org/two") == 0);
        assert(strstr(csilk_json_get_string(r1, "snippet"), "Second snippet") != NULL);
        csilk_json_free(ddg_res);

        char fbuf[384];
        bool ferr = false;
        pico_cli_format_tool_call(
            "fetch_webpage",
            "{\"url\":\"https://example.com/very/long/path/with/many/segments/abcdefghijklmnopqrstuvwxyz/0123456789/abcdefghijklmnopqrstuvwxyz/0123456789/file.md\",\"raw\":true}",
            fbuf,
            sizeof(fbuf));
        assert(strstr(fbuf, "(raw)") != NULL && strlen(fbuf) < 160);

        pico_cli_format_tool_result(
            "web_search",
            "{\"results\":[{\"title\":\"A\",\"url\":\"https://a.test\"},{\"title\":\"B\",\"url\":\"https://b.test\"}],\"source\":\"duckduckgo\",\"cached\":false}",
            fbuf,
            sizeof(fbuf),
            &ferr);
        assert(!ferr && strcmp(fbuf, "2 result(s) [duckduckgo]") == 0);

        pico_cli_format_tool_result(
            "web_search",
            "{\"results\":[{\"title\":\"A\",\"url\":\"https://a.test\"},{\"title\":\"B\",\"url\":\"https://b.test\"}],\"source\":\"duckduckgo\",\"cached\":true}",
            fbuf,
            sizeof(fbuf),
            &ferr);
        assert(!ferr && strcmp(fbuf, "2 result(s) [cached]") == 0);

        pico_cli_format_tool_result(
            "fetch_webpage",
            "{\"title\":\"Landlock Guide\",\"content\":\"hello world\",\"truncated\":true,\"source\":\"direct\"}",
            fbuf,
            sizeof(fbuf),
            &ferr);
        assert(!ferr && strstr(fbuf, "Landlock Guide") != NULL &&
               strstr(fbuf, "11 chars") != NULL &&
               strstr(fbuf, "(truncated)") != NULL &&
               strstr(fbuf, "[direct]") != NULL);

        sbuf_t wout = {0};
        tui_format_web_tool_output(
            "web_search",
            "{\"results\":[{\"title\":\"Alpha\",\"url\":\"https://alpha.test\",\"snippet\":\"Alpha desc\"}]}",
            &wout);
        assert(wout.data && strstr(wout.data, "1. Alpha") != NULL &&
               strstr(wout.data, "https://alpha.test") != NULL &&
               strstr(wout.data, "Alpha desc") != NULL);
        sb_free(&wout);

        tui_format_web_tool_output(
            "fetch_webpage",
            "{\"title\":\"Spec Doc\",\"url\":\"https://spec.test\",\"content_type\":\"text/markdown\",\"content\":\"# Heading\"}",
            &wout);
        assert(wout.data && strstr(wout.data, "Title: Spec Doc") != NULL &&
               strstr(wout.data, "URL: https://spec.test") != NULL &&
               strstr(wout.data, "Type: text/markdown") != NULL &&
               strstr(wout.data, "# Heading") != NULL);
        sb_free(&wout);

        tui_app_t* wapp = (tui_app_t*)calloc(1, sizeof(tui_app_t));
        assert(wapp != NULL);
        size_t idx = tui_add_entry_locked(wapp, ENTRY_TOOL, "web_search", "15 result(s) [duckduckgo]");
        wapp->entries[idx].done = true;
        wapp->entries[idx].always_preview = true;
        for (int li = 1; li <= 15; li++) {
            if (li > 1) {
                sb_append(&wapp->entries[idx].output, "\n");
            }
            sb_printf(&wapp->entries[idx].output, "line %d preview", li);
        }
        vlines_t wvl = {0};
        tui_render_build_transcript_lines_locked(wapp, &wvl, 80, false, false);
        bool saw_top = false;
        bool saw_more = false;
        bool saw_sum = false;
        bool saw_elbow = false;
        for (size_t i = 0; i < wvl.count; i++) {
            if (strstr(wvl.items[i].text, "line 1 preview") != NULL) {
                saw_top = true;
            }
            if (strstr(wvl.items[i].text, "more hidden") != NULL) {
                saw_more = true;
            }
            if (strstr(wvl.items[i].text, "WebSearch") != NULL &&
                strstr(wvl.items[i].text, "15 result(s) [duckduckgo]") != NULL) {
                saw_sum = true;
            }
            if (strstr(wvl.items[i].text, "⎿") != NULL) {
                saw_elbow = true;
            }
        }
        assert(saw_top && saw_more && saw_sum && saw_elbow);
        vl_free(&wvl);
        sb_free(&wapp->entries[idx].text);
        sb_free(&wapp->entries[idx].output);
        free(wapp->entries);
        free(wapp);

        /* Successful shell output stays folded to a single hidden-lines hint
         * until Ctrl+O expands it; the inline exit badge keeps a separator. */
        tui_app_t* shapp = (tui_app_t*)calloc(1, sizeof(tui_app_t));
        assert(shapp != NULL);
        size_t sh_idx = tui_add_entry_locked(shapp, ENTRY_TOOL, "shell_exec", "");
        tui_entry_t* she = &shapp->entries[sh_idx];
        snprintf(she->args, sizeof(she->args), "$ git diff");
        she->done = true;
        she->elapsed_ms = 115;
        she->shell_ok = true;
        sb_append(&she->text, "exit 0 danger-full-access");
        for (int li = 1; li <= 30; li++) {
            sb_printf(&she->output, "diff line %02d\n", li);
        }
        vlines_t shvl = {0};
        tui_render_build_transcript_lines_locked(shapp, &shvl, 140, false, false);
        bool saw_shell_hdr = false, saw_shell_marker = false, saw_shell_line = false;
        int  shell_lines = 0;
        for (size_t i = 0; i < shvl.count; i++) {
            const char* ln = shvl.items[i].text ? shvl.items[i].text : "";
            if (strstr(ln, "Bash") != NULL) {
                shell_lines++;
                if (strstr(ln, "$ git diff") != NULL && strstr(ln, " · ") != NULL &&
                    strstr(ln, "exit") != NULL && strstr(ln, "danger-full-access") != NULL) {
                    saw_shell_hdr = true;
                }
            }
            if (strstr(ln, "30 lines hidden") != NULL && strstr(ln, "Ctrl+O expand") != NULL) {
                saw_shell_marker = true;
                shell_lines++;
            }
            if (strstr(ln, "diff line 01") != NULL) {
                saw_shell_line = true;
            }
        }
        assert(saw_shell_hdr && saw_shell_marker && !saw_shell_line && shell_lines == 2);
        vl_free(&shvl);
        vlines_t shex = {0};
        tui_render_build_transcript_lines_locked(shapp, &shex, 140, false, true);
        bool saw_first = false, saw_last = false;
        for (size_t i = 0; i < shex.count; i++) {
            const char* ln = shex.items[i].text ? shex.items[i].text : "";
            if (strstr(ln, "diff line 01") != NULL) saw_first = true;
            if (strstr(ln, "diff line 30") != NULL) saw_last = true;
        }
        assert(saw_first && saw_last);
        vl_free(&shex);
        sb_free(&she->text);
        sb_free(&she->output);
        free(shapp->entries);
        free(shapp);
    }

    /* 12. Mouse selection, SGR decoding, soft-wrap extraction, highlight & word bounds */
    {
        tui_app_t* mapp = (tui_app_t*)calloc(1, sizeof(tui_app_t));
        assert(mapp != NULL);
        tui_event_t ev;

        /* SGR left down / drag / up with coordinates */
        const char* s_down = "\x1b[<0;12;5M";
        assert(tui_decode_one_event(mapp, s_down, strlen(s_down), &ev, false) == strlen(s_down));
        assert(ev.kind == EV_MOUSE_LEFT_DOWN && ev.mouse_col == 12 && ev.mouse_row == 5);

        const char* s_drag = "\x1b[<32;24;6M";
        assert(tui_decode_one_event(mapp, s_drag, strlen(s_drag), &ev, false) == strlen(s_drag));
        assert(ev.kind == EV_MOUSE_LEFT_DRAG && ev.mouse_col == 24 && ev.mouse_row == 6);

        const char* s_up = "\x1b[<0;24;6m";
        assert(tui_decode_one_event(mapp, s_up, strlen(s_up), &ev, false) == strlen(s_up));
        assert(ev.kind == EV_MOUSE_LEFT_UP && ev.mouse_col == 24 && ev.mouse_row == 6);

        /* SGR overflow and boundary tests */
        const char* s_ovf_col = "\x1b[<0;999999999999;5M";
        assert(tui_decode_one_event(mapp, s_ovf_col, strlen(s_ovf_col), &ev, false) == strlen(s_ovf_col));
        assert(ev.kind == EV_UNKNOWN_SEQ);

        const char* s_ovf_btn = "\x1b[<99999999999;1;1M";
        assert(tui_decode_one_event(mapp, s_ovf_btn, strlen(s_ovf_btn), &ev, false) == strlen(s_ovf_btn));
        assert(ev.kind == EV_UNKNOWN_SEQ);

        const char* s_ovf_row = "\x1b[<0;1;99999999999m";
        assert(tui_decode_one_event(mapp, s_ovf_row, strlen(s_ovf_row), &ev, false) == strlen(s_ovf_row));
        assert(ev.kind == EV_UNKNOWN_SEQ);

        const char* s_col_oob = "\x1b[<0;65536;1M";
        assert(tui_decode_one_event(mapp, s_col_oob, strlen(s_col_oob), &ev, false) == strlen(s_col_oob));
        assert(ev.kind == EV_UNKNOWN_SEQ);

        const char* s_col_max = "\x1b[<0;65535;65535M";
        assert(tui_decode_one_event(mapp, s_col_max, strlen(s_col_max), &ev, false) == strlen(s_col_max));
        assert(ev.kind == EV_MOUSE_LEFT_DOWN && ev.mouse_col == 65535 && ev.mouse_row == 65535);

        /* Wheel up/down and right click */
        const char* s_wup = "\x1b[<64;3;4M";
        assert(tui_decode_one_event(mapp, s_wup, strlen(s_wup), &ev, false) == strlen(s_wup));
        assert(ev.kind == EV_MOUSE_WHEEL_UP && ev.mouse_col == 3 && ev.mouse_row == 4);

        const char* s_wdn = "\x1b[<65;3;4M";
        assert(tui_decode_one_event(mapp, s_wdn, strlen(s_wdn), &ev, false) == strlen(s_wdn));
        assert(ev.kind == EV_MOUSE_WHEEL_DOWN && ev.mouse_col == 3 && ev.mouse_row == 4);

        const char* s_rclick = "\x1b[<2;8;9M";
        assert(tui_decode_one_event(mapp, s_rclick, strlen(s_rclick), &ev, false) == strlen(s_rclick));
        assert(ev.kind == EV_MOUSE_OTHER && ev.mouse_col == 8 && ev.mouse_row == 9);

        /* Legacy X10 mouse press / drag / release */
        const unsigned char x10_down[6] = {'\x1b', '[', 'M', 32 + 0, 32 + 7, 32 + 4};
        assert(tui_decode_one_event(mapp, (const char*)x10_down, 6, &ev, false) == 6);
        assert(ev.kind == EV_MOUSE_LEFT_DOWN && ev.mouse_col == 7 && ev.mouse_row == 4);

        const unsigned char x10_drag[6] = {'\x1b', '[', 'M', 32 + 32, 32 + 10, 32 + 4};
        assert(tui_decode_one_event(mapp, (const char*)x10_drag, 6, &ev, false) == 6);
        assert(ev.kind == EV_MOUSE_LEFT_DRAG && ev.mouse_col == 10 && ev.mouse_row == 4);

        const unsigned char x10_up[6] = {'\x1b', '[', 'M', 32 + 3, 32 + 10, 32 + 4};
        assert(tui_decode_one_event(mapp, (const char*)x10_up, 6, &ev, false) == 6);
        assert(ev.kind == EV_MOUSE_LEFT_UP && ev.mouse_col == 10 && ev.mouse_row == 4);

        /* Single-line ANSI-stripped extraction & reverse drag normalization */
        vlines_t svl = {0};
        vl_push_owned(&svl, strdup("\x1b[32mhello\x1b[0m \x1b[1mworld\x1b[0m   "));
        vl_push_owned(&svl, strdup("second line   "));
        sbuf_t out = {0};
        tui_sel_extract_text(&svl, 0, 6, 0, 10, &out);
        assert(out.data && strcmp(out.data, "world") == 0);

        sb_clear(&out);
        tui_sel_extract_text(&svl, 1, 5, 0, 6, &out);
        assert(out.data && strcmp(out.data, "world\nsecond") == 0);

        sb_clear(&out);
        tui_sel_extract_text(&svl, 1, 0, 1, 30, &out);
        assert(out.data && strcmp(out.data, "second line") == 0);
        vl_free(&svl);

        /* Whitespace selection preservation */
        vlines_t ws_vl = {0};
        vl_push_owned(&ws_vl, strdup("    "));
        vl_push_owned(&ws_vl, strdup("foo_bar   (baz)"));
        vl_push_owned(&ws_vl, strdup("    int x;"));
        sb_clear(&out);
        tui_sel_extract_text(&ws_vl, 0, 0, 0, 3, &out);
        assert(out.data && strcmp(out.data, "    ") == 0);
        sb_clear(&out);
        tui_sel_extract_text(&ws_vl, 1, 7, 1, 9, &out);
        assert(out.data && strcmp(out.data, "   ") == 0);
        sb_clear(&out);
        tui_sel_extract_text(&ws_vl, 2, 0, 2, 3, &out);
        assert(out.data && strcmp(out.data, "    ") == 0);
        vl_free(&ws_vl);

        /* Soft-wrap join without newline and skipping cont_prefix */
        vlines_t wrap_vl = {0};
        vl_push_wrapped_cont(&wrap_vl, "  ", "    ", ANSI_CYAN, "abcdefghij0123456789", 14);
        assert(wrap_vl.count >= 2);
        assert(wrap_vl.items[0].soft_wrapped);
        assert(wrap_vl.items[1].prefix_cols == 4);
        sb_clear(&out);
        tui_sel_extract_text(&wrap_vl, 0, 2, (int)wrap_vl.count - 1, 30, &out);
        assert(out.data && strcmp(out.data, "abcdefghij0123456789") == 0);
        /* Starting selection on continuation line skips continuation prefix */
        sb_clear(&out);
        tui_sel_extract_text(&wrap_vl, 1, 0, 1, 9, &out);
        assert(out.data && out.len > 0);
        assert(strncmp(out.data, "    ", 4) != 0);
        assert(strcmp(out.data, "234567") == 0);
        vl_free(&wrap_vl);

        /* Highlight injection re-applies reverse video after embedded ANSI reset */
        sbuf_t hl = {0};
        tui_sel_append_highlighted_line(&hl, "\x1b[31mabc\x1b[0mdef", 1, 5);
        assert(hl.data != NULL);
        assert(strstr(hl.data, "\x1b[7mbc\x1b[0m\x1b[7mde\x1b[27mf") != NULL);
        sb_free(&hl);

        /* Wide CJK UTF-8 boundary handling (matches pico_tui_run locale setup) */
        const char* prev_loc = setlocale(LC_CTYPE, NULL);
        char*       saved_loc = prev_loc ? strdup(prev_loc) : NULL;
        if (!setlocale(LC_CTYPE, "C.UTF-8")) {
            setlocale(LC_CTYPE, "");
        }
        vlines_t cjk_vl = {0};
        vl_push_owned(&cjk_vl, strdup("a中b"));
        sb_clear(&out);
        tui_sel_extract_text(&cjk_vl, 0, 2, 0, 2, &out);
        assert(out.data && strcmp(out.data, "中") == 0);
        sb_clear(&hl);
        tui_sel_append_highlighted_line(&hl, "a中b", 2, 3);
        assert(hl.data && strcmp(hl.data, "a\x1b[7m中\x1b[27mb") == 0);
        vl_free(&cjk_vl);
        sb_free(&out);
        sb_free(&hl);
        if (saved_loc) {
            setlocale(LC_CTYPE, saved_loc);
            free(saved_loc);
        }

        /* Word bounds classification (word / whitespace / punctuation) */
        int wc0 = -1, wc1 = -1;
        assert(tui_sel_find_word_bounds("foo_bar   (baz)", 4, &wc0, &wc1));
        assert(wc0 == 0 && wc1 == 6);
        assert(tui_sel_find_word_bounds("foo_bar   (baz)", 8, &wc0, &wc1));
        assert(wc0 == 7 && wc1 == 9);
        assert(tui_sel_find_word_bounds("foo_bar   (baz)", 10, &wc0, &wc1));
        assert(wc0 == 10 && wc1 == 10);
        assert(tui_sel_find_word_bounds("foo_bar   (baz)", 12, &wc0, &wc1));
        assert(wc0 == 11 && wc1 == 13);
        assert(!tui_sel_find_word_bounds("foo_bar", 20, &wc0, &wc1));

        /* pico_cli_osc52_copy() plain vs tmux DCS passthrough */
        const char* orig_tmux = getenv("TMUX");
        char*       saved_tmux = orig_tmux ? strdup(orig_tmux) : NULL;
        const char* orig_disp = getenv("DISPLAY");
        char*       saved_disp = orig_disp ? strdup(orig_disp) : NULL;
        const char* orig_wl = getenv("WAYLAND_DISPLAY");
        char*       saved_wl = orig_wl ? strdup(orig_wl) : NULL;
        char        cap_buf[256];

        unsetenv("TMUX");
        stdout_capture_t cap = stdout_capture_begin();
        pico_cli_osc52_copy("hi", 2);
        stdout_capture_end(&cap, cap_buf, sizeof(cap_buf));
        assert(strcmp(cap_buf, "\x1b]52;c;aGk=\x07") == 0);

        setenv("TMUX", "/tmp/tmux-1000/default,1,0", 1);
        cap = stdout_capture_begin();
        pico_cli_osc52_copy("hi", 2);
        stdout_capture_end(&cap, cap_buf, sizeof(cap_buf));
        assert(strcmp(cap_buf, "\x1bPtmux;\x1b\x1b]52;c;aGk=\x07\x1b\\") == 0);
        restore_env_var("TMUX", saved_tmux);

        /* Selection state machine tests (down / drag / up, multi-click, auto-scroll) */
        unsetenv("DISPLAY");
        unsetenv("WAYLAND_DISPLAY");
        pthread_mutex_init(&mapp->state_lock, NULL);
        mapp->cols = 80;
        mapp->rows = 24;
        tui_add_entry_locked(mapp, ENTRY_SYSTEM, "", "x foo_bar baz");
        for (int li = 1; li <= 8; li++) {
            char msg[64];
            snprintf(msg, sizeof(msg), "line %d content", li);
            tui_add_entry_locked(mapp, ENTRY_SYSTEM, "", msg);
        }
        vlines_t tvl = {0};
        tui_render_build_transcript_lines_locked(mapp, &tvl, 80, false, false);
        assert(tvl.count >= 6);
        int target_line = -1;
        int col_x = -1, col_foo = -1, col_baz = -1, line_end_col = 0;
        for (size_t i = 0; i < tvl.count; i++) {
            char plain[256];
            strip_ansi_to_buf(tvl.items[i].text, plain, sizeof(plain));
            const char* p = strstr(plain, "x foo_bar baz");
            if (p) {
                target_line = (int)i;
                col_x = (int)(p - plain);
                col_foo = col_x + 2;
                col_baz = col_x + 10;
                line_end_col = (int)strlen(plain);
                break;
            }
        }
        assert(target_line >= 0);
        vl_free(&tvl);

        mapp->view_top_row = 3;
        mapp->view_rows = 4;
        mapp->view_start_line = target_line;
        mapp->view_total_lines = 9;
        mapp->view_has_scroll_bar = false;
        mapp->scroll_offset = 1;
        mapp->last_max_scroll = 5;
        int trow = mapp->view_top_row;

        /* (a) Drag away then back to anchor clears sel_active; release copies nothing */
        mapp->toast_msg[0] = '\0';
        cap = stdout_capture_begin();
        tui_sel_on_mouse_down(mapp, col_foo + 1, trow);
        tui_sel_on_mouse_drag(mapp, col_foo + 5, trow);
        assert(mapp->sel_active);
        tui_sel_on_mouse_drag(mapp, col_foo + 1, trow);
        assert(!mapp->sel_active);
        tui_sel_on_mouse_up(mapp, col_foo + 1, trow);
        stdout_capture_end(&cap, cap_buf, sizeof(cap_buf));
        assert(cap_buf[0] == '\0');
        assert(mapp->toast_msg[0] == '\0');

        /* (b) Drag away then release directly at anchor copies nothing */
        mapp->toast_msg[0] = '\0';
        mapp->sel_last_click_ms = 0;
        cap = stdout_capture_begin();
        tui_sel_on_mouse_down(mapp, col_foo + 1, trow);
        tui_sel_on_mouse_drag(mapp, col_foo + 5, trow);
        tui_sel_on_mouse_up(mapp, col_foo + 1, trow);
        stdout_capture_end(&cap, cap_buf, sizeof(cap_buf));
        assert(cap_buf[0] == '\0');
        assert(mapp->toast_msg[0] == '\0');

        /* (c) Normal drag -> release emits OSC52 + Copied toast */
        mapp->toast_msg[0] = '\0';
        mapp->sel_last_click_ms = 0;
        cap = stdout_capture_begin();
        tui_sel_on_mouse_down(mapp, col_foo + 1, trow);
        tui_sel_on_mouse_drag(mapp, col_foo + 7, trow);
        tui_sel_on_mouse_up(mapp, col_foo + 7, trow);
        stdout_capture_end(&cap, cap_buf, sizeof(cap_buf));
        assert(strstr(cap_buf, "\x1b]52;c;Zm9vX2Jhcg==\x07") != NULL); /* base64("foo_bar") */
        assert(strstr(mapp->toast_msg, "Copied 7 chars") != NULL);

        /* (d1) Double-click on multi-char word "foo_bar" */
        mapp->toast_msg[0] = '\0';
        mapp->sel_last_click_ms = 0;
        tui_sel_on_mouse_down(mapp, col_foo + 3, trow);
        tui_sel_on_mouse_up(mapp, col_foo + 3, trow);
        tui_sel_on_mouse_down(mapp, col_foo + 3, trow);
        assert(mapp->sel_click_count == 2 && mapp->sel_active);
        cap = stdout_capture_begin();
        tui_sel_on_mouse_up(mapp, col_foo + 3, trow);
        stdout_capture_end(&cap, cap_buf, sizeof(cap_buf));
        assert(strstr(cap_buf, "\x1b]52;c;Zm9vX2Jhcg==\x07") != NULL);
        assert(strstr(mapp->toast_msg, "Copied 7 chars") != NULL);

        /* (d2) Double-click on 1-char word "x" preserves sel_active and copies "x" */
        mapp->toast_msg[0] = '\0';
        mapp->sel_last_click_ms = 0;
        tui_sel_on_mouse_down(mapp, col_x + 1, trow);
        tui_sel_on_mouse_up(mapp, col_x + 1, trow);
        tui_sel_on_mouse_down(mapp, col_x + 1, trow);
        assert(mapp->sel_click_count == 2 && mapp->sel_active);
        cap = stdout_capture_begin();
        tui_sel_on_mouse_up(mapp, col_x + 1, trow);
        stdout_capture_end(&cap, cap_buf, sizeof(cap_buf));
        assert(strstr(cap_buf, "\x1b]52;c;eA==\x07") != NULL); /* base64("x") */
        assert(strstr(mapp->toast_msg, "Copied 1 chars") != NULL);

        /* (e) Triple-click selects whole line */
        mapp->toast_msg[0] = '\0';
        mapp->sel_last_click_ms = 0;
        cap = stdout_capture_begin();
        tui_sel_on_mouse_down(mapp, col_baz + 1, trow);
        tui_sel_on_mouse_up(mapp, col_baz + 1, trow);
        tui_sel_on_mouse_down(mapp, col_baz + 1, trow);
        tui_sel_on_mouse_up(mapp, col_baz + 1, trow);
        stdout_capture_end(&cap, cap_buf, sizeof(cap_buf));
        tui_sel_on_mouse_down(mapp, col_baz + 1, trow);
        assert(mapp->sel_click_count == 3 && mapp->sel_active);
        cap = stdout_capture_begin();
        tui_sel_on_mouse_up(mapp, col_baz + 1, trow);
        stdout_capture_end(&cap, cap_buf, sizeof(cap_buf));
        assert(strstr(cap_buf, "\x1b]52;c;eCBmb29fYmFyIGJheg==\x07") != NULL); /* base64("x foo_bar baz") */

        /* (f) Click timeout expiry resets sel_click_count to 1 */
        mapp->sel_last_click_ms -= 500;
        tui_sel_on_mouse_down(mapp, col_baz + 1, trow);
        assert(mapp->sel_click_count == 1);
        tui_sel_on_mouse_up(mapp, col_baz + 1, trow);

        /* (g) Edge auto-scroll during drag above top and below bottom */
        mapp->view_start_line = 2;
        mapp->scroll_offset = 1;
        mapp->last_max_scroll = 5;
        tui_sel_on_mouse_down(mapp, 3, mapp->view_top_row);
        tui_sel_on_mouse_drag(mapp, 3, mapp->view_top_row - 1);
        assert(mapp->scroll_offset == 2 && mapp->view_start_line == 1);
        assert(mapp->sel_end_line == 1);
        tui_sel_on_mouse_drag(mapp, 3, mapp->view_top_row + mapp->view_rows);
        assert(mapp->scroll_offset == 1 && mapp->view_start_line == 2);
        assert(mapp->sel_end_line == 5);
        tui_sel_clear(mapp);

        /* (h) Empty selection strictly past end of line shows "Nothing to copy" toast */
        mapp->view_start_line = target_line;
        mapp->toast_msg[0] = '\0';
        mapp->sel_last_click_ms = 0;
        cap = stdout_capture_begin();
        tui_sel_on_mouse_down(mapp, line_end_col + 5, trow);
        tui_sel_on_mouse_drag(mapp, line_end_col + 10, trow);
        tui_sel_on_mouse_up(mapp, line_end_col + 10, trow);
        stdout_capture_end(&cap, cap_buf, sizeof(cap_buf));
        assert(cap_buf[0] == '\0');
        assert(strstr(mapp->toast_msg, "Nothing to copy") != NULL);

        tui_clip_shutdown(mapp);
        for (size_t i = 0; i < mapp->entry_count; i++) {
            sb_free(&mapp->entries[i].text);
            sb_free(&mapp->entries[i].output);
        }
        free(mapp->entries);
        pthread_mutex_destroy(&mapp->state_lock);

        restore_env_var("DISPLAY", saved_disp);
        restore_env_var("WAYLAND_DISPLAY", saved_wl);
        free(saved_tmux);
        free(saved_disp);
        free(saved_wl);

        free(mapp);
    }

    /* 17. Built-in TUI theme palettes, aliases, mono safety & rendering */
    {
        size_t             tcnt = 0;
        const tui_theme_t* list = tui_theme_list(&tcnt);
        assert(list != NULL && tcnt == 10);
        for (size_t i = 0; i < tcnt; i++) {
            const tui_theme_t* t = &list[i];
            assert(t->name && t->name[0] && t->desc && t->desc[0]);
            for (size_t j = i + 1; j < tcnt; j++) {
                assert(strcmp(t->name, list[j].name) != 0);
            }
            const char* tokens[] = {
                t->bg_header, t->header_fg, t->bg_selected, t->bg_hint,
                t->border, t->border_dim, t->divider,
                t->accent, t->accent_bold, t->secondary, t->text, t->text_bold, t->muted,
                t->agent, t->user, t->success, t->warning, t->error, t->error_bold, t->info,
                t->code_keyword, t->code_string, t->code_comment, t->code_number, t->code_key, t->code_plain,
            };
            for (size_t k = 0; k < sizeof(tokens) / sizeof(tokens[0]); k++) {
                assert(tokens[k] != NULL);
                assert(strstr(tokens[k], "\x1b[0m") == NULL);
                if (t->is_mono) {
                    assert(strstr(tokens[k], "\x1b[3") == NULL);
                    assert(strstr(tokens[k], "\x1b[4") == NULL);
                    assert(strstr(tokens[k], "\x1b[9") == NULL);
                    assert(strstr(tokens[k], "38;") == NULL);
                    assert(strstr(tokens[k], "48;") == NULL);
                }
            }
        }
        assert(strcmp(tui_theme_normalize("default"), "codex") == 0);
        assert(strcmp(tui_theme_normalize("DRACULA"), "dracula") == 0);
        assert(strcmp(tui_theme_normalize("tokyo-night"), "tokyonight") == 0);
        assert(strcmp(tui_theme_normalize("tokyo_night"), "tokyonight") == 0);
        assert(strcmp(tui_theme_normalize("catppuccin-mocha"), "catppuccin") == 0);
        assert(strcmp(tui_theme_normalize("mocha"), "catppuccin") == 0);
        assert(strcmp(tui_theme_normalize("gruvbox-dark"), "gruvbox") == 0);
        assert(strcmp(tui_theme_normalize("one-dark"), "onedark") == 0);
        assert(strcmp(tui_theme_normalize("solarized-dark"), "solarized") == 0);
        assert(strcmp(tui_theme_normalize("daylight"), "light") == 0);
        assert(strcmp(tui_theme_normalize("no-color"), "mono") == 0);
        assert(tui_theme_normalize("nonexistent") == NULL);
        assert(strcmp(tui_theme_get(NULL)->name, "codex") == 0);
        assert(strcmp(tui_theme_get("")->name, "codex") == 0);
        assert(strcmp(tui_theme_get("nope")->name, "codex") == 0);

        char tnames[256];
        tui_theme_format_names(tnames, sizeof(tnames), "|");
        assert(strstr(tnames, "codex") != NULL && strstr(tnames, "dracula") != NULL &&
               strstr(tnames, "light") != NULL && strstr(tnames, "mono") != NULL);

        tui_app_t* tapp = (tui_app_t*)calloc(1, sizeof(tui_app_t));
        assert(tapp != NULL);
        pthread_mutex_init(&tapp->state_lock, NULL);
        snprintf(tapp->workspace_root, sizeof(tapp->workspace_root), "/tmp/theme-ws");
        snprintf(tapp->provider, sizeof(tapp->provider), "openai");
        snprintf(tapp->model, sizeof(tapp->model), "gpt-5");
        tui_add_entry_locked(tapp, ENTRY_BANNER, "", "");
        tui_add_entry_locked(tapp, ENTRY_USER, "", "hello theme");
        tui_add_entry_locked(tapp, ENTRY_ASSISTANT, "", "# Title\n\n```c\nint x = 1; // hi\n```");
        tui_add_entry_locked(tapp, ENTRY_DIFF, "a.c", "@@ -1 +1 @@\n-old\n+new\n");
        tui_add_entry_locked(tapp, ENTRY_PLAN, "", "{\"plan\":[{\"step\":\"s1\",\"status\":\"in_progress\"}]}");
        size_t ti = tui_add_entry_locked(tapp, ENTRY_TOOL, "read_file", "ok");
        tapp->entries[ti].done = true;
        tui_add_entry_locked(tapp, ENTRY_ERROR, "Error", "boom");
        tapp->turn_running = true;
        tapp->turn_plan_active = true;
        snprintf(tapp->active_plan_json, sizeof(tapp->active_plan_json),
                 "{\"plan\":[{\"step\":\"s1\",\"status\":\"in_progress\"}]}");

        const char* check_themes[3] = {"dracula", "light", "mono"};
        for (int ci = 0; ci < 3; ci++) {
            snprintf(tapp->theme, sizeof(tapp->theme), "%s", check_themes[ci]);
            vlines_t tvl = {0};
            tui_render_build_transcript_lines_locked(tapp, &tvl, 80, false, true);
            assert(tvl.count > 0);
            bool saw_drac = false;
            bool saw_light = false;
            for (size_t i = 0; i < tvl.count; i++) {
                const char* ln = tvl.items[i].text ? tvl.items[i].text : "";
                if (ci == 0 && strstr(ln, "38;5;141m")) saw_drac = true;
                if (ci == 1) {
                    if (strstr(ln, "38;5;25m")) saw_light = true;
                    assert(strstr(ln, "\x1b[37m") == NULL);
                }
                if (ci == 2) {
                    assert(strstr(ln, "\x1b[3") == NULL);
                    assert(strstr(ln, "\x1b[4") == NULL);
                    assert(strstr(ln, "38;") == NULL);
                    assert(strstr(ln, "48;") == NULL);
                }
            }
            if (ci == 0) assert(saw_drac);
            if (ci == 1) assert(saw_light);
            vl_free(&tvl);

            vlines_t dl = {0};
            bool sp = false, hr = false;
            tui_render_build_dock_lines_locked(tapp, NULL, 0, &dl, 80, 8, 0, &sp, &hr);
            assert(dl.count > 0);
            if (ci == 2) {
                for (size_t i = 0; i < dl.count; i++) {
                    const char* ln = dl.items[i].text ? dl.items[i].text : "";
                    assert(strstr(ln, "\x1b[3") == NULL && strstr(ln, "38;") == NULL);
                }
            }
            vl_free(&dl);
        }

        snprintf(tapp->theme, sizeof(tapp->theme), "dracula");
        tui_modal_open_theme(tapp);
        assert(tapp->modal_kind == MODAL_THEME && tapp->modal_count == 10);
        vlines_t ovl = {0};
        int cur_col = 0;
        tui_render_build_overlay_lines_locked(tapp, &ovl, 80, tui_theme_for_app(tapp), &cur_col);
        assert(ovl.count >= 4);
        bool saw_swatch = false;
        for (size_t i = 0; i < ovl.count; i++) {
            if (strstr(ovl.items[i].text, "●") != NULL) {
                saw_swatch = true;
            }
        }
        assert(saw_swatch);
        vl_free(&ovl);
        tui_modal_close(tapp);
        free(tapp->modal_items);

        for (size_t i = 0; i < tapp->entry_count; i++) {
            sb_free(&tapp->entries[i].text);
            sb_free(&tapp->entries[i].output);
        }
        free(tapp->entries);
        pthread_mutex_destroy(&tapp->state_lock);
        free(tapp);
    }

    /* Tool display metadata, extended formatters, live exploration grouping & run_checks preview */
    {
        char vbuf[96];
        assert(strcmp(pico_cli_tool_display_verb("read_file", vbuf, sizeof(vbuf)), "Read") == 0);
        assert(strcmp(pico_cli_tool_display_verb("find_files", vbuf, sizeof(vbuf)), "Find") == 0);
        assert(strcmp(pico_cli_tool_display_verb("apply_patch", vbuf, sizeof(vbuf)), "Edit") == 0);
        assert(strcmp(pico_cli_tool_display_verb("shell_exec", vbuf, sizeof(vbuf)), "Bash") == 0);
        assert(strcmp(pico_cli_tool_display_verb("mcp__github__list_issues", vbuf, sizeof(vbuf)),
                      "MCP github/list_issues") == 0);
        assert(pico_cli_tool_category("find_files") == PICO_TOOL_CAT_EXPLORE);
        assert(pico_cli_tool_category("run_checks") == PICO_TOOL_CAT_CHECK);
        assert(pico_cli_tool_category("mcp__github__list_issues") == PICO_TOOL_CAT_MCP);

        char dbuf[32];
        pico_cli_format_duration_ms(-1, dbuf, sizeof(dbuf));
        assert(dbuf[0] == '\0');
        pico_cli_format_duration_ms(42, dbuf, sizeof(dbuf));
        assert(strcmp(dbuf, "42ms") == 0);
        pico_cli_format_duration_ms(1250, dbuf, sizeof(dbuf));
        assert(strcmp(dbuf, "1.2s") == 0 || strcmp(dbuf, "1.3s") == 0);
        pico_cli_format_duration_ms(65000, dbuf, sizeof(dbuf));
        assert(strcmp(dbuf, "1m05s") == 0);

        char fbuf[256];
        bool ferr = false;
        pico_cli_format_tool_call("find_files", "{\"pattern\":\"*.c\",\"path\":\"src\"}", fbuf, sizeof(fbuf));
        assert(strcmp(fbuf, "\"*.c\" in src") == 0);
        pico_cli_format_tool_result("find_files", "{\"files\":[\"a.c\",\"b.c\"],\"truncated\":true}", fbuf, sizeof(fbuf), &ferr);
        assert(!ferr && strcmp(fbuf, "2 file(s) (truncated)") == 0);

        pico_cli_format_tool_call("file_outline", "{\"paths\":[\"src/main.c\"]}", fbuf, sizeof(fbuf));
        assert(strcmp(fbuf, "src/main.c") == 0);
        pico_cli_format_tool_call("run_checks", "{\"commands\":[{\"name\":\"build\"},{\"name\":\"test\"}]}", fbuf, sizeof(fbuf));
        assert(strcmp(fbuf, "build, test") == 0);
        pico_cli_format_tool_result("run_checks", "{\"passed\":1,\"failed\":1,\"skipped\":2,\"cancelled\":false}", fbuf, sizeof(fbuf), &ferr);
        assert(ferr && strstr(fbuf, "1 passed, 1 failed, 2 skipped") != NULL);

        pico_cli_format_tool_call("request_user_input", "{\"questions\":[{\"header\":\"Mode\"}]}", fbuf, sizeof(fbuf));
        assert(strcmp(fbuf, "Mode") == 0);
        pico_cli_format_tool_call("save_memory", "{\"scope\":\"global\",\"category\":\"style\",\"content\":\"use C23\"}", fbuf, sizeof(fbuf));
        assert(strstr(fbuf, "[global/style] use C23") != NULL);
        pico_cli_format_tool_call("read_mcp_resource", "{\"server\":\"docs\",\"uri\":\"file://a\"}", fbuf, sizeof(fbuf));
        assert(strcmp(fbuf, "docs file://a") == 0);
        pico_cli_format_tool_call("send_input", "{\"id\":\"sa_1\",\"message\":\"hi\"}", fbuf, sizeof(fbuf));
        assert(strcmp(fbuf, "sa_1: hi") == 0);
        pico_cli_format_tool_call("wait", "{\"ids\":[\"sa_1\",\"sa_2\"]}", fbuf, sizeof(fbuf));
        assert(strcmp(fbuf, "2 agent(s)") == 0);
        pico_cli_format_tool_call("resume_agent", "{\"id\":\"sa_2\",\"message\":\"go\"}", fbuf, sizeof(fbuf));
        assert(strcmp(fbuf, "sa_2: go") == 0);
        pico_cli_format_tool_result("foo_tool", "{\"ok\":false,\"message\":\"denied\"}", fbuf, sizeof(fbuf), &ferr);
        assert(ferr && strcmp(fbuf, "denied") == 0);

        sbuf_t cout = {0};
        tui_format_run_checks_output(
            "{\"results\":[{\"name\":\"build\",\"passed\":true,\"duration_ms\":120},"
            "{\"name\":\"unit\",\"passed\":false,\"exit_code\":1,\"duration_ms\":45,\"stderr\":\"boom line\\n\"},"
            "{\"name\":\"lint\",\"skipped\":true}]}",
            &cout);
        assert(cout.data && strstr(cout.data, "PASS build (120ms)") != NULL &&
               strstr(cout.data, "FAIL unit (exit 1, 45ms)") != NULL &&
               strstr(cout.data, "boom line") != NULL &&
               strstr(cout.data, "SKIP lint") != NULL);
        sb_free(&cout);

        tui_app_t* gapp = (tui_app_t*)calloc(1, sizeof(tui_app_t));
        assert(gapp != NULL);
        gapp->spinner_idx = 2;
        size_t i0 = tui_add_entry_locked(gapp, ENTRY_TOOL, "read_file", "lines 1-5 of 10");
        gapp->entries[i0].done = true;
        gapp->entries[i0].elapsed_ms = 12;
        size_t i1 = tui_add_entry_locked(gapp, ENTRY_TOOL, "find_files", "");
        gapp->entries[i1].done = false;
        snprintf(gapp->entries[i1].args, sizeof(gapp->entries[i1].args), "\"*.c\" in src");
        size_t i2 = tui_add_entry_locked(gapp, ENTRY_TOOL, "shell_exec", "exit 2");
        gapp->entries[i2].done = true;
        gapp->entries[i2].is_err = true;
        sb_append(&gapp->entries[i2].output, "bad flag");
        size_t i3 = tui_add_entry_locked(gapp, ENTRY_TOOL, "apply_patch", "+3 -1 lines");
        gapp->entries[i3].done = true;
        gapp->entries[i3].elapsed_ms = 8;

        vlines_t gvl = {0};
        tui_render_build_transcript_lines_locked(gapp, &gvl, 100, false, false);
        bool saw_exploring = false, saw_active_sub = false, saw_err = false, saw_edit_stats = false, saw_spin = false;
        for (size_t i = 0; i < gvl.count; i++) {
            const char* ln = gvl.items[i].text ? gvl.items[i].text : "";
            if (strstr(ln, "Exploring 1 read, 1 find") != NULL) saw_exploring = true;
            if (strstr(ln, "⠹") != NULL) saw_spin = true;
            if (strstr(ln, "⎿") != NULL && strstr(ln, "Find") != NULL) saw_active_sub = true;
            if (strstr(ln, "✗") != NULL && strstr(ln, "Bash") != NULL) saw_err = true;
            if (strstr(ln, "Edit") != NULL && strstr(ln, "+3") != NULL && strstr(ln, "-1") != NULL) saw_edit_stats = true;
        }
        assert(saw_exploring && saw_spin && saw_active_sub && saw_err && saw_edit_stats);
        vl_free(&gvl);

        /* Error breaks exploration group */
        gapp->entries[i1].done = true;
        gapp->entries[i1].is_err = true;
        gvl = (vlines_t){0};
        tui_render_build_transcript_lines_locked(gapp, &gvl, 100, false, false);
        bool saw_explored_broken = false, saw_find_err = false;
        for (size_t i = 0; i < gvl.count; i++) {
            const char* ln = gvl.items[i].text ? gvl.items[i].text : "";
            if (strstr(ln, "Explored ") != NULL) saw_explored_broken = true;
            if (strstr(ln, "✗") != NULL && strstr(ln, "Find") != NULL) saw_find_err = true;
        }
        assert(!saw_explored_broken && saw_find_err);
        vl_free(&gvl);

        for (size_t i = 0; i < gapp->entry_count; i++) {
            sb_free(&gapp->entries[i].text);
            sb_free(&gapp->entries[i].output);
        }
        free(gapp->entries);
        free(gapp);
    }

    /* Thinking is rendered in plain CLI output when enabled and in TUI by default */
    {
        char               tbuf[256];
        cli_stream_state_t tst = {0};
        tst.show_thinking = true;
        stdout_capture_t tcap = stderr_capture_begin();
        cli_on_thinking_chunk("THINK_CLI_VISIBLE", &tst);
        stderr_capture_end(&tcap, tbuf, sizeof(tbuf));
        assert(strcmp(tbuf, "THINK_CLI_VISIBLE") == 0);

        tst.show_thinking = false;
        tst.verbose = false;
        tcap = stderr_capture_begin();
        cli_on_thinking_chunk("THINK_CLI_HIDDEN", &tst);
        stderr_capture_end(&tcap, tbuf, sizeof(tbuf));
        assert(tbuf[0] == '\0');

        tst.verbose = true;
        tcap = stderr_capture_begin();
        cli_on_thinking_chunk("THINK_CLI_VERBOSE", &tst);
        stderr_capture_end(&tcap, tbuf, sizeof(tbuf));
        assert(strcmp(tbuf, "THINK_CLI_VERBOSE") == 0);

        tui_app_t* thapp = (tui_app_t*)calloc(1, sizeof(tui_app_t));
        assert(thapp != NULL);
        size_t th_idx = tui_add_entry_locked(thapp, ENTRY_THINKING, "", "");
        sb_append(&thapp->entries[th_idx].text, "THINK_TUI_FIRST\nTHINK_TUI_SECOND");
        vlines_t thvl = {0};
        tui_render_build_transcript_lines_locked(thapp, &thvl, 80, true, false);
        bool th_first = false, th_second = false;
        for (size_t i = 0; i < thvl.count; i++) {
            if (strstr(thvl.items[i].text, "THINK_TUI_FIRST") != NULL) th_first = true;
            if (strstr(thvl.items[i].text, "THINK_TUI_SECOND") != NULL) th_second = true;
        }
        assert(th_first && th_second);
        vl_free(&thvl);

        vlines_t thhidden = {0};
        tui_render_build_transcript_lines_locked(thapp, &thhidden, 80, false, false);
        for (size_t i = 0; i < thhidden.count; i++) {
            assert(strstr(thhidden.items[i].text, "THINK_TUI_") == NULL);
        }
        vl_free(&thhidden);
        sb_free(&thapp->entries[th_idx].text);
        sb_free(&thapp->entries[th_idx].output);
        free(thapp->entries);
        free(thapp);
    }

    /* Cleanup */
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf %s %s %s %s", ws, sess_dir, user_home, user_cwd);
    int ignored = system(cmd);
    (void)ignored;

    printf("ALL test_cli_vibe assertions PASSED\n");
    return 0;
}
