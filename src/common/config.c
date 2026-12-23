/**
 * @file config.c
 * @brief Lightweight JSON config file read/write utility implementation
 *
 * Implements efficient streaming key-value matching reads without parsing a full DOM tree,
 * and multi-key persistent writes using the csilk JSON API.
 */

#include "config.h"
#include "csilk/csilk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

/**
 * @brief Read a string value for a given key from a JSON file
 *
 * @param[in] path config file path
 * @param[in] key config key name
 * @param[out] out buffer to receive the output string
 * @param[in] out_size buffer size
 *
 * @return int 0 on success, -1 on failure
 */
int
config_get_str(const char* path, const char* key, char* out, size_t out_size)
{
    if (!out || out_size == 0) {
        return -1;
    }
    if (!path || !key) {
        out[0] = '\0';
        return -1;
    }
    FILE* f = fopen(path, "r");
    if (!f) {
        out[0] = '\0';
        return -1;
    }
    char   buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    /* Simple key-value matcher - for flat, simple configs */
    char* search = buf;
    char  key_quoted[256];
    snprintf(key_quoted, sizeof(key_quoted), "\"%s\"", key);

    while ((search = strstr(search, key_quoted)) != NULL) {
        search += strlen(key_quoted);
        /* Skip whitespace and colon */
        while (*search == ' ' || *search == '\t' || *search == ':' || *search == ',') {
            search++;
        }
        /* Expect opening quote */
        if (*search == '\0') {
            break;
        }
        if (*search != '"') {
            search++;
            continue;
        }
        search++; /* Skip opening double quote */
        /* Read until closing double quote */
        size_t oi = 0;
        while (*search && *search != '"' && oi < out_size - 1) {
            out[oi++] = *search++;
        }
        out[oi] = '\0';
        return 0;
    }
    out[0] = '\0';
    return -1;
}

/**
 * @brief Write flat key-value pairs to a specified JSON file
 *
 * @param[in] path target file path
 * @param[in] kv NULL-terminated key-value array [k1, v1, k2, v2, ..., NULL]
 *
 * @return int 0 on success, -1 on failure
 */
int
config_set(const char* path, const char** kv)
{
    if (!path || !kv) {
        return -1;
    }

    csilk_json_t* obj = csilk_json_object();
    if (!obj) {
        return -1;
    }

    for (int i = 0; kv[i] && kv[i + 1]; i += 2) {
        csilk_json_add_string(obj, kv[i], kv[i + 1]);
    }

    size_t len = 0;
    char*  json = csilk_json_serialize(obj, &len);
    csilk_json_free(obj);
    if (!json) {
        return -1;
    }

    /* Ensure parent directory exists */
    char dir[512];
    strncpy(dir, path, sizeof(dir) - 1);
    dir[sizeof(dir) - 1] = '\0';
    char* slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdir(dir, 0755);
    }

    FILE* f = fopen(path, "w");
    if (!f) {
        free(json);
        return -1;
    }
    fprintf(f, "%s\n", json);
    fclose(f);
    free(json);
    return 0;
}
