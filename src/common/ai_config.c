/**
 * @file ai_config.c
 * @brief AI provider model configuration and system prompt management implementation
 *
 * Implements AI provider parameter parsing, JSON serialization and file persistence,
 * heap memory allocation and reclamation, and fast provider lookup by ID.
 */

#include "common/ai_config.h"
#include "csilk/csilk.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/**
 * @brief Parse a JSON string array into a C string pointer array
 *
 * @param[in] arr JSON array object
 * @param[out] out_ptrs address of the output string pointer array
 * @param[out] out_count output array length
 */
static void
parse_string_array(const csilk_json_t* arr, char*** out_ptrs, int* out_count)
{
    if (!arr || !csilk_json_is_array(arr)) {
        *out_ptrs = NULL;
        *out_count = 0;
        return;
    }
    int n = csilk_json_array_size(arr);
    *out_ptrs = (char**)malloc(sizeof(char*) * (size_t)(n + 1));
    if (!*out_ptrs) {
        *out_count = 0;
        return;
    }
    *out_count = n;
    for (size_t i = 0; i < (size_t)n; i++) {
        const char* s = csilk_json_string_value(csilk_json_array_get(arr, i));
        (*out_ptrs)[i] = s ? strdup(s) : strdup("");
    }
    (*out_ptrs)[n] = NULL;
}

/**
 * @brief Free the string pointer array allocated by parse_string_array
 *
 * @param[in,out] arr character pointer array to free
 */
static void
free_string_array(char** arr)
{
    if (!arr) {
        return;
    }
    for (int i = 0; arr[i]; i++) {
        free(arr[i]);
    }
    free(arr);
}

/**
 * @brief Extract AI configuration fields from a parsed JSON root object
 *
 * @param[in] root JSON root node
 * @param[out] out output configuration struct
 * @return int 0 on success, -1 on memory allocation failure
 */
