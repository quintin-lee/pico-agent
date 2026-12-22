#include "services/ai/memory/memory_sync_internal.h"
#include "common/db.h"
#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/user_memory.h"
#include "services/ai/memory/vector_store.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
execute_task_http_only(const sync_task_t* t, sync_completion_t* out_comp)
{
    memset(out_comp, 0, sizeof(*out_comp));
    out_comp->outbox_id = t->outbox_id;
    out_comp->memory_id = t->memory_id;
    snprintf(out_comp->op, sizeof(out_comp->op), "%s", t->op);

    char err[256] = {0};
    if (strcmp(t->op, "delete") == 0) {
        if (mf_vector_store_delete_point(&t->vcfg, t->memory_id, err, sizeof(err)) == 0) {
            out_comp->success = true;
        } else {
            out_comp->success = false;
            snprintf(out_comp->error_msg, sizeof(out_comp->error_msg), "%s", err);
        }
        return;
    }

    if (strcmp(t->op, "purge_user") == 0) {
        if (mf_vector_store_delete_by_user(&t->vcfg, t->user_id, err, sizeof(err)) == 0) {
            out_comp->success = true;
        } else {
            out_comp->success = false;
            snprintf(out_comp->error_msg, sizeof(out_comp->error_msg), "%s", err);
        }
        return;
    }

    /* upsert */
    csilk_json_t* pjson =
        (t->payload_json && t->payload_json[0]) ? csilk_json_parse(t->payload_json) : NULL;
    if (!pjson || !csilk_json_is_object(pjson)) {
        if (pjson) {
            csilk_json_free(pjson);
        }
        snprintf(out_comp->error_msg, sizeof(out_comp->error_msg), "invalid outbox payload");
        return;
    }

    const char* raw_title = csilk_json_get_string(pjson, "title");
    const char* raw_content = csilk_json_get_string(pjson, "content");
    const char* kind = csilk_json_get_string(pjson, "kind");
    char        safe_title[128], safe_content[512];
    ai_user_memory_sanitize_text(raw_title ? raw_title : "", safe_title, sizeof(safe_title));
    ai_user_memory_sanitize_text(
        raw_content ? raw_content : "", safe_content, sizeof(safe_content));
    if (!safe_content[0]) {
        csilk_json_free(pjson);
        snprintf(out_comp->error_msg, sizeof(out_comp->error_msg), "empty memory content");
        return;
    }

    char embed_text[768];
    if (safe_title[0]) {
        snprintf(embed_text,
                 sizeof(embed_text),
                 "[%s] %s: %s",
                 kind ? kind : "fact",
                 safe_title,
                 safe_content);
    } else {
        snprintf(embed_text, sizeof(embed_text), "[%s] %s", kind ? kind : "fact", safe_content);
    }

    float* vec = NULL;
    size_t dim = 0;
    if (ai_embedding_generate(&t->ep, embed_text, 15000, &vec, &dim, err, sizeof(err)) != 0 ||
        !vec || dim == 0) {
        free(vec);
        csilk_json_free(pjson);
        snprintf(out_comp->error_msg,
                 sizeof(out_comp->error_msg),
                 "%s",
                 err[0] ? err : "embedding failed");
        return;
    }

    int64_t point_id = t->memory_id;
    if (point_id <= 0) {
        const char* dt = csilk_json_get_string(pjson, "doc_type");
        if (dt && strcmp(dt, "session_summary") == 0) {
            point_id = db_get_int(pjson, "point_id");
        }
    }
    if (point_id <= 0) {
        free(vec);
        csilk_json_free(pjson);
        snprintf(out_comp->error_msg, sizeof(out_comp->error_msg), "invalid point_id");
        return;
    }

    int urc = mf_vector_store_upsert_point(&t->vcfg, point_id, vec, dim, pjson, err, sizeof(err));
    free(vec);
    csilk_json_free(pjson);

    if (urc == 0) {
        out_comp->success = true;
        snprintf(out_comp->model, sizeof(out_comp->model), "%s", t->ep.model);
        out_comp->dim = (int)dim;
    } else {
        out_comp->success = false;
        snprintf(out_comp->error_msg,
                 sizeof(out_comp->error_msg),
                 "%s",
                 err[0] ? err : "vector upsert failed");
    }
}

bool
ai_memory_sync_tasks_batch_compatible(const sync_task_t* a, const sync_task_t* b)
{
    return a && b && a->memory_id > 0 && b->memory_id > 0 && strcmp(a->op, "upsert") == 0 &&
           strcmp(b->op, "upsert") == 0 && strcmp(a->vcfg.endpoint, b->vcfg.endpoint) == 0 &&
           strcmp(a->vcfg.collection, b->vcfg.collection) == 0 &&
           strcmp(a->ep.base_url, b->ep.base_url) == 0 && strcmp(a->ep.model, b->ep.model) == 0;
}

