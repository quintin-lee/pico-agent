#include "services/ai/memory/memory_merge.h"
#include "services/ai/memory/memory_merge_internal.h"
#include "application/ai/config_provider.h"
#include "application/ai/memory_usecases.h"
#include "common/ai_config.h"
#include "common/db.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/memory_ranker.h"
#include "services/ai/memory/memory_sync.h"
#include "services/ai/memory/user_memory.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool
same_bucket(const merge_item_t* a, const merge_item_t* b)
{
    return a->ledger_id == b->ledger_id && a->has_expiry == b->has_expiry &&
           a->linked_entity_id == b->linked_entity_id && strcmp(a->kind, b->kind) == 0 &&
           strcmp(a->entity_type, b->entity_type) == 0;
}

static double
cosine_sim(const float* a, const float* b, size_t dim)
{
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (size_t i = 0; i < dim; i++) {
        dot += (double)a[i] * (double)b[i];
        na += (double)a[i] * (double)a[i];
        nb += (double)b[i] * (double)b[i];
    }
    double denom = sqrt(na) * sqrt(nb);
    return (denom > 1e-12) ? (dot / denom) : 0.0;
}

static int
uf_find(int* parent, int x)
{
    while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
    }
    return x;
}

static void
uf_union(int* parent, int a, int b)
{
    int ra = uf_find(parent, a);
    int rb = uf_find(parent, b);
    if (ra != rb) {
        parent[rb] = ra;
    }
}

static bool
is_better_primary(const merge_item_t* cand, const merge_item_t* cur)
{
    if (cand->is_user != cur->is_user) {
        return cand->is_user;
    }
    if (cand->hit_count != cur->hit_count) {
        return cand->hit_count > cur->hit_count;
    }
    size_t clen = strlen(cand->content);
    size_t klen = strlen(cur->content);
    if (clen != klen) {
        return clen > klen;
    }
    int cmp = strcmp(cand->updated_at, cur->updated_at);
    if (cmp != 0) {
        return cmp > 0;
    }
    return cand->id < cur->id;
}

static int
cluster_bucket_vector_or_lexical(merge_item_t*                  items,
                                 const int*                     bidx,
                                 int                            bcnt,
                                 const ai_embedding_endpoint_t* ep,
                                 bool                           use_vec,
                                 int*                           uf_parent)
{
    float** vecs = NULL;
    size_t  dim = 0;
    if (use_vec && ep && bcnt >= 2) {
        const char* texts[MERGE_MAX_ITEMS];
        for (int i = 0; i < bcnt; i++) {
            texts[i] = items[bidx[i]].embed_text;
        }
        char err[128] = {0};
        if (ai_embedding_generate_batch(
                ep, texts, (size_t)bcnt, "passage", 10000, &vecs, &dim, err, sizeof(err)) != 0 ||
            !vecs || dim == 0) {
            if (vecs) {
                for (int i = 0; i < bcnt; i++) {
                    free(vecs[i]);
                }
                free(vecs);
                vecs = NULL;
            }
        }
    }

    for (int i = 0; i < bcnt; i++) {
        for (int j = i + 1; j < bcnt; j++) {
            bool sim = false;
            if (vecs) {
                sim = (cosine_sim(vecs[i], vecs[j], dim) >= (double)MERGE_VEC_COS_THRESHOLD);
            } else {
                sim = (ai_memory_lexical_overlap(items[bidx[i]].embed_text,
                                                 items[bidx[j]].embed_text) >=
                       MERGE_LEX_CLUSTER_THRESHOLD);
            }
            if (sim) {
                uf_union(uf_parent, bidx[i], bidx[j]);
            }
        }
    }

    if (vecs) {
        for (int i = 0; i < bcnt; i++) {
            free(vecs[i]);
        }
        free(vecs);
    }
    return 0;
}