static int
ai_config_parse_root(const csilk_json_t* root, ai_config_t* out)
{
    const csilk_json_t* prov_arr = csilk_json_get(root, "providers");
    if (prov_arr && csilk_json_is_array(prov_arr)) {
        int pc = csilk_json_array_size(prov_arr);
        if (pc > 0) {
            out->providers = (ai_provider_t*)calloc((size_t)pc, sizeof(ai_provider_t));
            if (!out->providers) {
                return -1;
            }
            out->provider_count = pc;
            for (int i = 0; i < pc; i++) {
                const csilk_json_t* p = csilk_json_array_get(prov_arr, i);
                const char*         pid = csilk_json_get_string(p, "id");
                const char*         pname = csilk_json_get_string(p, "name");
                const char*         pdrv = csilk_json_get_string(p, "driver");
                const char*         pkey = csilk_json_get_string(p, "api_key");
                const char*         pburl = csilk_json_get_string(p, "base_url");
                snprintf(out->providers[i].id, sizeof(out->providers[i].id), "%s", pid ? pid : "");
                snprintf(out->providers[i].name,
                         sizeof(out->providers[i].name),
                         "%s",
                         pname ? pname : "");
                snprintf(out->providers[i].driver,
                         sizeof(out->providers[i].driver),
                         "%s",
                         pdrv ? pdrv : "");
                snprintf(out->providers[i].api_key,
                         sizeof(out->providers[i].api_key),
                         "%s",
                         pkey ? pkey : "");
                snprintf(out->providers[i].base_url,
                         sizeof(out->providers[i].base_url),
                         "%s",
                         pburl ? pburl : "");
                parse_string_array(csilk_json_get(p, "models"),
                                   &out->providers[i].models,
                                   &out->providers[i].model_count);
                const csilk_json_t* pi = csilk_json_get(p, "price_input");
                out->providers[i].price_input = pi ? (double)csilk_json_number_value(pi) : 0.0;
                const csilk_json_t* po = csilk_json_get(p, "price_output");
                out->providers[i].price_output = po ? (double)csilk_json_number_value(po) : 0.0;
            }
        }
    }

    const char* dp = csilk_json_get_string(root, "default_provider");
    if (dp) {
        snprintf(out->default_provider, sizeof(out->default_provider), "%s", dp);
    }
    const char* dm = csilk_json_get_string(root, "default_model");
    if (dm) {
        snprintf(out->default_model, sizeof(out->default_model), "%s", dm);
    }
    const csilk_json_t* cs_val = csilk_json_get(root, "context_size");
    out->context_size = cs_val ? (int)csilk_json_number_value(cs_val) : 20;
    if (out->context_size < 5) {
        out->context_size = 20;
    }
    const char* sp = csilk_json_get_string(root, "system_prompt");
    if (sp) {
        snprintf(out->system_prompt, sizeof(out->system_prompt), "%s", sp);
    }
    const char* pm = csilk_json_get_string(root, "privacy_mode");
    snprintf(out->privacy_mode, sizeof(out->privacy_mode), "%s", (pm && pm[0]) ? pm : "full");

    snprintf(out->vector.driver, sizeof(out->vector.driver), "%s", "none");
    snprintf(out->vector.collection, sizeof(out->vector.collection), "%s", "pico_agent_memories");
    const csilk_json_t* vec = csilk_json_get(root, "vector");
    if (vec && csilk_json_is_object(vec)) {
        const char* vdrv = csilk_json_get_string(vec, "driver");
        const char* vep = csilk_json_get_string(vec, "endpoint");
        const char* vak = csilk_json_get_string(vec, "api_key");
        const char* vcol = csilk_json_get_string(vec, "collection");
        const char* epv = csilk_json_get_string(vec, "embedding_provider");
        const char* ebu = csilk_json_get_string(vec, "embedding_base_url");
        const char* eak = csilk_json_get_string(vec, "embedding_api_key");
        const char* emd = csilk_json_get_string(vec, "embedding_model");
        const csilk_json_t* edim = csilk_json_get(vec, "embedding_dim");

        if (vdrv && (strcmp(vdrv, "qdrant") == 0 || strcmp(vdrv, "none") == 0)) {
            snprintf(out->vector.driver, sizeof(out->vector.driver), "%s", vdrv);
        }
        if (vep) {
            snprintf(out->vector.endpoint, sizeof(out->vector.endpoint), "%s", vep);
        }
        if (vak) {
            snprintf(out->vector.api_key, sizeof(out->vector.api_key), "%s", vak);
        }
        if (vcol && vcol[0]) {
            snprintf(out->vector.collection, sizeof(out->vector.collection), "%s", vcol);
        }
        if (epv) {
            snprintf(out->vector.embedding_provider,
                     sizeof(out->vector.embedding_provider),
                     "%s",
                     epv);
        }
        if (ebu) {
            snprintf(out->vector.embedding_base_url,
                     sizeof(out->vector.embedding_base_url),
                     "%s",
                     ebu);
        }
        if (eak) {
            snprintf(
                out->vector.embedding_api_key, sizeof(out->vector.embedding_api_key), "%s", eak);
        }
        if (emd) {
            snprintf(out->vector.embedding_model, sizeof(out->vector.embedding_model), "%s", emd);
        }
        if (edim && csilk_json_is_number(edim)) {
            int d = (int)csilk_json_number_value(edim);
            out->vector.embedding_dim = d > 0 ? d : 0;
        }
    }
    return 0;
}

/**
 * @brief Parse and load AI configuration from a JSON string
 *
 * @param[in] json JSON string
 * @param[out] out target configuration object
 * @return int 0 on success, -1 on failure
 */
int
ai_config_load_json(const char* json, ai_config_t* out)
{
    memset(out, 0, sizeof(*out));
    if (!json || !json[0]) {
        return -1;
    }
    csilk_json_t* root = csilk_json_parse(json);
    if (!root) {
        return -1;
    }
    int rc = ai_config_parse_root(root, out);
    csilk_json_free(root);
    return rc;
}

/**
 * @brief Read and load AI configuration from a file
 *
 * @param[in] path file path
 * @param[out] out target configuration object
 * @return int 0 on success, -1 on failure
 */
int
ai_config_load(const char* path, ai_config_t* out)
{
    memset(out, 0, sizeof(*out));
    FILE* f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    char   buf[65536];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    int rc = ai_config_load_json(buf, out);
    explicit_bzero(buf, sizeof(buf));
    return rc;
}

/**
 * @brief Serialize and write AI configuration to a file
 *
 * @param[in] path file path
 * @param[in] cfg configuration struct
 * @return int 0 on success, -1 on failure
 */
