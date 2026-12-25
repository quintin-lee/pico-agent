#include "services/ai/coding/mcp/coding_local_mcp_oauth_priv.h"
#include "common/http_safety.h"

#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern bool mf_mcp_config_allow_local(void);

static pthread_mutex_t s_oauth_store_lock = PTHREAD_MUTEX_INITIALIZER;

static bool
oauth_store_path(char* out, size_t cap)
{
    char home[PATH_MAX];
    if (!coding_lmcp_get_pico_home(home, sizeof(home))) {
        return false;
    }
    if (coding_lmcp_ensure_dir(home) != 0) {
        return false;
    }
    return snprintf(out, cap, "%s/mcp_oauth.json", home) < (int)cap;
}

static int
write_json_atomic_0600(const char* path, const csilk_json_t* doc)
{
    char tmp[PATH_MAX + 32];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path) >= (int)sizeof(tmp)) {
        return -1;
    }
    size_t slen = 0;
    char*  data = csilk_json_serialize(doc, &slen);
    if (!data) {
        return -1;
    }
    int fd = mkstemp(tmp);
    if (fd < 0) {
        OPENSSL_cleanse(data, slen);
        free(data);
        return -1;
    }
    (void)fchmod(fd, 0600);
    size_t off = 0;
    int    rc = 0;
    while (off < slen) {
        ssize_t w = write(fd, data + off, slen - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = -1;
            break;
        }
        off += (size_t)w;
    }
    OPENSSL_cleanse(data, slen);
    free(data);
    if (close(fd) != 0) {
        rc = -1;
    }
    if (rc != 0 || rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return -1;
    }
    (void)chmod(path, 0600);
    return 0;
}

static size_t
curl_mem_cb(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    char** buf_info = (char**)userdata;
    size_t total = size * nmemb;
    if (total > 1024 * 1024) {
        return 0;
    }
    size_t cur = buf_info[0] ? strlen(buf_info[0]) : 0;
    if (cur + total > 2 * 1024 * 1024) {
        return 0;
    }
    char* nb = (char*)realloc(buf_info[0], cur + total + 1);
    if (!nb) {
        return 0;
    }
    memcpy(nb + cur, ptr, total);
    nb[cur + total] = '\0';
    buf_info[0] = nb;
    return total;
}

char*
coding_lmcp_oauth_priv_http_req(const char* url,
                                const char* post_body,
                                const char* content_type,
                                long*       out_code)
{
    if (out_code) {
        *out_code = 0;
    }
    if (!url || !url[0]) {
        return NULL;
    }
    char url_buf[512];
    char resolve_entry[320] = {0};
    snprintf(url_buf, sizeof(url_buf), "%s", url);
    if (mf_http_validate_and_resolve_url(url_buf,
                                         sizeof(url_buf),
                                         mf_mcp_config_allow_local(),
                                         false,
                                         resolve_entry,
                                         sizeof(resolve_entry)) != 0) {
        return NULL;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        return NULL;
    }
    char*              resp = NULL;
    struct curl_slist* hdrs = NULL;
    if (content_type && content_type[0]) {
        char ct[128];
        snprintf(ct, sizeof(ct), "Content-Type: %s", content_type);
        hdrs = curl_slist_append(hdrs, ct);
    }
    hdrs = curl_slist_append(hdrs, "Accept: application/json");
    struct curl_slist* resolve_list = mf_http_curl_apply_security(curl, resolve_entry, NULL, false);
    curl_easy_setopt(curl, CURLOPT_URL, url_buf);
    if (post_body) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body);
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_mem_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 4000L);
    CURLcode rc = curl_easy_perform(curl);
    long     code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (out_code) {
        *out_code = code;
    }
    if (resolve_list) {
        curl_slist_free_all(resolve_list);
    }
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) {
        if (resp) {
            OPENSSL_cleanse(resp, strlen(resp));
            free(resp);
        }
        return NULL;
    }
    return resp;
}

void
coding_lmcp_oauth_priv_url_encode(const char* src, char* out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t            pos = 0;
    for (const unsigned char* p = (const unsigned char*)(src ? src : ""); *p && pos + 4 < cap; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out[pos++] = (char)c;
        } else {
            out[pos++] = '%';
            out[pos++] = hex[(c >> 4) & 0xF];
            out[pos++] = hex[c & 0xF];
        }
    }
    out[pos] = '\0';
}

int
coding_lmcp_oauth_priv_save_token_entry(const char* server_name, const csilk_json_t* entry)
{
    char path[PATH_MAX];
    if (!oauth_store_path(path, sizeof(path))) {
        return -1;
    }
    pthread_mutex_lock(&s_oauth_store_lock);
    csilk_json_t* raw = coding_lmcp_read_json_file(path);
    csilk_json_t* doc = (raw && csilk_json_is_object(raw)) ? csilk_json_copy(raw) : csilk_json_object();
    csilk_json_free(raw);
    if (!doc) {
        doc = csilk_json_object();
    }
    csilk_json_t* entry_copy = csilk_json_copy((csilk_json_t*)entry);
    if (!entry_copy || !csilk_json_replace_object(doc, server_name, entry_copy)) {
        pthread_mutex_unlock(&s_oauth_store_lock);
        csilk_json_free(entry_copy);
        csilk_json_free(doc);
        return -1;
    }
    int rc = write_json_atomic_0600(path, doc);
    pthread_mutex_unlock(&s_oauth_store_lock);
    csilk_json_free(doc);
    return rc;
}