static int
commit_cluster_merge(csilk_db_pool_t*               pool,
                     int64_t             user_id,
                     const merge_item_t* items,
                     const int*          members,
                     int                 mcnt,
                     int                 primary_idx,
                     const char*         mode,
                     const char*         new_title,
                     const char*         new_content,
                     const char*         best_exp)
{
    int64_t          primary_id = items[primary_idx].id;
    csilk_db_pool_t* db = pool;
    db_tx_scope_t    scope;
    if (db_tx_scope_begin(db, "memory_auto_merge", &scope) != 0) {
        return -1;
    }

    csilk_json_t* pri_row = mf_ai_memory_repo_get(pool, user_id, primary_id);
    bool          pri_active =
        (pri_row && csilk_json_get_string(pri_row, "status") &&
         strcmp(csilk_json_get_string(pri_row, "status"), "active") == 0);
    if (pri_row) {
        csilk_json_free(pri_row);
    }
    if (!pri_active) {
        db_tx_scope_rollback(db, &scope);
        return -1;
    }

    bool    sec_active[MERGE_MAX_ITEMS] = {false};
    int64_t delta_hits = 0;
    for (int i = 0; i < mcnt; i++) {
        int idx = members[i];
        if (idx == primary_idx) {
            continue;
        }
        csilk_json_t* srow = mf_ai_memory_repo_get(pool, user_id, items[idx].id);
        sec_active[i] = (srow && csilk_json_get_string(srow, "status") &&
                         strcmp(csilk_json_get_string(srow, "status"), "active") == 0);
        if (srow) {
            csilk_json_free(srow);
        }
        if (sec_active[i] && items[idx].hit_count > 0) {
            delta_hits += items[idx].hit_count;
        }
    }
    if (delta_hits > 0 && mf_ai_memory_repo_add_hits(pool, user_id, primary_id, delta_hits) != 0) {
        db_tx_scope_rollback(db, &scope);
        return -1;
    }

    bool need_exp_upd = items[primary_idx].has_expiry && best_exp[0] &&
                        (!items[primary_idx].expires_at[0] ||
                         strncmp(best_exp, items[primary_idx].expires_at, 10) > 0);
    bool need_text_upd = (new_content != NULL);

    if (need_text_upd || need_exp_upd) {
        if (mf_ai_memory_repo_update_ex(pool,
                                        user_id,
                                        primary_id,
                                        -1,
                                        NULL,
                                        need_text_upd ? new_title : NULL,
                                        need_text_upd ? new_content : NULL,
                                        -1,
                                        -1,
                                        -1,
                                        NULL,
                                        need_exp_upd ? best_exp : NULL,
                                        false) != 0) {
            db_tx_scope_rollback(db, &scope);
            return -1;
        }
    }

    for (int i = 0; i < mcnt; i++) {
        int idx = members[i];
        if (idx == primary_idx || !sec_active[i]) {
            continue;
        }
        if (mf_ai_memory_repo_archive_with_meta(pool, user_id, items[idx].id, mode, primary_id) !=
            0) {
            db_tx_scope_rollback(db, &scope);
            return -1;
        }
        if (mf_ai_memory_outbox_enqueue(pool, user_id, items[idx].id, "delete", "{}") != 0) {
            db_tx_scope_rollback(db, &scope);
            return -1;
        }
    }

    if (need_text_upd || need_exp_upd) {
        csilk_json_t* refreshed = mf_ai_memory_repo_get(pool, user_id, primary_id);
        if (refreshed) {
            mf_memory_usecase_enqueue_sync_in_tx(pool, user_id, refreshed);
            csilk_json_free(refreshed);
        }
    }

    if (db_tx_scope_commit(db, &scope) != 0) {
        db_tx_scope_rollback(db, &scope);
        return -1;
    }
    return 0;
}

