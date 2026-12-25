#include "cli/runner/runner_client_priv.h"

#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_context.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} runner_http_buf_t;

static size_t
http_write_cb(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    static const size_t MAX_RUNNER_RESP = 16U * 1024U * 1024U;
    size_t              bytes = size * nmemb;
    runner_http_buf_t*  b = (runner_http_buf_t*)userdata;
    if (size != 0 && nmemb > SIZE_MAX / size) {
        return 0;
    }
    if (bytes > MAX_RUNNER_RESP || b->len > MAX_RUNNER_RESP - bytes) {
        return 0;
    }
    if (b->len + bytes + 1 > b->cap) {
        size_t ncap = b->cap == 0 ? (bytes + 1024) : (b->cap * 2 + bytes);
        if (ncap > MAX_RUNNER_RESP + 1) {
            ncap = MAX_RUNNER_RESP + 1;
        }
        char* nb = (char*)realloc(b->data, ncap);
        if (!nb) {
            return 0;
        }
        b->data = nb;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, ptr, bytes);
    b->len += bytes;
    b->data[b->len] = '\0';
    return bytes;
}

long
runner_client_priv_http_json_request(const char* method,
                                     const char* url,
                                     const char* bearer_token,
                                     const char* body_json,
                                     int         timeout_sec,
                                     char**      out_body)
{
    if (out_body) {
        *out_body = NULL;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        return -1;
    }
    runner_http_buf_t  resp = {0};
    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (bearer_token && bearer_token[0]) {
        if (strpbrk(bearer_token, "\r\n") != NULL) {
            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);
            return -1;
        }
        char auth_hdr[1024];
        snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", bearer_token);
        headers = curl_slist_append(headers, auth_hdr);
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    if (body_json) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_json);
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)(timeout_sec > 0 ? timeout_sec : 30));
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    long     code = 0;
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    } else {
        code = -1;
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (out_body) {
        *out_body = resp.data ? resp.data : strdup("");
    } else {
        free(resp.data);
    }
    return code;
}

void
runner_client_priv_capture_chunk_cb(
    const char* call_id, const char* stream, const char* chunk, void* udata)
{
    (void)call_id;
    (void)stream;
    runner_client_priv_capture_t* cap = (runner_client_priv_capture_t*)udata;
    if (!cap || !chunk || !chunk[0] || cap->out_len >= 16384) {
        return;
    }
    size_t clen = strlen(chunk);
    if (cap->out_len + clen + 1 > cap->out_cap) {
        size_t ncap = cap->out_cap == 0 ? (clen + 1024) : (cap->out_cap * 2 + clen);
        if (ncap > 17000) {
            ncap = 17000;
        }
        char* nb = (char*)realloc(cap->output, ncap);
        if (!nb) {
            return;
        }
        cap->output = nb;
        cap->out_cap = ncap;
    }
    size_t copy = clen;
    if (cap->out_len + copy >= cap->out_cap) {
        copy = cap->out_cap - cap->out_len - 1;
    }
    memcpy(cap->output + cap->out_len, chunk, copy);
    cap->out_len += copy;
    cap->output[cap->out_len] = '\0';
}

void
runner_client_priv_capture_diff_cb(
    const char* call_id, const char* path, const char* diff_text, void* udata)
{
    (void)call_id;
    runner_client_priv_capture_t* cap = (runner_client_priv_capture_t*)udata;
    if (!cap || !diff_text || !diff_text[0]) {
        return;
    }
    snprintf(cap->diff_path, sizeof(cap->diff_path), "%s", path ? path : "");
    free(cap->diff_text);
    cap->diff_text = strdup(diff_text);
}

bool
runner_client_priv_prompt_local_approval(
    const char* tool_name, const char* args_json, const char* reason)
{
    FILE* tty_in = fopen("/dev/tty", "r");
    FILE* tty_out = fopen("/dev/tty", "w");
    if (!tty_in || !tty_out) {
        if (tty_in) {
            fclose(tty_in);
        }
        if (tty_out) {
            fclose(tty_out);
        }
        return false;
    }
    fprintf(tty_out, "\n[RUNNER LOCAL APPROVAL] %s (%s)\n  args: %s\nAllow? [y/N]: ",
            tool_name, reason ? reason : "", args_json ? args_json : "{}");
    fflush(tty_out);
    char line[64] = {0};
    bool ok = (fgets(line, sizeof(line), tty_in) != NULL && (line[0] == 'y' || line[0] == 'Y'));
    fclose(tty_in);
    fclose(tty_out);
    return ok;
}

void
runner_client_priv_trim_trailing_slash(char* url)
{
    size_t len = strlen(url);
    while (len > 0 && url[len - 1] == '/') {
        url[--len] = '\0';
    }
}

