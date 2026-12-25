#include "interfaces/http/controllers/ai_mcp_controller.h"
#include "interfaces/http/controllers/ai_mcp_controller_priv.h"
#include "common/response.h"
#include "common/ctx.h"
#include <ctype.h>
#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Stdio script upload and management endpoint                                */
/* -------------------------------------------------------------------------- */

_Thread_local static char*  g_script_filename = NULL;
_Thread_local static char*  g_script_data = NULL;
_Thread_local static size_t g_script_data_len = 0;
_Thread_local static size_t g_script_data_cap = 0;
_Thread_local static bool   g_script_overflow = false;

static void
script_part_handler(csilk_multipart_part_t* part)
{
    if (!part || g_script_overflow || !part->filename[0]) {
        return;
    }
    if (!g_script_filename) {
        g_script_filename = strdup(part->filename);
        if (!g_script_filename) {
            g_script_overflow = true;
            return;
        }
    } else if (strcmp(g_script_filename, part->filename) != 0) {
        return;
    }
    if (part->data && part->data_len > 0) {
        static const size_t MAX_SCRIPT_BYTES = 5U * 1024U * 1024U;
        if (part->data_len > MAX_SCRIPT_BYTES ||
            g_script_data_len > MAX_SCRIPT_BYTES - part->data_len) {
            /* Reject rather than silently drop chunks: otherwise a truncated file would be written to disk yet report success */
            g_script_overflow = true;
            return;
        }
        size_t need = g_script_data_len + part->data_len;
        if (need > g_script_data_cap) {
            size_t cap = g_script_data_cap ? g_script_data_cap : 16384;
            while (cap < need) {
                cap *= 2;
            }
            char* nd = realloc(g_script_data, cap);
            if (!nd) {
                g_script_overflow = true;
                return;
            }
            g_script_data = nd;
            g_script_data_cap = cap;
        }
        memcpy(g_script_data + g_script_data_len, part->data, part->data_len);
        g_script_data_len += part->data_len;
    }
}

static const char*
script_clean_filename(const char* raw)
{
    if (!raw) {
        return NULL;
    }
    const char* p = strrchr(raw, '/');
    if (p) {
        raw = p + 1;
    }
    p = strrchr(raw, '\\');
    if (p) {
        raw = p + 1;
    }
    return raw;
}

static bool
script_detect_interpreter(const char* filename, const char** out_interp)
{
    if (!filename || !filename[0]) {
        return false;
    }
    size_t len = strlen(filename);
    if (len > 128 || strstr(filename, "..") != NULL) {
        return false;
    }

    for (size_t i = 0; i < len; i++) {
        char c = filename[i];
        if (!isalnum((unsigned char)c) && c != '_' && c != '-' && c != '.') {
            return false;
        }
    }

    if (len >= 3 && strcmp(filename + len - 3, ".py") == 0) {
        if (out_interp) {
            *out_interp = "python3";
        }
        return true;
    }
    if (len >= 3 && strcmp(filename + len - 3, ".js") == 0) {
        if (out_interp) {
            *out_interp = "node";
        }
        return true;
    }
    if (len >= 4 && strcmp(filename + len - 4, ".mjs") == 0) {
        if (out_interp) {
            *out_interp = "node";
        }
        return true;
    }
    if (len >= 3 && strcmp(filename + len - 3, ".sh") == 0) {
        if (out_interp) {
            *out_interp = "bash";
        }
        return true;
    }
    return false;
}

