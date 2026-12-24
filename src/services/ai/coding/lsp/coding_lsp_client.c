#include "services/ai/coding/lsp/coding_lsp_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool
cap_truthy(const csilk_json_t* caps, const char* key)
{
    if (!caps || !csilk_json_is_object(caps)) return false;
    const csilk_json_t* v = csilk_json_get(caps, key);
    if (!v) return false;
    if (csilk_json_is_bool(v)) return csilk_json_bool_value(v);
    if (csilk_json_is_object(v)) return true;
    return false;
}

static void
store_diagnostics(coding_lsp_client_t* c, const char* uri, const csilk_json_t* arr)
{
    if (!uri || !uri[0]) return;
    char* serialized = arr ? csilk_json_serialize(arr, NULL) : strdup("[]");
    if (!serialized) return;
    size_t slot = c->diag_count;
    for (size_t i = 0; i < c->diag_count; i++) {
        if (strcmp(c->diags[i].uri, uri) == 0) { slot = i; break; }
    }
    if (slot == c->diag_count) {
        if (c->diag_count >= c->diag_cap) {
            size_t ncap = c->diag_cap ? c->diag_cap * 2 : 16;
            coding_lsp_diag_entry_t* nd = (coding_lsp_diag_entry_t*)realloc(
                c->diags, ncap * sizeof(*nd));
            if (!nd) { free(serialized); return; }
            c->diags = nd;
            c->diag_cap = ncap;
        }
        memset(&c->diags[slot], 0, sizeof(c->diags[slot]));
        snprintf(c->diags[slot].uri, sizeof(c->diags[slot].uri), "%s", uri);
        c->diag_count++;
    }
    free(c->diags[slot].diagnostics_json);
    c->diags[slot].diagnostics_json = serialized;
    c->diags[slot].updated_ms = coding_lsp_now_ms();
    c->diags[slot].seq = ++c->diag_seq;
}

void
coding_lsp_client_handle_server_message(coding_lsp_client_t* c,
                                        const csilk_json_t*  msg,
                                        int64_t              deadline_ms)
{
    const char* method = csilk_json_get_string(msg, "method");
    const csilk_json_t* id_node = csilk_json_get(msg, "id");
    const csilk_json_t* params = csilk_json_get(msg, "params");

    if (method && !id_node) {
        if (strcmp(method, "textDocument/publishDiagnostics") == 0 && params) {
            const char* uri = csilk_json_get_string(params, "uri");
            const csilk_json_t* diags = csilk_json_get(params, "diagnostics");
            pthread_mutex_lock(&c->state_mu);
            store_diagnostics(c, uri, diags);
            pthread_cond_broadcast(&c->diag_cv);
            pthread_mutex_unlock(&c->state_mu);
        } else if (strcmp(method, "$/progress") == 0 && params) {
            const csilk_json_t* val = csilk_json_get(params, "value");
            const char* kind = val ? csilk_json_get_string(val, "kind") : NULL;
            if (kind) {
                pthread_mutex_lock(&c->state_mu);
                if (strcmp(kind, "begin") == 0) c->active_progress++;
                else if (strcmp(kind, "end") == 0 && c->active_progress > 0) c->active_progress--;
                c->indexing = (c->active_progress > 0);
                pthread_mutex_unlock(&c->state_mu);
            }
        }
        return;
    }

    if (method && id_node) {
        csilk_json_t* reply = csilk_json_object();
        csilk_json_add_string(reply, "jsonrpc", "2.0");
        if (csilk_json_is_number(id_node)) {
            csilk_json_add_int(reply, "id", csilk_json_as_int64(id_node, 0));
        } else if (csilk_json_is_string(id_node)) {
            csilk_json_add_string(reply, "id", csilk_json_string_value(id_node));
        } else {
            csilk_json_add_null(reply, "id");
        }
        if (strcmp(method, "workspace/configuration") == 0) {
            csilk_json_t* arr = csilk_json_array();
            const csilk_json_t* items = params ? csilk_json_get_array(params, "items") : NULL;
            size_t n = (items && csilk_json_is_array(items)) ? csilk_json_array_size(items) : 1;
            if (n == 0) n = 1;
            for (size_t i = 0; i < n; i++) csilk_json_array_append(arr, csilk_json_object());
            csilk_json_add_array(reply, "result", arr);
        } else {
            csilk_json_add_null(reply, "result");
        }
        pthread_mutex_lock(&c->write_mu);
        (void)coding_lsp_write_json(c, reply, deadline_ms, NULL, NULL, 0);
        pthread_mutex_unlock(&c->write_mu);
        csilk_json_free(reply);
    }
}