char*
runner_client_priv_login_for_token(
    const char* server_url, const char* username, const char* password)
{
    char url[1024];
    snprintf(url, sizeof(url), "%s/api/auth/login", server_url);
    csilk_json_t* req = csilk_json_object();
    csilk_json_add_string(req, "username", username);
    csilk_json_add_string(req, "password", password);
    size_t len = 0;
    char*  body = csilk_json_serialize(req, &len);
    csilk_json_free(req);

    char* resp_str = NULL;
    long  code = runner_client_priv_http_json_request("POST", url, NULL, body, 15, &resp_str);
    free(body);
    if (code != 200 || !resp_str) {
        free(resp_str);
        return NULL;
    }
    csilk_json_t* parsed = csilk_json_parse(resp_str);
    free(resp_str);
    if (!parsed) {
        return NULL;
    }
    csilk_json_t* data = csilk_json_get(parsed, "data");
    const char*   tok = data ? csilk_json_get_string(data, "token") : NULL;
    char*         out = (tok && tok[0]) ? strdup(tok) : NULL;
    csilk_json_free(parsed);
    return out;
}

char*
runner_client_priv_register_runner(const char*          server_url,
                                   const char*          token,
                                   const char*          name,
                                   const char*          ws_real,
                                   ai_sandbox_mode_t    sandbox,
                                   ai_approval_policy_t approval,
                                   ai_sandbox_mode_t*   out_effective_sandbox)
{
    if (out_effective_sandbox) {
        *out_effective_sandbox = sandbox;
    }
    char url[1024];
    snprintf(url, sizeof(url), "%s/api/runners/register", server_url);

    char hostname[128] = "localhost";
    gethostname(hostname, sizeof(hostname) - 1);
    struct utsname uts;
    char           os_str[160] = "linux";
    if (uname(&uts) == 0) {
        snprintf(os_str, sizeof(os_str), "%.64s %.64s", uts.sysname, uts.machine);
    }

    char* ws_ctx = coding_build_workspace_prompt(ws_real, sandbox, approval);

    csilk_json_t* req = csilk_json_object();
    csilk_json_add_string(req, "name", (name && name[0]) ? name : hostname);
    csilk_json_add_string(req, "hostname", hostname);
    csilk_json_add_string(req, "os", os_str);
    csilk_json_add_string(req, "workspace_root", ws_real);
    if (ws_ctx) {
        csilk_json_add_string(req, "workspace_context", ws_ctx);
        free(ws_ctx);
    }
    csilk_json_add_string(req, "sandbox_mode", ai_sandbox_mode_to_string(sandbox));
    csilk_json_add_string(req, "approval_policy", ai_approval_policy_to_string(approval));

    size_t len = 0;
    char*  body = csilk_json_serialize(req, &len);
    csilk_json_free(req);

    char* resp_str = NULL;
    long  code = runner_client_priv_http_json_request("POST", url, token, body, 15, &resp_str);
    free(body);
    if (code != 200 || !resp_str) {
        free(resp_str);
        return NULL;
    }
    csilk_json_t* parsed = csilk_json_parse(resp_str);
    free(resp_str);
    if (!parsed) {
        return NULL;
    }
    csilk_json_t* data = csilk_json_get(parsed, "data");
    const char*   rid = data ? csilk_json_get_string(data, "runner_id") : NULL;
    const char*   eff_sb_s = data ? csilk_json_get_string(data, "sandbox_mode") : NULL;
    if (out_effective_sandbox && eff_sb_s && eff_sb_s[0]) {
        ai_sandbox_mode_t srv_sb = ai_sandbox_mode_from_string(eff_sb_s);
        if (srv_sb < sandbox) {
            *out_effective_sandbox = srv_sb;
        }
    }
    char* out = (rid && rid[0]) ? strdup(rid) : NULL;
    csilk_json_free(parsed);
    return out;
}

void
runner_client_priv_print_usage(void)
{
    printf("Usage: pico-agent runner --server <url> [options]\n"
           "Options:\n"
           "  --server <url>           Cloud pico-agent server URL (required)\n"
           "  --token <jwt>            Bearer JWT (or env PICO_AGENT_TOKEN)\n"
           "  --username <u>           Username for auto-login\n"
           "  --password <p>           Password for auto-login\n"
           "  --cwd <dir>              Local workspace directory (default: .)\n"
           "  --name <label>           Display name for this runner (default: hostname)\n"
           "  --sandbox <mode>         read-only | workspace-write | danger-full-access\n"
           "  --approval <policy>      untrusted | on-request | on-failure | never\n"
           "  --approval-mode <mode>   remote (default; cloud UI approval, no local TTY prompt) | local (prompt on /dev/tty)\n"
           "  --poll-ms <ms>           Long-poll wait interval in ms (default: 5000)\n"
           "  --help                   Show this help message\n");
}