int
mf_memory_merge_run_for_user(csilk_db_pool_t*         pool,
                             int64_t       user_id,
                             bool          dry_run,
                             int*          out_clusters,
                             int*          out_archived_cnt,
                             csilk_json_t* archived_ids,
                             csilk_json_t* merges_arr)
{
    if (out_clusters) {
        *out_clusters = 0;
    }
    if (out_archived_cnt) {
        *out_archived_cnt = 0;
    }
    if (!pool || user_id <= 0) {
        return -1;
    }

    csilk_json_t* list =
        mf_ai_memory_repo_list_ex(pool, user_id, 0, false, false, NULL, "active", NULL);
    if (!list || !csilk_json_is_array(list)) {
        if (list) {
            csilk_json_free(list);
        }
        return list ? 0 : -1;
    }

    merge_item_t* items = (merge_item_t*)calloc(MERGE_MAX_ITEMS, sizeof(merge_item_t));
    if (!items) {
        csilk_json_free(list);
        return -1;
    }
    int    cnt = 0;
    size_t raw_n = csilk_json_array_size(list);
    for (size_t i = 0; i < raw_n && cnt < MERGE_MAX_ITEMS; i++) {
        const csilk_json_t* r = csilk_json_array_get(list, i);
        if (!r || db_get_int(r, "pinned") != 0 || db_get_int(r, "locked") != 0) {
            continue;
        }
        merge_item_t* it = &items[cnt++];
        it->id = db_get_int(r, "id");
        it->ledger_id = db_get_int(r, "ledger_id");
        it->linked_entity_id = db_get_int(r, "linked_entity_id");
        it->hit_count = db_get_int(r, "hit_count");
        const char* src = csilk_json_get_string(r, "source");
        it->is_user = (src && strcmp(src, "user") == 0);
        const char* exp = csilk_json_get_string(r, "expires_at");
        it->has_expiry = (exp && exp[0] != '\0');
        snprintf(it->expires_at, sizeof(it->expires_at), "%s", exp ? exp : "");
        snprintf(it->kind,
                 sizeof(it->kind),
                 "%s",
                 csilk_json_get_string(r, "kind") ? csilk_json_get_string(r, "kind") : "fact");
        snprintf(it->entity_type,
                 sizeof(it->entity_type),
                 "%s",
                 csilk_json_get_string(r, "linked_entity_type")
                     ? csilk_json_get_string(r, "linked_entity_type")
                     : "");
        snprintf(it->updated_at,
                 sizeof(it->updated_at),
                 "%s",
                 csilk_json_get_string(r, "updated_at") ? csilk_json_get_string(r, "updated_at")
                                                        : "");
        ai_user_memory_sanitize_text(
            csilk_json_get_string(r, "title") ? csilk_json_get_string(r, "title") : "",
            it->title,
            sizeof(it->title));
        ai_user_memory_sanitize_text(
            csilk_json_get_string(r, "content") ? csilk_json_get_string(r, "content") : "",
            it->content,
            sizeof(it->content));
        if (it->title[0]) {
            snprintf(it->embed_text,
                     sizeof(it->embed_text),
                     "[%s] %s: %s",
                     it->kind,
                     it->title,
                     it->content);
        } else {
            snprintf(it->embed_text, sizeof(it->embed_text), "[%s] %s", it->kind, it->content);
        }
    }
    csilk_json_free(list);

    if (cnt < 2) {
        free(items);
        return 0;
    }

    ai_config_t*            cfg = ai_config_acquire();
    ai_vector_config_t      vcfg;
    ai_embedding_endpoint_t ep;
    ai_vector_config_resolve_effective(cfg ? &cfg->vector : NULL, &vcfg);
    ai_embedding_resolve_endpoint(cfg, &vcfg, &ep);
    ai_privacy_mode_t pm =
        ai_privacy_mode_effective(ai_privacy_mode_from_env(),
                                  ai_privacy_mode_parse(cfg ? cfg->privacy_mode : NULL),
                                  AI_PRIVACY_FULL);
    if (cfg) {
        ai_config_release(cfg);
    }
    bool use_vec = ep.configured && ai_embedding_allowed_for_privacy(pm, &ep);

    int  uf_parent[MERGE_MAX_ITEMS];
    bool bucket_done[MERGE_MAX_ITEMS] = {false};
    for (int i = 0; i < cnt; i++) {
        uf_parent[i] = i;
    }

    for (int i = 0; i < cnt; i++) {
        if (bucket_done[i]) {
            continue;
        }
        int bidx[MERGE_MAX_ITEMS];
        int bcnt = 0;
        for (int j = i; j < cnt; j++) {
            if (!bucket_done[j] && same_bucket(&items[i], &items[j])) {
                bucket_done[j] = true;
                bidx[bcnt++] = j;
            }
        }
        if (bcnt >= 2) {
            (void)cluster_bucket_vector_or_lexical(items, bidx, bcnt, &ep, use_vec, uf_parent);
        }
    }

    explicit_bzero(&vcfg, sizeof(vcfg));
    ai_embedding_endpoint_clear(&ep);

    bool comp_done[MERGE_MAX_ITEMS] = {false};
    int  clusters = 0;
    int  archived_cnt = 0;

    for (int i = 0; i < cnt && clusters < MERGE_MAX_CLUSTERS_PER_RUN; i++) {
        int root = uf_find(uf_parent, i);
        if (comp_done[root]) {
            continue;
        }
        comp_done[root] = true;

        int members[MERGE_MAX_ITEMS];
        int mcnt = 0;
        int user_cnt = 0;
        for (int j = 0; j < cnt; j++) {
            if (uf_find(uf_parent, j) == root) {
                members[mcnt++] = j;
                if (items[j].is_user) {
                    user_cnt++;
                }
            }
        }
        if (mcnt < 2 || user_cnt >= 2) {
            continue;
        }

        int  primary_idx = members[0];
        char best_exp[32] = {0};
        snprintf(best_exp, sizeof(best_exp), "%s", items[members[0]].expires_at);
        for (int k = 1; k < mcnt; k++) {
            int idx = members[k];
            if (is_better_primary(&items[idx], &items[primary_idx])) {
                primary_idx = idx;
            }
            if (items[idx].expires_at[0] &&
                (!best_exp[0] || strncmp(items[idx].expires_at, best_exp, 10) > 0)) {
                snprintf(best_exp, sizeof(best_exp), "%s", items[idx].expires_at);
            }
        }

        const char* mode = "merged_duplicate";
        char        synth_title[200] = {0};
        char        synth_content[960] = {0};
        const char* upd_title = NULL;
        const char* upd_content = NULL;

        if (!mf_memory_merge_cluster_is_rule_only(items, members, mcnt, primary_idx)) {
            if (dry_run) {
                if (mf_memory_merge_can_use_llm()) {
                    mode = "merged_llm";
                }
            } else if (mf_memory_merge_try_llm_synthesize(items,
                                                          members,
                                                          mcnt,
                                                          synth_title,
                                                          sizeof(synth_title),
                                                          synth_content,
                                                          sizeof(synth_content))) {
                mode = "merged_llm";
                upd_title = synth_title[0] ? synth_title : items[primary_idx].title;
                upd_content = synth_content;
            }
        }

        if (!dry_run && commit_cluster_merge(pool,
                                             user_id,
                                             items,
                                             members,
                                             mcnt,
                                             primary_idx,
                                             mode,
                                             upd_title,
                                             upd_content,
                                             best_exp) != 0) {
            ai_embedding_endpoint_clear(&ep);
            free(items);
            return -1;
        }

        csilk_json_t* c_arch = csilk_json_array();
        for (int k = 0; k < mcnt; k++) {
            int idx = members[k];
            if (idx == primary_idx) {
                continue;
            }
            csilk_json_array_append(c_arch, csilk_json_number((double)items[idx].id));
            if (archived_ids) {
                csilk_json_array_append(archived_ids, csilk_json_number((double)items[idx].id));
            }
            archived_cnt++;
        }
        if (merges_arr) {
            csilk_json_t* mobj = csilk_json_object();
            csilk_json_add_int(mobj, "primary_id", items[primary_idx].id);
            csilk_json_add_string(
                mobj, "primary_title", upd_title ? upd_title : items[primary_idx].title);
            csilk_json_add_array(mobj, "archived_ids", c_arch);
            csilk_json_add_string(mobj, "mode", mode);
            csilk_json_array_append(merges_arr, mobj);
        } else {
            csilk_json_free(c_arch);
        }
        clusters++;
    }

    ai_embedding_endpoint_clear(&ep);
    free(items);
    if (!dry_run && archived_cnt > 0) {
        ai_memory_sync_kick(pool);
    }
    if (out_clusters) {
        *out_clusters = clusters;
    }
    if (out_archived_cnt) {
        *out_archived_cnt = archived_cnt;
    }
    return 0;
}
