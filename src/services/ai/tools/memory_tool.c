#include "services/ai/tools/memory_tool.h"
#include "application/ai/config_provider.h"
#include "application/ai/memory_usecases.h"
#include "common/ai_config.h"
#include "common/db.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/memory_ranker.h"
#include "services/ai/memory/user_memory.h"
#include "services/ai/memory/vector_store.h"
#include "services/ai/model/vision.h"
#include "services/ai/tools/mask.h"
#include "services/ai/tools/tool_helpers.h"
#include "services/ai/tools/tool_spec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static csilk_json_t*
clone_scrubbed_value(const csilk_json_t* src)
{
    if (!src) {
        return NULL;
    }
    if (csilk_json_is_array(src)) {
        csilk_json_t* arr = csilk_json_array();
        if (!arr) {
            return NULL;
        }
        size_t n = csilk_json_array_size(src);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* item = csilk_json_array_get(src, i);
            csilk_json_t* child = (csilk_json_is_object(item) || csilk_json_is_array(item))
                                      ? clone_scrubbed_value(item)
                                      : csilk_json_copy(item);
            if (child) {
                csilk_json_array_append(arr, child);
            }
        }
        return arr;
    }
    if (!csilk_json_is_object(src)) {
        return csilk_json_copy(src);
    }

    csilk_json_t* obj = csilk_json_object();
    if (!obj) {
        return NULL;
    }
    size_t n = csilk_json_object_size(src);
    for (size_t i = 0; i < n; i++) {
        const char*         k = csilk_json_object_key(src, i);
        const csilk_json_t* v = csilk_json_object_val(src, i);
        if (!k || !v) {
            continue;
        }
        if (csilk_json_is_object(v)) {
            csilk_json_t* child = clone_scrubbed_value(v);
            if (child) {
                csilk_json_add_object(obj, k, child);
            }
        } else if (csilk_json_is_array(v)) {
            csilk_json_t* child = clone_scrubbed_value(v);
            if (child) {
                csilk_json_add_array(obj, k, child);
            }
        } else if (csilk_json_is_string(v)) {
            const char* raw = csilk_json_string_value(v);
            if (raw && raw[0] &&
                (strcmp(k, "title") == 0 || strcmp(k, "content") == 0 ||
                 strcmp(k, "summary") == 0)) {
                char* scrubbed = ai_vision_sanitize_output_text(raw, AI_PRIVACY_RATIO_ONLY);
                if (scrubbed) {
                    csilk_json_add_string(obj, k, scrubbed);
                    free(scrubbed);
                } else {
                    char buf[512];
                    ai_mask_pii_text(raw, buf, sizeof(buf));
                    csilk_json_add_string(obj, k, buf);
                }
            } else {
                csilk_json_add_string(obj, k, raw ? raw : "");
            }
        } else if (csilk_json_is_bool(v)) {
            csilk_json_add_bool(obj, k, csilk_json_bool_value(v));
        } else if (csilk_json_is_number(v)) {
            double  d = csilk_json_number_value(v);
            int64_t iv = csilk_json_int_value(v);
            if ((double)iv == d) {
                csilk_json_add_int(obj, k, iv);
            } else {
                csilk_json_add_number(obj, k, d);
            }
        } else if (csilk_json_is_null(v)) {
            csilk_json_add_null(obj, k);
        }
    }
    return obj;
}

static char*
serialize_with_privacy(csilk_json_t* obj, ai_privacy_mode_t mode)
{
    if (!obj) {
        return ai_tool_json_error("internal error", 0);
    }
    if (mode != AI_PRIVACY_RATIO_ONLY) {
        return ai_tool_json_serialize_free(obj);
    }
    csilk_json_t* scrubbed = clone_scrubbed_value(obj);
    /* scrubbed 借用 obj 的 key 指针（csilk_json_add_* 不深拷 key），必须在 free(obj) 前完成序列化 */
    char* out = ai_tool_json_serialize_free(scrubbed);
    csilk_json_free(obj);
    return out;
}

static char*
exec_list_user_memories(const ai_tool_t*         tool,
                        const ai_tool_context_t* ctx,
                        const csilk_json_t*      args)
{
    (void)tool;
    if (!ai_tool_ctx_valid(ctx)) {
        return ai_tool_json_error("invalid context", 0);
    }

    const char* kind = args ? csilk_json_get_string(args, "kind") : NULL;
    if (kind && !kind[0]) {
        kind = NULL;
    }

    int64_t       ledger_id = ai_tool_resolve_ledger_id(ctx, args, false);
    csilk_json_t* res = NULL;
    int           code = 0;
    char          msg[256] = {0};
    if (mf_memory_usecase_list(ctx->pool,
                               ctx->user_id,
                               ledger_id,
                               kind,
                               "active",
                               NULL,
                               false,
                               false,
                               &res,
                               &code,
                               msg,
                               sizeof(msg)) != 0) {
        return ai_tool_json_error(msg[0] ? msg : "查询用户长期记忆失败", code);
    }

    ai_privacy_mode_t mode = ai_tool_effective_privacy_mode(ctx);
    return serialize_with_privacy(res, mode);
}