bool
coding_local_mcp_oauth_has_token(const char* server_name)
{
    if (!server_name || !server_name[0]) {
        return false;
    }
    char path[PATH_MAX];
    if (!oauth_store_path(path, sizeof(path))) {
        return false;
    }
    csilk_json_t* doc = coding_lmcp_read_json_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return false;
    }
    const csilk_json_t* e = csilk_json_get_object(doc, server_name);
    const char*         at = e ? csilk_json_get_string(e, "access_token") : NULL;
    bool                has = (at && at[0] != '\0');
    csilk_json_free(doc);
    return has;
}

int
coding_local_mcp_oauth_logout(const char* server_name, char* err_buf, size_t err_cap)
{
    if (!server_name || !server_name[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "server name is required");
        }
        return -1;
    }
    char path[PATH_MAX];
    if (!oauth_store_path(path, sizeof(path))) {
        return -1;
    }
    csilk_json_t* doc = coding_lmcp_read_json_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return 0;
    }
    csilk_json_t* next = csilk_json_object();
    size_t        n = csilk_json_object_size(doc);
    for (size_t i = 0; i < n; i++) {
        const char* k = csilk_json_object_key(doc, i);
        if (k && strcmp(k, server_name) != 0) {
            csilk_json_add_object(next, k, csilk_json_copy((csilk_json_t*)csilk_json_object_val(doc, i)));
        }
    }
    csilk_json_free(doc);
    int rc = write_json_atomic_0600(path, next);
    csilk_json_free(next);
    return rc;
}

int
coding_local_mcp_oauth_get_bearer(const char* server_name, char* out_tok, size_t tok_cap)
{
    if (!server_name || !server_name[0] || !out_tok || tok_cap == 0) {
        return -1;
    }
    out_tok[0] = '\0';
    char path[PATH_MAX];
    if (!oauth_store_path(path, sizeof(path))) {
        return -1;
    }
    csilk_json_t* doc = coding_lmcp_read_json_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return -1;
    }
    const csilk_json_t* e = csilk_json_get_object(doc, server_name);
    if (!e || !csilk_json_is_object(e)) {
        csilk_json_free(doc);
        return -1;
    }
    const char* at = csilk_json_get_string(e, "access_token");
    const char* rt = csilk_json_get_string(e, "refresh_token");
    const char* te = csilk_json_get_string(e, "token_endpoint");
    const char* cid = csilk_json_get_string(e, "client_id");
    const char* csec = csilk_json_get_string(e, "client_secret");
    int64_t     exp = csilk_json_as_int64(csilk_json_get(e, "expires_at"), 0);
    int64_t     now = (int64_t)time(NULL);

    if (at && at[0] && (exp == 0 || now + 60 < exp)) {
        snprintf(out_tok, tok_cap, "%s", at);
        csilk_json_free(doc);
        return 0;
    }
    if (rt && rt[0] && te && te[0]) {
        char ert[512], ecid[256], ecsec[256];
        coding_lmcp_oauth_priv_url_encode(rt, ert, sizeof(ert));
        coding_lmcp_oauth_priv_url_encode(cid ? cid : "", ecid, sizeof(ecid));
        coding_lmcp_oauth_priv_url_encode(csec ? csec : "", ecsec, sizeof(ecsec));
        char body[1536];
        if (ecsec[0]) {
            snprintf(body,
                     sizeof(body),
                     "grant_type=refresh_token&refresh_token=%s&client_id=%s&client_secret=%s",
                     ert,
                     ecid,
                     ecsec);
        } else {
            snprintf(body,
                     sizeof(body),
                     "grant_type=refresh_token&refresh_token=%s&client_id=%s",
                     ert,
                     ecid);
        }
        long  code = 0;
        char* raw = coding_lmcp_oauth_priv_http_req(te, body, "application/x-www-form-urlencoded", &code);
        OPENSSL_cleanse(body, sizeof(body));
        if (raw && code >= 200 && code < 300) {
            csilk_json_t* tok_obj = csilk_json_parse(raw);
            OPENSSL_cleanse(raw, strlen(raw));
            free(raw);
            if (tok_obj && csilk_json_is_object(tok_obj)) {
                const char* nat = csilk_json_get_string(tok_obj, "access_token");
                if (nat && nat[0]) {
                    csilk_json_t* updated = csilk_json_copy((csilk_json_t*)e);
                    csilk_json_replace_object(updated, "access_token", csilk_json_string_new(nat));
                    const char* nrt = csilk_json_get_string(tok_obj, "refresh_token");
                    if (nrt && nrt[0]) {
                        csilk_json_replace_object(updated, "refresh_token", csilk_json_string_new(nrt));
                    }
                    int64_t ei = csilk_json_as_int64(csilk_json_get(tok_obj, "expires_in"), 3600);
                    csilk_json_replace_object(updated, "expires_at", csilk_json_number((double)(now + ei)));
                    (void)coding_lmcp_oauth_priv_save_token_entry(server_name, updated);
                    csilk_json_free(updated);
                    snprintf(out_tok, tok_cap, "%s", nat);
                    csilk_json_free(tok_obj);
                    csilk_json_free(doc);
                    return 0;
                }
            }
            csilk_json_free(tok_obj);
        } else if (raw) {
            OPENSSL_cleanse(raw, strlen(raw));
            free(raw);
        }
    }
    if (at && at[0]) {
        snprintf(out_tok, tok_cap, "%s", at);
        csilk_json_free(doc);
        return 0;
    }
    csilk_json_free(doc);
    return -1;
}