int
coding_lsp_client_notify(coding_lsp_client_t* c, const char* method,
                         csilk_json_t* params_owned, int timeout_ms,
                         const volatile bool* cancel)
{
    if (!c || c->dead) { csilk_json_free(params_owned); return -1; }
    csilk_json_t* frame = csilk_json_object();
    csilk_json_add_string(frame, "jsonrpc", "2.0");
    csilk_json_add_string(frame, "method", method);
    if (params_owned) csilk_json_add_object(frame, "params", params_owned);
    else csilk_json_add_object(frame, "params", csilk_json_object());
    int64_t deadline = coding_lsp_now_ms() + (timeout_ms > 0 ? timeout_ms : 2000);
    pthread_mutex_lock(&c->write_mu);
    int rc = coding_lsp_write_json(c, frame, deadline, cancel, NULL, 0);
    pthread_mutex_unlock(&c->write_mu);
    csilk_json_free(frame);
    if (rc != 0 && !(cancel && *cancel)) {
        pthread_mutex_lock(&c->state_mu);
        c->dead = true;
        pthread_mutex_unlock(&c->state_mu);
    }
    return rc;
}

static csilk_json_t*
client_request_sync(coding_lsp_client_t* c, const char* method, csilk_json_t* params_owned,
                    int timeout_ms, const volatile bool* cancel, char* err, size_t err_cap)
{
    pthread_mutex_lock(&c->mu);
    if (c->dead) {
        pthread_mutex_unlock(&c->mu);
        csilk_json_free(params_owned);
        if (err && err_cap) snprintf(err, err_cap, "lsp server disconnected");
        return NULL;
    }
    int64_t req_id = ++c->next_id;
    csilk_json_t* frame = csilk_json_object();
    csilk_json_add_string(frame, "jsonrpc", "2.0");
    csilk_json_add_int(frame, "id", req_id);
    csilk_json_add_string(frame, "method", method);
    if (params_owned) csilk_json_add_object(frame, "params", params_owned);
    else csilk_json_add_object(frame, "params", csilk_json_object());

    int64_t deadline = coding_lsp_now_ms() + (timeout_ms > 0 ? timeout_ms : 5000);
    pthread_mutex_lock(&c->write_mu);
    int wrc = coding_lsp_write_json(c, frame, deadline, cancel, err, err_cap);
    pthread_mutex_unlock(&c->write_mu);
    csilk_json_free(frame);
    if (wrc != 0) {
        c->dead = true;
        pthread_mutex_unlock(&c->mu);
        return NULL;
    }

    for (;;) {
        csilk_json_t* msg = coding_lsp_read_json(c, deadline, cancel, err, err_cap);
        if (!msg) {
            if (!(cancel && *cancel)) c->dead = true;
            pthread_mutex_unlock(&c->mu);
            return NULL;
        }
        const char* m = csilk_json_get_string(msg, "method");
        const csilk_json_t* id_node = csilk_json_get(msg, "id");
        if (m) {
            coding_lsp_client_handle_server_message(c, msg, deadline);
            csilk_json_free(msg);
            continue;
        }
        if (id_node && csilk_json_is_number(id_node) &&
            csilk_json_as_int64(id_node, -1) == req_id) {
            c->last_used_ms = coding_lsp_now_ms();
            pthread_mutex_unlock(&c->mu);
            return msg;
        }
        csilk_json_free(msg);
    }
}