static char*
exec_save_user_memory(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    if (!ai_tool_ctx_valid(ctx)) {
        return ai_tool_json_error("invalid context", 0);
    }

    const char* kind = args ? csilk_json_get_string(args, "kind") : NULL;
    const char* raw_content = args ? csilk_json_get_string(args, "content") : NULL;
    const char* raw_title = args ? csilk_json_get_string(args, "title") : NULL;
    const char* raw_key = args ? csilk_json_get_string(args, "memory_key") : NULL;
    const char* scope = args ? csilk_json_get_string(args, "scope") : NULL;
    const char* expires_at = args ? csilk_json_get_string(args, "expires_at") : NULL;
    const char* ent_type = args ? csilk_json_get_string(args, "linked_entity_type") : NULL;
    int64_t     ent_id = args ? db_get_int(args, "linked_entity_id") : 0;

    int pinned = -1;
    if (args && csilk_json_get(args, "pinned")) {
        pinned = csilk_json_get_bool(args, "pinned") ? 1 : 0;
    }

    int64_t eff_ledger_id = 0;
    if (scope && strcmp(scope, "ledger") == 0) {
        eff_ledger_id = ai_tool_resolve_ledger_id(ctx, args, false);
    } else if (args && db_get_int(args, "ledger_id") > 0) {
        eff_ledger_id = db_get_int(args, "ledger_id");
    }

    ai_privacy_mode_t mode = ai_tool_effective_privacy_mode(ctx);

    mf_memory_save_cmd_t cmd = {
        .user_id = ctx->user_id,
        .ledger_id = eff_ledger_id,
        .kind = kind,
        .memory_key = raw_key,
        .title = raw_title,
        .content = raw_content,
        .source = "ai",
        .pinned = pinned,
        .enabled = 1,
        .locked = 0,
        .expires_at = expires_at,
        .source_session_id = ctx->session_id,
        .privacy_mode = (int)mode,
        .linked_entity_type = (ent_type && ent_type[0]) ? ent_type : NULL,
        .linked_entity_id = ent_id,
    };

    csilk_json_t* saved = NULL;
    int           code = 0;
    char          msg[256] = {0};
    if (mf_memory_usecase_save(ctx->pool, &cmd, &saved, &code, msg, sizeof(msg)) != 0) {
        return ai_tool_json_error(msg[0] ? msg : "保存长期记忆失败", code);
    }

    csilk_json_add_bool(saved, "success", true);
    csilk_json_add_bool(saved, "memory_saved", true);
    csilk_json_add_bool(saved, "undoable", true);
    csilk_json_add_string(saved, "message", "已记住该财务偏好，后续对话将自动生效");
    return serialize_with_privacy(saved, mode);
}

static char*
exec_delete_user_memory(const ai_tool_t*         tool,
                        const ai_tool_context_t* ctx,
                        const csilk_json_t*      args)
{
    (void)tool;
    if (!ai_tool_ctx_valid(ctx)) {
        return ai_tool_json_error("invalid context", 0);
    }

    int64_t       mem_id = args ? db_get_int(args, "memory_id") : 0;
    const char*   raw_key = args ? csilk_json_get_string(args, "memory_key") : NULL;
    int64_t       ledger_id = ai_tool_resolve_ledger_id(ctx, args, false);
    int           code = 0;
    char          msg[256] = {0};
    csilk_json_t* prev_snapshot = NULL;

    if (mem_id > 0) {
        if (mf_memory_usecase_delete_ex(ctx->pool,
                                        ctx->user_id,
                                        mem_id,
                                        true,
                                        &prev_snapshot,
                                        &code,
                                        msg,
                                        sizeof(msg)) != 0) {
            return ai_tool_json_error(msg[0] ? msg : "记忆条目不存在或无权限", code);
        }
    } else if (raw_key && raw_key[0]) {
        if (mf_memory_usecase_delete_by_key_ex(ctx->pool,
                                               ctx->user_id,
                                               ledger_id,
                                               raw_key,
                                               true,
                                               &mem_id,
                                               &prev_snapshot,
                                               &code,
                                               msg,
                                               sizeof(msg)) != 0) {
            return ai_tool_json_error(msg[0] ? msg : "未找到对应的 memory_key", code);
        }
    } else {
        return ai_tool_json_error("请提供 memory_id 或 memory_key", 1002);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "success", true);
    csilk_json_add_bool(res, "memory_deleted", true);
    csilk_json_add_bool(res, "undoable", true);
    csilk_json_add_number(res, "id", (double)mem_id);
    csilk_json_add_string(res, "message", "已删除该条财务记忆");
    if (prev_snapshot) {
        csilk_json_add_object(res, "previous", prev_snapshot);
    }
    return serialize_with_privacy(res, ai_tool_effective_privacy_mode(ctx));
}