void
api_ai_mcp_scripts_upload(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }
    if (!ai_mcp_controller_priv_require_instance_admin(c, user_id)) {
        return;
    }

    free(g_script_filename);
    free(g_script_data);
    g_script_filename = NULL;
    g_script_data = NULL;
    g_script_data_len = 0;
    g_script_data_cap = 0;
    g_script_overflow = false;

    mf_multipart_parse(c, script_part_handler);

    if (g_script_overflow) {
        free(g_script_filename);
        free(g_script_data);
        g_script_filename = NULL;
        g_script_data = NULL;
        g_script_data_len = 0;
        g_script_data_cap = 0;
        g_script_overflow = false;
        respond_error(c, 413, "Script exceeds the 5MB limit");
        return;
    }

    if (!g_script_filename || !g_script_data || g_script_data_len == 0) {
        free(g_script_filename);
        free(g_script_data);
        g_script_filename = NULL;
        g_script_data = NULL;
        g_script_data_len = 0;
        g_script_data_cap = 0;
        respond_bad_request(c, "No valid script file content received");
        return;
    }

    const char* raw_name = script_clean_filename(g_script_filename);
    const char* interp = NULL;
    if (!raw_name || !script_detect_interpreter(raw_name, &interp)) {
        free(g_script_filename);
        free(g_script_data);
        g_script_filename = NULL;
        g_script_data = NULL;
        g_script_data_len = 0;
        g_script_data_cap = 0;
        respond_bad_request(c, "Invalid script type; only .py, .js, .mjs, .sh are supported");
        return;
    }

    /* Ensure the storage directory exists */
    mkdir("./data", 0755);
    mkdir("./data/mcp_scripts", 0755);
    char user_dir[512];
    snprintf(user_dir, sizeof(user_dir), "./data/mcp_scripts/%lld", (long long)user_id);
    mkdir(user_dir, 0755);

    char*       abs_dir_alloc = realpath(user_dir, NULL);
    const char* abs_dir = abs_dir_alloc ? abs_dir_alloc : user_dir;

    char full_path[4096];
    int  fp_len = snprintf(full_path, sizeof(full_path), "%s/%s", abs_dir, raw_name);
    free(abs_dir_alloc);
    if (fp_len < 0 || (size_t)fp_len >= sizeof(full_path)) {
        free(g_script_filename);
        free(g_script_data);
        g_script_filename = NULL;
        g_script_data = NULL;
        g_script_data_len = 0;
        g_script_data_cap = 0;
        respond_error(c, 500, "Script path is too long");
        return;
    }

    FILE* fp = fopen(full_path, "wb");
    if (!fp) {
        free(g_script_filename);
        free(g_script_data);
        g_script_filename = NULL;
        g_script_data = NULL;
        g_script_data_len = 0;
        g_script_data_cap = 0;
        respond_error(c, 500, "Failed to save script file");
        return;
    }
    size_t written = fwrite(g_script_data, 1, g_script_data_len, fp);
    int    close_rc = fclose(fp);
    if (written != g_script_data_len || close_rc != 0) {
        unlink(full_path);
        free(g_script_filename);
        free(g_script_data);
        g_script_filename = NULL;
        g_script_data = NULL;
        g_script_data_len = 0;
        g_script_data_cap = 0;
        respond_error(c, 500, "Failed to save script file");
        return;
    }
    chmod(full_path, 0755);

    char cmd[4200];
    int  cmd_len = snprintf(cmd, sizeof(cmd), "%s %s", interp, full_path);
    if (cmd_len < 0 || (size_t)cmd_len >= sizeof(cmd)) {
        cmd[sizeof(cmd) - 1] = '\0';
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "filename", raw_name);
    csilk_json_add_string(resp, "path", full_path);
    csilk_json_add_string(resp, "command", cmd);
    csilk_json_add_number(resp, "size", (double)g_script_data_len);

    free(g_script_filename);
    free(g_script_data);
    g_script_filename = NULL;
    g_script_data = NULL;
    g_script_data_len = 0;
    g_script_data_cap = 0;

    respond_ok(c, resp);
}

void
api_ai_mcp_scripts_list(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }
    if (!ai_mcp_controller_priv_require_instance_admin(c, user_id)) {
        return;
    }

    char user_dir[512];
    snprintf(user_dir, sizeof(user_dir), "./data/mcp_scripts/%lld", (long long)user_id);

    csilk_json_t* arr = csilk_json_array();
    DIR*          dir = opendir(user_dir);
    if (!dir) {
        respond_ok(c, arr);
        return;
    }

    char*       abs_dir_alloc = realpath(user_dir, NULL);
    const char* abs_dir = abs_dir_alloc ? abs_dir_alloc : user_dir;

    struct dirent* ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        const char* interp = NULL;
        if (!script_detect_interpreter(ent->d_name, &interp)) {
            continue;
        }

        char full_path[4096];
        int  fp_len = snprintf(full_path, sizeof(full_path), "%s/%s", abs_dir, ent->d_name);
        if (fp_len < 0 || (size_t)fp_len >= sizeof(full_path)) {
            continue;
        }

        struct stat st;
        if (stat(full_path, &st) != 0) {
            continue;
        }

        char cmd[4200];
        snprintf(cmd, sizeof(cmd), "%s %s", interp, full_path);

        csilk_json_t* item = csilk_json_object();
        csilk_json_add_string(item, "filename", ent->d_name);
        csilk_json_add_string(item, "path", full_path);
        csilk_json_add_string(item, "command", cmd);
        csilk_json_add_number(item, "size", (double)st.st_size);
        csilk_json_add_number(item, "updated_at", (double)st.st_mtime);
        csilk_json_array_append(arr, item);
    }
    free(abs_dir_alloc);
    closedir(dir);

    respond_ok(c, arr);
}

void
api_ai_mcp_scripts_delete(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }
    if (!ai_mcp_controller_priv_require_instance_admin(c, user_id)) {
        return;
    }

    const char* filename = csilk_ctx_get_param(c, "filename");
    if (!filename || !filename[0]) {
        respond_bad_request(c, "Missing filename");
        return;
    }

    const char* raw_name = script_clean_filename(filename);
    const char* interp = NULL;
    if (!raw_name || !script_detect_interpreter(raw_name, &interp)) {
        respond_bad_request(c, "Invalid filename");
        return;
    }

    char user_dir[512];
    snprintf(user_dir, sizeof(user_dir), "./data/mcp_scripts/%lld", (long long)user_id);
    char full_path[1024];
    snprintf(full_path, sizeof(full_path), "%s/%s", user_dir, raw_name);

    if (unlink(full_path) == 0) {
        csilk_json_t* resp = csilk_json_object();
        csilk_json_add_bool(resp, "deleted", true);
        respond_ok(c, resp);
    } else {
        respond_not_found(c);
    }
}