csilk_json_t*
coding_lsp_client_request(coding_lsp_client_t* c, const char* method, csilk_json_t* params_owned,
                          int timeout_ms, const volatile bool* cancel, char* err, size_t err_cap)
{
    if (!c) { csilk_json_free(params_owned); return NULL; }
    if (c->reader_running) {
        return coding_lsp_async_request(c, method, params_owned, timeout_ms, cancel, err, err_cap);
    }
    return client_request_sync(c, method, params_owned, timeout_ms, cancel, err, err_cap);
}

static csilk_json_t*
build_init_params(const char* workspace_root)
{
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_int(p, "processId", (int64_t)getpid());
    char root_uri[PATH_MAX + 32];
    if (coding_lsp_path_to_uri(workspace_root, root_uri, sizeof(root_uri)) == 0) {
        csilk_json_add_string(p, "rootUri", root_uri);
        csilk_json_t* folders = csilk_json_array();
        csilk_json_t* f0 = csilk_json_object();
        csilk_json_add_string(f0, "uri", root_uri);
        const char* base = strrchr(workspace_root, '/');
        csilk_json_add_string(f0, "name", (base && base[1]) ? base + 1 : "workspace");
        csilk_json_array_append(folders, f0);
        csilk_json_add_array(p, "workspaceFolders", folders);
    } else {
        csilk_json_add_null(p, "rootUri");
    }
    csilk_json_t* caps = csilk_json_object();
    csilk_json_t* td = csilk_json_object();
    csilk_json_add_object(td, "synchronization", csilk_json_object());
    csilk_json_add_object(td, "definition", csilk_json_object());
    csilk_json_add_object(td, "declaration", csilk_json_object());
    csilk_json_add_object(td, "implementation", csilk_json_object());
    csilk_json_add_object(td, "references", csilk_json_object());
    csilk_json_add_object(td, "hover", csilk_json_object());
    csilk_json_t* ds = csilk_json_object();
    csilk_json_add_bool(ds, "hierarchicalDocumentSymbolSupport", true);
    csilk_json_add_object(td, "documentSymbol", ds);
    csilk_json_add_object(td, "callHierarchy", csilk_json_object());
    csilk_json_add_object(td, "publishDiagnostics", csilk_json_object());
    csilk_json_add_object(td, "diagnostic", csilk_json_object());
    csilk_json_add_object(caps, "textDocument", td);
    csilk_json_t* ws = csilk_json_object();
    csilk_json_add_object(ws, "symbol", csilk_json_object());
    csilk_json_add_bool(ws, "workspaceFolders", true);
    csilk_json_add_object(caps, "workspace", ws);
    csilk_json_t* win = csilk_json_object();
    csilk_json_add_bool(win, "workDoneProgress", true);
    csilk_json_add_object(caps, "window", win);
    csilk_json_add_object(p, "capabilities", caps);
    return p;
}