int
ai_config_save(const char* path, const ai_config_t* cfg)
{
    csilk_json_t* root = csilk_json_object();
    if (!root) {
        return -1;
    }

    csilk_json_t* prov_arr = csilk_json_array();
    for (int i = 0; i < cfg->provider_count; i++) {
        csilk_json_t* p = csilk_json_object();
        csilk_json_add_string(p, "id", cfg->providers[i].id);
        csilk_json_add_string(p, "name", cfg->providers[i].name);
        if (cfg->providers[i].driver[0] != '\0') {
            csilk_json_add_string(p, "driver", cfg->providers[i].driver);
        }
        csilk_json_add_string(p, "api_key", cfg->providers[i].api_key);
        csilk_json_add_string(p, "base_url", cfg->providers[i].base_url);
        csilk_json_t* ml = csilk_json_array();
        for (int j = 0; j < cfg->providers[i].model_count; j++) {
            csilk_json_array_append(ml, csilk_json_string_new(cfg->providers[i].models[j]));
        }
        csilk_json_add_array(p, "models", ml);
        if (cfg->providers[i].price_input > 0.0 || cfg->providers[i].price_output > 0.0) {
            csilk_json_add_number(p, "price_input", cfg->providers[i].price_input);
            csilk_json_add_number(p, "price_output", cfg->providers[i].price_output);
        }
        csilk_json_array_append(prov_arr, p);
    }
    csilk_json_add_array(root, "providers", prov_arr);
    csilk_json_add_string(root, "default_provider", cfg->default_provider);
    csilk_json_add_string(root, "default_model", cfg->default_model);
    csilk_json_add_int(root, "context_size", cfg->context_size);
    csilk_json_add_string(root, "system_prompt", cfg->system_prompt);
    csilk_json_add_string(
        root, "privacy_mode", cfg->privacy_mode[0] ? cfg->privacy_mode : "full");
    csilk_json_t* vec_obj = csilk_json_object();
    csilk_json_add_string(
        vec_obj, "driver", cfg->vector.driver[0] ? cfg->vector.driver : "none");
    csilk_json_add_string(vec_obj, "endpoint", cfg->vector.endpoint);
    csilk_json_add_string(vec_obj, "api_key", cfg->vector.api_key);
    csilk_json_add_string(
        vec_obj,
        "collection",
        cfg->vector.collection[0] ? cfg->vector.collection : "pico_agent_memories");
    csilk_json_add_string(vec_obj, "embedding_provider", cfg->vector.embedding_provider);
    csilk_json_add_string(vec_obj, "embedding_base_url", cfg->vector.embedding_base_url);
    csilk_json_add_string(vec_obj, "embedding_api_key", cfg->vector.embedding_api_key);
    csilk_json_add_string(vec_obj, "embedding_model", cfg->vector.embedding_model);
    csilk_json_add_int(vec_obj, "embedding_dim", cfg->vector.embedding_dim);
    csilk_json_add_object(root, "vector", vec_obj);

    size_t slen = 0;
    char*  json = csilk_json_serialize(root, &slen);
    csilk_json_free(root);
    if (!json) {
        return -1;
    }

    char dir[512];
    strncpy(dir, path, sizeof(dir) - 1);
    dir[sizeof(dir) - 1] = '\0';
    char* slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdir(dir, 0755);
    }

    char tmp_path[576];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", path);
    int fd = mkstemp(tmp_path);
    if (fd < 0) {
        explicit_bzero(json, slen);
        free(json);
        return -1;
    }
    (void)fchmod(fd, 0600);
    size_t written = 0;
    int    write_err = 0;
    while (written < slen) {
        ssize_t w = write(fd, json + written, slen - written);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            write_err = -1;
            break;
        }
        written += (size_t)w;
    }
    int fsync_err = (write_err == 0) ? fsync(fd) : -1;
    int close_err = close(fd);
    if (write_err != 0 || fsync_err != 0 || close_err != 0) {
        unlink(tmp_path);
        explicit_bzero(json, slen);
        free(json);
        return -1;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        explicit_bzero(json, slen);
        free(json);
        return -1;
    }
    explicit_bzero(json, slen);
    free(json);
    return 0;
}

/**
 * @brief Free all heap memory held by an AI configuration object
 *
 * @param[in,out] cfg target configuration object
 */