typedef struct {
    size_t idx;
    int    lex_score;
    bool   lex_hit;
    int    lex_rank;
    int    vec_rank;
    double final_score;
    char   match_mode[16];
} sess_rank_t;

static int
cmp_sess_lex_desc(const void* a, const void* b)
{
    const sess_rank_t* ra = (const sess_rank_t*)a;
    const sess_rank_t* rb = (const sess_rank_t*)b;
    if (rb->lex_score != ra->lex_score) {
        return rb->lex_score - ra->lex_score;
    }
    return (ra->idx > rb->idx) - (ra->idx < rb->idx);
}

static int
cmp_sess_rank_desc(const void* a, const void* b)
{
    const sess_rank_t* ra = (const sess_rank_t*)a;
    const sess_rank_t* rb = (const sess_rank_t*)b;
    if (rb->final_score > ra->final_score + 1e-9) {
        return 1;
    }
    if (ra->final_score > rb->final_score + 1e-9) {
        return -1;
    }
    return (ra->idx > rb->idx) - (ra->idx < rb->idx);
}

static char*
exec_search_past_sessions(const ai_tool_t*         tool,
                          const ai_tool_context_t* ctx,
                          const csilk_json_t*      args)
{
    (void)tool;
    if (!ai_tool_ctx_valid(ctx)) {
        return ai_tool_json_error("invalid context", 0);
    }
    const char* query = args ? csilk_json_get_string(args, "query") : NULL;
    int64_t     lim_i = args ? db_get_int(args, "limit") : 0;
    size_t      limit = (lim_i > 0 && lim_i <= 15) ? (size_t)lim_i : 5;

    csilk_json_t* rows = mf_ai_summary_list_recent(
        (csilk_db_pool_t*)ctx->pool, ctx->user_id, ctx->session_id, 60);
    if (!rows || !csilk_json_is_array(rows) || csilk_json_array_size(rows) == 0) {
        if (rows) {
            csilk_json_free(rows);
        }
        csilk_json_t* empty = csilk_json_object();
        csilk_json_add_number(empty, "total", 0);
        csilk_json_add_array(empty, "sessions", csilk_json_array());
        return ai_tool_json_serialize_free(empty);
    }

    mem_query_token_t qtoks[MEM_MAX_QUERY_TOKENS];
    double            qidf[MEM_MAX_QUERY_TOKENS];
    size_t            qtok_cnt = 0;
    bool              has_q = (query && query[0] != '\0');
    if (has_q) {
        ai_memory_tokenize(query, qtoks, &qtok_cnt);
        ai_memory_append_domain_tokens(query, NULL, qtoks, &qtok_cnt);
        ai_memory_compute_idf(rows, qtoks, qtok_cnt, qidf);
    }

    size_t       n = csilk_json_array_size(rows);
    sess_rank_t* ranks = (sess_rank_t*)calloc(n, sizeof(sess_rank_t));
    if (!ranks) {
        csilk_json_free(rows);
        return ai_tool_json_error("out of memory", 0);
    }

    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* r = csilk_json_array_get(rows, i);
        const char*         t = r ? csilk_json_get_string(r, "title") : "";
        const char*         s = r ? csilk_json_get_string(r, "summary_text") : "";
        ranks[i].idx = i;
        ranks[i].lex_rank = -1;
        ranks[i].vec_rank = -1;
        if (!has_q || qtok_cnt == 0) {
            ranks[i].lex_score = (int)(n - i);
            ranks[i].lex_hit = true;
            ranks[i].final_score = (double)(n - i);
            snprintf(ranks[i].match_mode, sizeof(ranks[i].match_mode), "recent");
        } else {
            bool hit = false;
            int  sc = ai_memory_score_lexical(t ? t : "", "", s ? s : "", qtoks, qidf, qtok_cnt, &hit);
            ranks[i].lex_score = sc;
            ranks[i].lex_hit = hit;
            ranks[i].final_score = (double)sc;
            snprintf(ranks[i].match_mode, sizeof(ranks[i].match_mode), "%s", hit ? "lexical" : "");
        }
    }

    ai_privacy_mode_t mode = ai_tool_effective_privacy_mode(ctx);
    mf_vector_hit_t   vhits[10];
    size_t            vhcnt = 0;
    if (has_q) {
        ai_config_t*            cfg = ai_config_acquire();
        ai_vector_config_t      vcfg;
        ai_embedding_endpoint_t ep;
        ai_vector_config_resolve_effective(cfg ? &cfg->vector : NULL, &vcfg);
        ai_embedding_resolve_endpoint(cfg, &vcfg, &ep);
        if (cfg) {
            ai_config_release(cfg);
        }
        if (mf_vector_store_is_enabled(&vcfg) && ai_embedding_allowed_for_privacy(mode, &ep)) {
            float* qvec = NULL;
            size_t qdim = 0;
            char   err[128] = {0};
            if (ai_embedding_generate_ex(
                    &ep, query, "query", ep.is_local ? 2000 : 4000, &qvec, &qdim, err, sizeof(err)) ==
                    0 &&
                qvec && qdim > 0) {
                (void)mf_vector_store_search_sessions(&vcfg,
                                                      qvec,
                                                      qdim,
                                                      ctx->user_id,
                                                      ctx->session_id,
                                                      10,
                                                      0.30f,
                                                      vhits,
                                                      10,
                                                      &vhcnt,
                                                      err,
                                                      sizeof(err));
            }
            free(qvec);
        }
        explicit_bzero(&vcfg, sizeof(vcfg));
        ai_embedding_endpoint_clear(&ep);
    }

    if (has_q && vhcnt > 0) {
        qsort(ranks, n, sizeof(sess_rank_t), cmp_sess_lex_desc);
        int next_lex = 0;
        for (size_t i = 0; i < n; i++) {
            if (ranks[i].lex_hit) {
                ranks[i].lex_rank = next_lex++;
            }
            const csilk_json_t* r = csilk_json_array_get(rows, ranks[i].idx);
            int64_t             sid = r ? db_get_int(r, "session_id") : 0;
            int                 vrank = -1;
            float               vscore = 0.0f;
            for (size_t k = 0; k < vhcnt; k++) {
                if (vhits[k].session_id == sid || vhits[k].id == (1000000000000LL + sid)) {
                    vrank = (int)k;
                    vscore = vhits[k].score;
                    break;
                }
            }
            ranks[i].vec_rank = vrank;
            double lex_rrf =
                (ranks[i].lex_rank >= 0) ? (1.0 / (20.0 + (double)ranks[i].lex_rank)) : 0.0;
            double vec_rrf = (vrank >= 0) ? (1.3 / (20.0 + (double)vrank)) : 0.0;
            double vec_bonus = (vrank >= 0) ? ((double)vscore * 120.0) : 0.0;
            ranks[i].final_score =
                (double)ranks[i].lex_score + (lex_rrf + vec_rrf) * 2000.0 + vec_bonus;
            if (vrank >= 0) {
                snprintf(ranks[i].match_mode,
                         sizeof(ranks[i].match_mode),
                         "%s",
                         ranks[i].lex_hit ? "hybrid" : "vector");
            }
        }
    }

    if (n > 1) {
        qsort(ranks, n, sizeof(sess_rank_t), cmp_sess_rank_desc);
    }

    csilk_json_t* out_arr = csilk_json_array();
    for (size_t i = 0; i < n && csilk_json_array_size(out_arr) < limit; i++) {
        if (has_q && qtok_cnt > 0 && !ranks[i].lex_hit && ranks[i].vec_rank < 0) {
            continue;
        }
        const csilk_json_t* r = csilk_json_array_get(rows, ranks[i].idx);
        csilk_json_t*       item = csilk_json_object();
        csilk_json_add_int(item, "session_id", db_get_int(r, "session_id"));
        csilk_json_add_string(item, "title", csilk_json_get_string(r, "title"));
        csilk_json_add_string(item, "summary", csilk_json_get_string(r, "summary_text"));
        csilk_json_add_string(item, "updated_at", csilk_json_get_string(r, "updated_at"));
        csilk_json_add_string(item, "match_mode", ranks[i].match_mode);
        csilk_json_add_number(item, "score", ranks[i].final_score);
        csilk_json_array_append(out_arr, item);
    }
    free(ranks);
    csilk_json_free(rows);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_number(res, "total", (double)csilk_json_array_size(out_arr));
    csilk_json_add_array(res, "sessions", out_arr);
    return serialize_with_privacy(res, mode);
}