coding_lsp_client_t*
coding_lsp_client_create(const coding_lsp_resolved_server_t* spec, const char* workspace_root,
                         ai_sandbox_mode_t sandbox_mode, const coding_lsp_runtime_cfg_t* cfg,
                         const volatile bool* cancel, char* err, size_t err_cap)
{
    coding_lsp_client_t* c = (coding_lsp_client_t*)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->child_pid = -1;
    c->read_fd = -1;
    c->write_fd = -1;
    c->err_fd = -1;
    pthread_mutex_init(&c->mu, NULL);
    pthread_mutex_init(&c->write_mu, NULL);
    pthread_mutex_init(&c->state_mu, NULL);
    pthread_cond_init(&c->diag_cv, NULL);
    snprintf(c->workspace_root, sizeof(c->workspace_root), "%s", workspace_root);
    snprintf(c->server_key, sizeof(c->server_key), "%s", spec->server_key);
    c->last_used_ms = coding_lsp_now_ms();

    if (coding_lsp_spawn(spec, workspace_root, sandbox_mode, cfg->sandbox_enabled,
                         c, err, err_cap) != 0) {
        coding_lsp_client_destroy(c);
        return NULL;
    }
    (void)coding_lsp_async_start(c);

    int init_to = cfg->timeout_ms > 5000 ? cfg->timeout_ms : 8000;
    csilk_json_t* resp = coding_lsp_client_request(
        c, "initialize", build_init_params(workspace_root), init_to, cancel, err, err_cap);
    if (!resp) {
        coding_lsp_client_destroy(c);
        return NULL;
    }
    const csilk_json_t* err_obj = csilk_json_get(resp, "error");
    if (err_obj) {
        if (err && err_cap) {
            const char* em = csilk_json_get_string(err_obj, "message");
            snprintf(err, err_cap, "lsp initialize error: %s", em ? em : "unknown");
        }
        csilk_json_free(resp);
        coding_lsp_client_destroy(c);
        return NULL;
    }
    const csilk_json_t* result = csilk_json_get(resp, "result");
    const csilk_json_t* caps = result ? csilk_json_get(result, "capabilities") : NULL;
    const csilk_json_t* sinfo = result ? csilk_json_get(result, "serverInfo") : NULL;
    const char* sname = sinfo ? csilk_json_get_string(sinfo, "name") : NULL;
    snprintf(c->server_name, sizeof(c->server_name), "%s", sname ? sname : spec->server_key);
    c->cap_definition = cap_truthy(caps, "definitionProvider");
    c->cap_declaration = cap_truthy(caps, "declarationProvider");
    c->cap_implementation = cap_truthy(caps, "implementationProvider");
    c->cap_references = cap_truthy(caps, "referencesProvider");
    c->cap_hover = cap_truthy(caps, "hoverProvider");
    c->cap_doc_symbol = cap_truthy(caps, "documentSymbolProvider");
    c->cap_ws_symbol = cap_truthy(caps, "workspaceSymbolProvider");
    c->cap_call_hierarchy = cap_truthy(caps, "callHierarchyProvider");
    c->cap_pull_diagnostics = cap_truthy(caps, "diagnosticProvider");
    csilk_json_free(resp);

    (void)coding_lsp_client_notify(c, "initialized", csilk_json_object(), 2000, cancel);
    c->initialized = true;
    return c;
}

void
coding_lsp_client_destroy(coding_lsp_client_t* c)
{
    if (!c) return;
    if (c->initialized && !c->dead && c->write_fd >= 0) {
        csilk_json_t* sr = coding_lsp_client_request(c, "shutdown", NULL, 400, NULL, NULL, 0);
        csilk_json_free(sr);
        (void)coding_lsp_client_notify(c, "exit", NULL, 200, NULL);
    }
    coding_lsp_async_stop(c);
    coding_lsp_terminate_child(c);
    free(c->rbuf);
    free(c->docs);
    for (size_t i = 0; i < c->diag_count; i++) free(c->diags[i].diagnostics_json);
    free(c->diags);
    pthread_cond_destroy(&c->diag_cv);
    pthread_mutex_destroy(&c->state_mu);
    pthread_mutex_destroy(&c->write_mu);
    pthread_mutex_destroy(&c->mu);
    free(c);
}

static char*
read_file_capped(const char* path, size_t max_bytes)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) return NULL;
    char* buf = (char*)malloc(max_bytes + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t n = fread(buf, 1, max_bytes, fp);
    fclose(fp);
    buf[n] = '\0';
    return buf;
}