void
ai_config_free(ai_config_t* cfg)
{
    if (!cfg) {
        return;
    }
    explicit_bzero(cfg->vector.api_key, sizeof(cfg->vector.api_key));
    explicit_bzero(cfg->vector.embedding_api_key, sizeof(cfg->vector.embedding_api_key));
    if (cfg->providers) {
        for (int i = 0; i < cfg->provider_count; i++) {
            explicit_bzero(cfg->providers[i].api_key, sizeof(cfg->providers[i].api_key));
            free_string_array(cfg->providers[i].models);
        }
        free(cfg->providers);
        cfg->providers = NULL;
        cfg->provider_count = 0;
    }
}

/**
 * @brief Get a configuration pointer by provider ID
 *
 * @param[in] cfg configuration struct
 * @param[in] provider_id provider ID
 * @return ai_provider_t* provider config pointer, or NULL if not found
 */
ai_provider_t*
ai_config_find_provider(const ai_config_t* cfg, const char* provider_id)
{
    if (!cfg || !provider_id || !provider_id[0] || !cfg->providers) {
        return NULL;
    }
    for (int i = 0; i < cfg->provider_count; i++) {
        if (strcmp(cfg->providers[i].id, provider_id) == 0) {
            return &cfg->providers[i];
        }
    }
    return NULL;
}

/**
 * @brief Get the current default provider configuration
 *
 * @param[in] cfg configuration struct
 * @return ai_provider_t* default provider config pointer, or NULL if not found
 */
ai_provider_t*
ai_config_default_provider(const ai_config_t* cfg)
{
    if (!cfg || !cfg->default_provider[0]) {
        return NULL;
    }
    return ai_config_find_provider(cfg, cfg->default_provider);
}

void
ai_vector_config_resolve_effective(const ai_vector_config_t* base, ai_vector_config_t* out)
{
    if (!out) {
        return;
    }
    if (base) {
        *out = *base;
    } else {
        memset(out, 0, sizeof(*out));
    }
    if (!out->driver[0]) {
        snprintf(out->driver, sizeof(out->driver), "%s", "none");
    }
    if (!out->collection[0]) {
        snprintf(out->collection, sizeof(out->collection), "%s", "pico_agent_memories");
    }

    const char* env_drv = getenv("PICO_AGENT_VECTOR_DRIVER");
    if (env_drv && env_drv[0]) {
        snprintf(out->driver, sizeof(out->driver), "%s", env_drv);
    }
    const char* env_ep = getenv("PICO_AGENT_VECTOR_ENDPOINT");
    if (env_ep && env_ep[0]) {
        snprintf(out->endpoint, sizeof(out->endpoint), "%s", env_ep);
    }
    const char* env_ak = getenv("PICO_AGENT_VECTOR_API_KEY");
    if (env_ak && env_ak[0]) {
        snprintf(out->api_key, sizeof(out->api_key), "%s", env_ak);
    }
    const char* env_col = getenv("PICO_AGENT_VECTOR_COLLECTION");
    if (env_col && env_col[0]) {
        snprintf(out->collection, sizeof(out->collection), "%s", env_col);
    }
    const char* env_epv = getenv("PICO_AGENT_EMBEDDING_PROVIDER");
    if (env_epv && env_epv[0]) {
        snprintf(out->embedding_provider, sizeof(out->embedding_provider), "%s", env_epv);
    }
    const char* env_ebu = getenv("PICO_AGENT_EMBEDDING_BASE_URL");
    if (env_ebu && env_ebu[0]) {
        snprintf(out->embedding_base_url, sizeof(out->embedding_base_url), "%s", env_ebu);
    }
    const char* env_eak = getenv("PICO_AGENT_EMBEDDING_API_KEY");
    if (env_eak && env_eak[0]) {
        snprintf(out->embedding_api_key, sizeof(out->embedding_api_key), "%s", env_eak);
    }
    const char* env_emd = getenv("PICO_AGENT_EMBEDDING_MODEL");
    if (env_emd && env_emd[0]) {
        snprintf(out->embedding_model, sizeof(out->embedding_model), "%s", env_emd);
    }
    const char* env_edim = getenv("PICO_AGENT_EMBEDDING_DIM");
    if (env_edim && env_edim[0]) {
        int d = atoi(env_edim);
        if (d > 0) {
            out->embedding_dim = d;
        }
    }
}