void
ai_memory_sync_execute_upsert_batch(sync_task_t* const* batch,
                                    size_t              count,
                                    sync_completion_t*  out_comps)
{
    if (count == 1) {
        execute_task_http_only(batch[0], &out_comps[0]);
        return;
    }

    csilk_json_t*       pjsons[16] = {0};
    char*               texts[16] = {0};
    const char*         text_ptrs[16] = {0};
    const csilk_json_t* pl_ptrs[16] = {0};
    int64_t             pids[16] = {0};
    size_t              valid_map[16] = {0};
    size_t              vcnt = 0;

    for (size_t i = 0; i < count && i < 16; i++) {
        const sync_task_t* t = batch[i];
        memset(&out_comps[i], 0, sizeof(out_comps[i]));
        out_comps[i].outbox_id = t->outbox_id;
        out_comps[i].memory_id = t->memory_id;
        snprintf(out_comps[i].op, sizeof(out_comps[i].op), "%s", t->op);

        csilk_json_t* pjson =
            (t->payload_json && t->payload_json[0]) ? csilk_json_parse(t->payload_json) : NULL;
        if (!pjson || !csilk_json_is_object(pjson)) {
            if (pjson) {
                csilk_json_free(pjson);
            }
            snprintf(
                out_comps[i].error_msg, sizeof(out_comps[i].error_msg), "invalid outbox payload");
            continue;
        }
        const char* raw_title = csilk_json_get_string(pjson, "title");
        const char* raw_content = csilk_json_get_string(pjson, "content");
        const char* kind = csilk_json_get_string(pjson, "kind");
        char        safe_title[128], safe_content[512];
        ai_user_memory_sanitize_text(raw_title ? raw_title : "", safe_title, sizeof(safe_title));
        ai_user_memory_sanitize_text(
            raw_content ? raw_content : "", safe_content, sizeof(safe_content));
        if (!safe_content[0]) {
            csilk_json_free(pjson);
            snprintf(
                out_comps[i].error_msg, sizeof(out_comps[i].error_msg), "empty memory content");
            continue;
        }
        char embed_text[768];
        if (safe_title[0]) {
            snprintf(embed_text,
                     sizeof(embed_text),
                     "[%s] %s: %s",
                     kind ? kind : "fact",
                     safe_title,
                     safe_content);
        } else {
            snprintf(embed_text, sizeof(embed_text), "[%s] %s", kind ? kind : "fact", safe_content);
        }
        texts[vcnt] = strdup(embed_text);
        if (!texts[vcnt]) {
            csilk_json_free(pjson);
            snprintf(out_comps[i].error_msg, sizeof(out_comps[i].error_msg), "out of memory");
            continue;
        }
        pjsons[vcnt] = pjson;
        text_ptrs[vcnt] = texts[vcnt];
        pl_ptrs[vcnt] = pjson;
        pids[vcnt] = t->memory_id;
        valid_map[vcnt] = i;
        vcnt++;
    }

    if (vcnt > 0) {
        float** vecs = NULL;
        size_t  dim = 0;
        char    err[256] = {0};
        bool    batch_ok = false;
        if (ai_embedding_generate_batch(
                &batch[0]->ep, text_ptrs, vcnt, "passage", 20000, &vecs, &dim, err, sizeof(err)) ==
                0 &&
            vecs && dim > 0 &&
            mf_vector_store_upsert_points_batch(&batch[0]->vcfg,
                                                pids,
                                                (const float* const*)vecs,
                                                vcnt,
                                                dim,
                                                pl_ptrs,
                                                err,
                                                sizeof(err)) == 0) {
            batch_ok = true;
        }
        if (vecs) {
            for (size_t k = 0; k < vcnt; k++) {
                free(vecs[k]);
            }
            free(vecs);
        }
        for (size_t k = 0; k < vcnt; k++) {
            free(texts[k]);
            csilk_json_free(pjsons[k]);
        }
        if (batch_ok) {
            for (size_t k = 0; k < vcnt; k++) {
                size_t idx = valid_map[k];
                out_comps[idx].success = true;
                snprintf(
                    out_comps[idx].model, sizeof(out_comps[idx].model), "%s", batch[0]->ep.model);
                out_comps[idx].dim = (int)dim;
            }
        } else {
            for (size_t k = 0; k < vcnt; k++) {
                size_t idx = valid_map[k];
                execute_task_http_only(batch[idx], &out_comps[idx]);
            }
        }
    }
}