int
coding_lsp_client_sync_doc(coding_lsp_client_t* c, const char* resolved_path,
                           const char* language_id, bool force_change, bool send_save,
                           int timeout_ms, const volatile bool* cancel,
                           char* out_uri, size_t uri_cap, char* err, size_t err_cap)
{
    struct stat st;
    if (stat(resolved_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (err && err_cap) snprintf(err, err_cap, "file not found: %s", resolved_path);
        return -1;
    }
    char uri[PATH_MAX + 32];
    if (coding_lsp_path_to_uri(resolved_path, uri, sizeof(uri)) != 0) return -1;
    if (out_uri && uri_cap) snprintf(out_uri, uri_cap, "%s", uri);

    pthread_mutex_lock(&c->state_mu);
    size_t slot = c->doc_count;
    for (size_t i = 0; i < c->doc_count; i++) {
        if (strcmp(c->docs[i].uri, uri) == 0) { slot = i; break; }
    }
    bool is_new = (slot == c->doc_count);
    bool changed = false;
    int version = 1;
    if (!is_new) {
        const coding_lsp_doc_state_t* d = &c->docs[slot];
        changed = force_change || d->mtime_sec != st.st_mtim.tv_sec ||
                  d->mtime_nsec != st.st_mtim.tv_nsec || d->size != st.st_size;
        version = changed ? d->version + 1 : d->version;
    }
    pthread_mutex_unlock(&c->state_mu);

    if (is_new || changed) {
        char* text = read_file_capped(resolved_path, CODING_LSP_MAX_DOC_BYTES);
        if (!text) return -1;
        csilk_json_t* params = csilk_json_object();
        csilk_json_t* td = csilk_json_object();
        csilk_json_add_string(td, "uri", uri);
        if (is_new) {
            csilk_json_add_string(td, "languageId", language_id ? language_id : "plaintext");
            csilk_json_add_int(td, "version", version);
            csilk_json_add_string(td, "text", text);
            csilk_json_add_object(params, "textDocument", td);
            (void)coding_lsp_client_notify(c, "textDocument/didOpen", params, timeout_ms, cancel);
        } else {
            csilk_json_add_int(td, "version", version);
            csilk_json_add_object(params, "textDocument", td);
            csilk_json_t* chs = csilk_json_array();
            csilk_json_t* ch0 = csilk_json_object();
            csilk_json_add_string(ch0, "text", text);
            csilk_json_array_append(chs, ch0);
            csilk_json_add_array(params, "contentChanges", chs);
            (void)coding_lsp_client_notify(c, "textDocument/didChange", params, timeout_ms, cancel);
        }
        free(text);

        pthread_mutex_lock(&c->state_mu);
        if (is_new) {
            size_t idx = c->doc_count;
            if (c->doc_count >= c->doc_cap) {
                size_t ncap = c->doc_cap ? c->doc_cap * 2 : 16;
                coding_lsp_doc_state_t* nd = (coding_lsp_doc_state_t*)realloc(
                    c->docs, ncap * sizeof(*nd));
                if (nd) { c->docs = nd; c->doc_cap = ncap; }
            }
            if (c->doc_count < c->doc_cap) {
                memset(&c->docs[idx], 0, sizeof(c->docs[idx]));
                snprintf(c->docs[idx].uri, sizeof(c->docs[idx].uri), "%s", uri);
                snprintf(c->docs[idx].path, sizeof(c->docs[idx].path), "%s", resolved_path);
                c->docs[idx].version = version;
                c->docs[idx].mtime_sec = st.st_mtim.tv_sec;
                c->docs[idx].mtime_nsec = st.st_mtim.tv_nsec;
                c->docs[idx].size = st.st_size;
                c->doc_count++;
            }
        } else {
            for (size_t i = 0; i < c->doc_count; i++) {
                if (strcmp(c->docs[i].uri, uri) == 0) {
                    c->docs[i].version = version;
                    c->docs[i].mtime_sec = st.st_mtim.tv_sec;
                    c->docs[i].mtime_nsec = st.st_mtim.tv_nsec;
                    c->docs[i].size = st.st_size;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&c->state_mu);
    }

    if (send_save) {
        csilk_json_t* sp = csilk_json_object();
        csilk_json_t* td = csilk_json_object();
        csilk_json_add_string(td, "uri", uri);
        csilk_json_add_object(sp, "textDocument", td);
        (void)coding_lsp_client_notify(c, "textDocument/didSave", sp, timeout_ms, cancel);
    }
    return 0;
}