static const ai_tool_spec_t s_memory_tool_specs[] = {
    {
     .name = "list_user_memories",
     .description = "查看当前用户已保存的跨会话长期财务记忆（画像、记账偏好、风控规则、事实）",
     .permission = AI_PERM_READ,
     .risk = AI_RISK_LOW,
     .execute = exec_list_user_memories,
     .param_count = 2,
     .params =
            {
                AI_TOOL_PARAM_ENUM("kind",
                                   "可选分类筛选：profile, preference, rule, fact",
                                   false,
                                   "profile",
                                   "preference",
                                   "rule",
                                   "fact"),
                AI_TOOL_PARAM("ledger_id", "integer", "可选账本 ID"),
            }, },
    {
     .name = "save_user_memory",
     .description =
            "将用户在对话中表达的长期财务画像、默认账户/"
            "分类偏好、风控阈值或个人财务规则持久化保存；"
            "同 memory_key 会自动覆盖更新，无需用户点卡片确认，前端会自动显示可撤销轻提示",
     .permission = AI_PERM_WRITE,
     .risk = AI_RISK_LOW,
     .is_mutation = true,
     .ratio_only_allowed = true,
     .requires_id = false,
     .execute = exec_save_user_memory,
     .param_count = 9,
     .params =
            {
                AI_TOOL_PARAM_ENUM(
                    "kind",
                    "记忆类型：profile(画像), preference(偏好), rule(规则), fact(事实)",
                    true,
                    "profile",
                    "preference",
                    "rule",
                    "fact"),
                AI_TOOL_PARAM_REQ(
                    "content", "string", "具体规则或偏好内容（简洁明确，不超过 200 字）"),
                AI_TOOL_PARAM("title", "string", "简短标题（如 默认餐饮账户、保守风控偏好）"),
                AI_TOOL_PARAM(
                    "memory_key",
                    "string",
                    "可选幂等键（建议用 profile.*/pref.*/rule.*/fact.*；更新旧记忆时复用已有 key）"),
                AI_TOOL_PARAM_ENUM("scope",
                                   "作用域：global(全局, 默认) 或 ledger(当前账本)",
                                   false,
                                   "global",
                                   "ledger"),
                AI_TOOL_PARAM("pinned", "boolean", "是否置顶优先注入，默认 false"),
                AI_TOOL_PARAM("expires_at",
                              "string",
                              "可选过期日期（YYYY-MM-DD，仅用于阶段性事实或临时计划）"),
                AI_TOOL_PARAM_ENUM("linked_entity_type",
                                   "可选关联业务实体类型：asset / account / category / ledger",
                                   false,
                                   "asset",
                                   "account",
                                   "category",
                                   "ledger"),
                AI_TOOL_PARAM("linked_entity_id",
                              "integer",
                              "可选关联业务实体 ID（与 linked_entity_type 配合用于过时检测）"),
            }, },
    {
     .name = "delete_user_memory",
     .description = "删除用户明确要求遗忘或作废的长期财务记忆条目",
     .permission = AI_PERM_WRITE,
     .risk = AI_RISK_LOW,
     .is_mutation = true,
     .ratio_only_allowed = true,
     .requires_id = false,
     .execute = exec_delete_user_memory,
     .param_count = 3,
     .params =
            {
                AI_TOOL_PARAM("memory_id", "integer", "记忆条目 ID"),
                AI_TOOL_PARAM("memory_key", "string", "记忆幂等键"),
                AI_TOOL_PARAM("ledger_id", "integer", "可选账本 ID"),
            }, },
    {
     .name = "search_past_sessions",
     .description = "检索历史对话摘要（情景记忆），找回过往讨论过的分析结论、方案测算或决策上下文",
     .permission = AI_PERM_READ,
     .risk = AI_RISK_LOW,
     .ratio_only_allowed = true,
     .execute = exec_search_past_sessions,
     .param_count = 2,
     .params =
            {
                AI_TOOL_PARAM("query", "string", "检索关键词或主题（留空则返回最近历史摘要）"),
                AI_TOOL_PARAM("limit", "integer", "返回条数上限（默认 5，最大 15）"),
            }, },
};

void
ai_tool_memory_register_all(void)
{
    ai_tool_register_specs(s_memory_tool_specs,
                           sizeof(s_memory_tool_specs) / sizeof(s_memory_tool_specs[0]));
}
