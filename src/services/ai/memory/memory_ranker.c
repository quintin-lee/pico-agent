#include "services/ai/memory/memory_ranker.h"
#include "services/ai/memory/user_memory.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

static size_t
utf8_char_byte_len(const unsigned char* s)
{
    unsigned char c = s[0];
    if (c < 0x80) {
        return 1;
    }
    size_t len = 1;
    if ((c & 0xE0) == 0xC0) {
        len = 2;
    } else if ((c & 0xF0) == 0xE0) {
        len = 3;
    } else if ((c & 0xF8) == 0xF0) {
        len = 4;
    }
    for (size_t i = 1; i < len; i++) {
        if (s[i] == '\0' || (s[i] & 0xC0) != 0x80) {
            return 1;
        }
    }
    return len;
}

static bool
contains_ci_local(const char* haystack, const char* needle)
{
    if (!haystack || !needle || !needle[0]) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char* p = haystack; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static bool
is_stopword_token(const char* tok)
{
    static const char* const kStops[] = {
        "帮我", "一下", "这个", "那个", "什么", "怎么", "如何", "是否", "可以", "请问",
        "现在", "目前", "已经", "以及", "我们", "我的", "看看", "计算", "分析", "最近",
        "今天", "刚才", "the",  "and",  "for",  "with", "this", "that", "what", "how",
    };
    for (size_t i = 0; i < sizeof(kStops) / sizeof(kStops[0]); i++) {
        if (strcmp(tok, kStops[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void
push_unique_token_capped(mem_query_token_t* out, size_t* count, size_t cap, const char* tok)
{
    if (!tok || !tok[0] || *count >= cap || *count >= MEM_MAX_QUERY_TOKENS ||
        is_stopword_token(tok)) {
        return;
    }
    for (size_t i = 0; i < *count; i++) {
        if (strcmp(out[i].tok, tok) == 0) {
            return;
        }
    }
    snprintf(out[*count].tok, sizeof(out[*count].tok), "%s", tok);
    (*count)++;
}

static bool
is_finance_cjk_stem(const unsigned char* p, size_t len)
{
    /* 单字金融 stem（短查询兜底）：9 个基础字符 + 贷/息/仓/保/费/币/缴 扩展；
     * 仅对短查询（≤18 字节）生效，避免长文本中单字误召回 */
    static const char* const kStems[] = {"股", "债", "房", "车", "税", "金", "卡", "险", "汇",
                                         "贷", "息", "仓", "保", "费", "币", "缴"};
    if (len != 3) {
        return false;
    }
    for (size_t i = 0; i < sizeof(kStems) / sizeof(kStems[0]); i++) {
        if (memcmp(p, kStems[i], 3) == 0) {
            return true;
        }
    }
    return false;
}

static void
tokenize_with_cap(const char* text, mem_query_token_t* out, size_t* count, size_t cap)
{
    if (!text || !text[0] || !out || !count) {
        return;
    }
    size_t               tlen = strlen(text);
    bool                 short_query = (tlen <= 18);
    const unsigned char* p = (const unsigned char*)text;
    while (*p && *count < cap && *count < MEM_MAX_QUERY_TOKENS) {
        if (isalnum(*p)) {
            char   wbuf[24];
            size_t wi = 0;
            while (*p && isalnum(*p)) {
                if (wi + 1 < sizeof(wbuf)) {
                    wbuf[wi++] = (char)tolower(*p);
                }
                p++;
            }
            wbuf[wi] = '\0';
            if (wi >= 2) {
                push_unique_token_capped(out, count, cap, wbuf);
            }
            continue;
        }
        if (*p >= 0xC0) {
            size_t len1 = utf8_char_byte_len(p);
            if (short_query && is_finance_cjk_stem(p, len1)) {
                char stem[8];
                memcpy(stem, p, len1);
                stem[len1] = '\0';
                push_unique_token_capped(out, count, cap, stem);
            }
            if (len1 >= 2 && p[len1] >= 0xC0) {
                size_t len2 = utf8_char_byte_len(p + len1);
                if (len2 >= 2 && len1 + len2 < sizeof(out[0].tok)) {
                    char bg[24];
                    memcpy(bg, p, len1 + len2);
                    bg[len1 + len2] = '\0';
                    push_unique_token_capped(out, count, cap, bg);
                }
            }
            /* 短查询（≤18 字节）trigram 兜底：让 3~4 字复合词（公积金、提前还款…）
             * 以完整词面成为检索 token，弥补 bigram 跨边界切分的召回缺口 */
            if (short_query && len1 >= 2 && p[len1] >= 0xC0) {
                size_t len2 = utf8_char_byte_len(p + len1);
                if (len2 >= 2 && p[len1 + len2] >= 0xC0) {
                    size_t len3 = utf8_char_byte_len(p + len1 + len2);
                    if (len3 >= 2 && len1 + len2 + len3 < sizeof(out[0].tok)) {
                        char tg[24];
                        memcpy(tg, p, len1 + len2 + len3);
                        tg[len1 + len2 + len3] = '\0';
                        push_unique_token_capped(out, count, cap, tg);
                    }
                }
            }
            p += len1;
            continue;
        }
        p++;
    }
}

void
ai_memory_tokenize(const char* text, mem_query_token_t* out, size_t* count)
{
    tokenize_with_cap(text, out, count, 40);
}

void
ai_memory_normalize_page_hint(const char* page_hint, char* out, size_t out_sz)
{
    if (!out || out_sz == 0) {
        return;
    }
    out[0] = '\0';
    if (!page_hint || !page_hint[0]) {
        return;
    }
    if (strcmp(page_hint, "im_chat") == 0 || strcmp(page_hint, "workflow_report") == 0) {
        return;
    }
    if (contains_ci_local(page_hint, "expense") || contains_ci_local(page_hint, "daily")) {
        snprintf(out, out_sz, "日常收支 餐饮 消费 账户偏好");
    } else if (contains_ci_local(page_hint, "transaction") || contains_ci_local(page_hint, "tx")) {
        snprintf(out, out_sz, "交易记录 投资 买卖 持仓");
    } else if (contains_ci_local(page_hint, "holding") || contains_ci_local(page_hint, "asset") ||
               contains_ci_local(page_hint, "portfolio")) {
        snprintf(out, out_sz, "资产持仓 投资组合 仓位 风控");
    } else if (contains_ci_local(page_hint, "budget")) {
        snprintf(out, out_sz, "月度预算 上限 预警 消费");
    } else if (contains_ci_local(page_hint, "dca") || contains_ci_local(page_hint, "plan")) {
        snprintf(out, out_sz, "定投计划 储蓄 目标");
    } else if (page_hint[0] != '/') {
        snprintf(out, out_sz, "%s", page_hint);
    }
}

typedef struct {
    const char* triggers[6];
    const char* expanded;
} domain_synonym_group_t;

static const domain_synonym_group_t kDomainSynonyms[] = {
    {{"etf", "纳指", "标普", "美股", "港股", "a股"},       "投资 股票 基金 仓位 定投 权益 风控"},
    {{"股票", "基金", "加仓", "减仓", "仓位", "黄金"},     "投资 持仓 风险 风控 止损 再平衡"   },
    {{"定投", "dca", "储蓄", "应急", "备用金", "存款"},    "储蓄 目标 计划 现金 流动性 活期"   },
    {{"午饭", "咖啡", "外卖", "餐饮", "记一笔", "消费"},   "餐饮 支出 日常 账户 偏好"          },
    {{"信用卡", "花呗", "白条", "账单", "还款日", "免息"}, "信用卡 账单 还款 负债 消费"        },
    {{"房贷", "月供", "贷款", "按揭", "lpr", "利率"},      "房贷 利率 负债 还款 提前还款"      },
    {{"个税", "社保", "公积金", "报税", "抵扣", "税务"},   "税务 公积金 社保 工资 收入"        },
    {{"退休", "fire", "财务自由", "养老", "现金流", NULL}, "退休 目标 被动收入 现金流 配置"    },
    {{"保险", "保单", "重疾", "医疗险", "意外险", NULL},   "保险 保障 保费 家庭 风控"          },
    {{"外汇", "美元", "汇率", "换汇", "港币", "日元"},     "汇率 外汇 币种 多币种"             },
};

void
ai_memory_append_domain_tokens(const char*        query,
                               const char*        page_hint,
                               mem_query_token_t* out,
                               size_t*            cnt)
{
    char norm_hint[128];
    ai_memory_normalize_page_hint(page_hint, norm_hint, sizeof(norm_hint));
    if (norm_hint[0]) {
        tokenize_with_cap(norm_hint, out, cnt, MEM_MAX_QUERY_TOKENS);
    }
    if (!query || !query[0]) {
        return;
    }
    for (size_t g = 0; g < sizeof(kDomainSynonyms) / sizeof(kDomainSynonyms[0]); g++) {
        bool matched = false;
        for (size_t k = 0; k < 6 && kDomainSynonyms[g].triggers[k]; k++) {
            if (contains_ci_local(query, kDomainSynonyms[g].triggers[k])) {
                matched = true;
                break;
            }
        }
        if (matched) {
            tokenize_with_cap(kDomainSynonyms[g].expanded, out, cnt, MEM_MAX_QUERY_TOKENS);
        }
    }
}

bool
ai_memory_should_skip_vector(const char* query, size_t active_count, size_t limit)
{
    if (active_count < limit || !query || !query[0]) {
        return true;
    }
    while (*query && isspace((unsigned char)*query)) {
        query++;
    }
    size_t len = strlen(query);
    while (len > 0 && isspace((unsigned char)query[len - 1])) {
        len--;
    }
    if (len < 2) {
        return true;
    }
    static const char* const kGreetings[] = {
        "你好",
        "您好",
        "谢谢",
        "感谢",
        "好的",
        "收到",
        "明白",
        "嗯",
        "嗯嗯",
        "好的呢",
        "ok",
        "hi",
        "hello",
        "thanks",
        "thx",
        "bye",
    };
    for (size_t i = 0; i < sizeof(kGreetings) / sizeof(kGreetings[0]); i++) {
        if (strlen(kGreetings[i]) == len && strncasecmp(query, kGreetings[i], len) == 0) {
            return true;
        }
    }
    bool has_semantic_char = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)query[i];
        if (isalnum(c) || c >= 0x80) {
            has_semantic_char = true;
            break;
        }
    }
    return !has_semantic_char;
}

double
ai_memory_lexical_overlap(const char* text_a, const char* text_b)
{
    if (!text_a || !text_a[0] || !text_b || !text_b[0]) {
        return 0.0;
    }
    mem_query_token_t toks_a[MEM_MAX_QUERY_TOKENS];
    mem_query_token_t toks_b[MEM_MAX_QUERY_TOKENS];
    size_t            cnt_a = 0;
    size_t            cnt_b = 0;
    tokenize_with_cap(text_a, toks_a, &cnt_a, MEM_MAX_QUERY_TOKENS);
    tokenize_with_cap(text_b, toks_b, &cnt_b, MEM_MAX_QUERY_TOKENS);
    if (cnt_a == 0 || cnt_b == 0) {
        return 0.0;
    }
    size_t inter = 0;
    for (size_t i = 0; i < cnt_a; i++) {
        for (size_t j = 0; j < cnt_b; j++) {
            if (strcmp(toks_a[i].tok, toks_b[j].tok) == 0) {
                inter++;
                break;
            }
        }
    }
    return (2.0 * (double)inter) / (double)(cnt_a + cnt_b);
}

static bool
parse_activity_ts(const char* ts, time_t* out_t)
{
    if (!ts || strlen(ts) < 10) {
        return false;
    }
    int y = 0, m = 0, d = 0, H = 0, M = 0, S = 0;
    int parsed = sscanf(ts, "%d-%d-%d %d:%d:%d", &y, &m, &d, &H, &M, &S);
    if (parsed < 3 || y < 1970 || m < 1 || m > 12 || d < 1 || d > 31) {
        return false;
    }
    struct tm tmv = {0};
    tmv.tm_year = y - 1900;
    tmv.tm_mon = m - 1;
    tmv.tm_mday = d;
    if (parsed == 6) {
        tmv.tm_hour = H;
        tmv.tm_min = M;
        tmv.tm_sec = S;
    }
    time_t t = timegm(&tmv);
    if (t == (time_t)-1) {
        return false;
    }
    *out_t = t;
    return true;
}

int
ai_memory_days_since(const char* ts)
{
    time_t t = 0;
    if (!parse_activity_ts(ts, &t)) {
        return 0;
    }
    double diff = difftime(time(NULL), t);
    return diff > 0 ? (int)(diff / 86400.0) : 0;
}

int
ai_memory_days_since_activity(const char* last_hit_at,
                              const char* updated_at,
                              const char* created_at)
{
    const char* cands[3] = {last_hit_at, updated_at, created_at};
    bool        found = false;
    time_t      max_t = 0;
    for (int i = 0; i < 3; i++) {
        time_t t = 0;
        if (parse_activity_ts(cands[i], &t)) {
            if (!found || t > max_t) {
                max_t = t;
                found = true;
            }
        }
    }
    if (!found) {
        return 0;
    }
    double diff = difftime(time(NULL), max_t);
    return diff > 0.0 ? (int)floor(diff / 86400.0) : 0;
}

double
ai_memory_effective_age_days(int raw_days, int64_t hit_count)
{
    if (raw_days <= 0) {
        return 0.0;
    }
    double hits = hit_count > 0 ? (double)hit_count : 0.0;
    return (double)raw_days / (1.0 + 0.35 * log1p(hits));
}

int
ai_memory_decay_prior(const char* kind, int raw_days, int64_t hit_count)
{
    double eff_age = ai_memory_effective_age_days(raw_days, hit_count);
    double half_life = 180.0;
    double span = 4.0;
    double floor_val = -4.0;
    if (kind && strcmp(kind, "fact") == 0) {
        half_life = 30.0;
        span = 22.0;
        floor_val = -14.0;
    } else if (kind && strcmp(kind, "preference") == 0) {
        half_life = 60.0;
        span = 10.0;
        floor_val = -10.0;
    }
    double d = pow(0.5, eff_age / half_life);
    return (int)llround(span * d + floor_val);
}

int64_t
ai_memory_parse_expires_ts(const char* expires_at)
{
    if (!expires_at || strlen(expires_at) < 10) {
        return 0;
    }
    int y = 0, m = 0, d = 0;
    if (sscanf(expires_at, "%d-%d-%d", &y, &m, &d) != 3) {
        return 0;
    }
    struct tm tmv = {0};
    tmv.tm_year = y - 1900;
    tmv.tm_mon = m - 1;
    tmv.tm_mday = d;
    tmv.tm_hour = 23;
    tmv.tm_min = 59;
    tmv.tm_sec = 59;
    tmv.tm_isdst = -1;
    time_t t = mktime(&tmv);
    return (t > 0) ? (int64_t)t : 0;
}

void
ai_memory_compute_idf(const csilk_json_t*      list,
                      const mem_query_token_t* qtoks,
                      size_t                   qtok_cnt,
                      double*                  out_idf)
{
    if (!out_idf || qtok_cnt == 0) {
        return;
    }
    size_t n = (list && csilk_json_is_array(list)) ? csilk_json_array_size(list) : 0;
    for (size_t t = 0; t < qtok_cnt; t++) {
        out_idf[t] = 1.0;
    }
    if (n == 0) {
        return;
    }
    size_t df[MEM_MAX_QUERY_TOKENS] = {0};
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(list, i);
        if (!item) {
            continue;
        }
        const char* title = csilk_json_get_string(item, "title");
        const char* key = csilk_json_get_string(item, "memory_key");
        const char* content = csilk_json_get_string(item, "content");
        if (!content) {
            content = csilk_json_get_string(item, "summary_text");
        }
        for (size_t t = 0; t < qtok_cnt && t < MEM_MAX_QUERY_TOKENS; t++) {
            if (contains_ci_local(title, qtoks[t].tok) || contains_ci_local(key, qtoks[t].tok) ||
                contains_ci_local(content, qtoks[t].tok)) {
                df[t]++;
            }
        }
    }
    for (size_t t = 0; t < qtok_cnt && t < MEM_MAX_QUERY_TOKENS; t++) {
        double raw = log(((double)n - (double)df[t] + 0.5) / ((double)df[t] + 0.5) + 1.0);
        out_idf[t] = raw > 0.4 ? raw : 0.4;
    }
}

int
ai_memory_score_lexical(const char*              safe_title,
                        const char*              safe_key,
                        const char*              safe_content,
                        const mem_query_token_t* qtoks,
                        const double*            idf,
                        size_t                   qtok_cnt,
                        bool*                    out_lex_hit)
{
    if (out_lex_hit) {
        *out_lex_hit = false;
    }
    if (!qtoks || qtok_cnt == 0) {
        return 0;
    }
    double title_sum = 0.0;
    double content_sum = 0.0;
    for (size_t t = 0; t < qtok_cnt; t++) {
        double w = idf ? idf[t] : 1.0;
        if (contains_ci_local(safe_title, qtoks[t].tok) ||
            contains_ci_local(safe_key, qtoks[t].tok)) {
            if (title_sum < 90.0) {
                title_sum += 20.0 * w;
            }
        }
        if (contains_ci_local(safe_content, qtoks[t].tok)) {
            if (content_sum < 75.0) {
                content_sum += 12.0 * w;
            }
        }
    }
    if (title_sum > 0.0 || content_sum > 0.0) {
        if (out_lex_hit) {
            *out_lex_hit = true;
        }
    }
    size_t clen = safe_content ? strlen(safe_content) : 0;
    double len_norm = 1.0;
    if (clen > 180) {
        len_norm = 1.0 / (1.0 + 0.15 * ((double)(clen - 180) / 180.0));
    }
    return (int)((title_sum + content_sum) * len_norm);
}
