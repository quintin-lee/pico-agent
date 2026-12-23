/**
 * @file tool_router.c
 * @brief 基于意图分类的动态 AI Tool 路由与子集筛选实现
 *
 * 意图关键词表支持数据驱动扩展（编译期默认规则仅作兜底）：
 *  - 服务进程首次路由时惰性加载 JSON 规则文件：路径取
 *    MINEFOLIO_AI_TOOL_ROUTING_KEYWORDS / AI_TOOL_ROUTING_KEYWORDS 环境变量，
 *    缺省 config/ai_tool_routing.json（文件缺失或无效时保持内置默认，不影响运行）；
 *  - 宿主程序/测试可 ai_tool_router_apply_rules_json() 直接注入规则，
 *    新增领域（加密货币/外汇/税务等）无需重新编译；
 *  - 示例与 schema 见 backend/config/ai_tool_routing.sample.json。
 *
 * 规则 JSON schema:
 *   {
 *     "replace_defaults": false,
 *     "rules": [
 *       { "group": "asset_tx", "keywords": ["加密", "btc"] },
 *       { "group": ["calc", "asset_tx"], "keywords": ["税务", "tax"] },
 *       { "group": 32, "keywords": [...] },
 *       { "group": "all", "keywords": ["年度体检"] }
 *     ]
 *   }
 *   group 取值：分组名（core/expense/asset_tx/transfer/budget/dca/cashflow/
 *   goal/calc/web_news/meta_write，"all" 表示全量 AI_TOOL_GROUP_ALL）、
 *   数字位掩码（tool_router.h 的 AI_TOOL_GROUP_* 常量值）或上述混合数组。
 */

#include "services/ai/tools/tool_router.h"

#include "infrastructure/config/secret.h"
#include "csilk/csilk.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ==================================================================== */
/* 工具名 → 分组位掩码映射表（编译期常量；未映射工具 fail-open 保留）      */
/* ==================================================================== */

typedef struct {
    const char* name;
    uint32_t    groups;
} tool_group_entry_t;

static const tool_group_entry_t s_tool_groups[] = {
    /* CORE */
    {"get_summary", AI_TOOL_GROUP_CORE},
    {"get_assets", AI_TOOL_GROUP_CORE},
    {"get_categories", AI_TOOL_GROUP_CORE},
    {"get_accounts", AI_TOOL_GROUP_CORE},
    {"get_current_time", AI_TOOL_GROUP_CORE},
    {"calculate_date_range", AI_TOOL_GROUP_CORE},
    {"list_user_memories", AI_TOOL_GROUP_CORE},
    {"save_user_memory", AI_TOOL_GROUP_CORE},
    {"delete_user_memory", AI_TOOL_GROUP_CORE},
    {"search_past_sessions", AI_TOOL_GROUP_CORE},
    {"list_skills", AI_TOOL_GROUP_CORE},
    {"use_skill", AI_TOOL_GROUP_CORE},

    /* EXPENSE */
    {"get_daily_expenses", AI_TOOL_GROUP_EXPENSE | AI_TOOL_GROUP_BUDGET},
    {"get_expense_by_category", AI_TOOL_GROUP_EXPENSE | AI_TOOL_GROUP_BUDGET},
    {"get_expense_by_tag", AI_TOOL_GROUP_EXPENSE},
    {"get_expense_trend", AI_TOOL_GROUP_EXPENSE | AI_TOOL_GROUP_ASSET_TX},
    {"get_tags", AI_TOOL_GROUP_EXPENSE | AI_TOOL_GROUP_META_WRITE},
    {"propose_daily_expense", AI_TOOL_GROUP_EXPENSE},
    {"propose_update_daily_expense", AI_TOOL_GROUP_EXPENSE},
    {"propose_delete_daily_expense", AI_TOOL_GROUP_EXPENSE},
    {"propose_batch_actions",
     AI_TOOL_GROUP_EXPENSE | AI_TOOL_GROUP_ASSET_TX | AI_TOOL_GROUP_TRANSFER},

    /* ASSET_TX */
    {"get_asset_detail", AI_TOOL_GROUP_ASSET_TX | AI_TOOL_GROUP_DCA},
    {"get_asset_breakdown", AI_TOOL_GROUP_ASSET_TX},
    {"get_transactions", AI_TOOL_GROUP_ASSET_TX},
    {"get_ledgers", AI_TOOL_GROUP_ASSET_TX | AI_TOOL_GROUP_META_WRITE},
    {"get_ledger_detail", AI_TOOL_GROUP_ASSET_TX | AI_TOOL_GROUP_META_WRITE},
    {"propose_create_asset", AI_TOOL_GROUP_ASSET_TX},
    {"propose_update_asset", AI_TOOL_GROUP_ASSET_TX},
    {"propose_delete_asset", AI_TOOL_GROUP_ASSET_TX},
    {"propose_transaction", AI_TOOL_GROUP_ASSET_TX},
    {"propose_update_transaction", AI_TOOL_GROUP_ASSET_TX},
    {"propose_delete_transaction", AI_TOOL_GROUP_ASSET_TX},

    /* TRANSFER */
    {"propose_transfer", AI_TOOL_GROUP_TRANSFER},

    /* BUDGET */
    {"get_budget_status", AI_TOOL_GROUP_BUDGET},
    {"propose_set_budget", AI_TOOL_GROUP_BUDGET},
    {"propose_delete_budget", AI_TOOL_GROUP_BUDGET},

    /* DCA */
    {"get_dca_plans", AI_TOOL_GROUP_DCA},
    {"propose_create_dca_plan", AI_TOOL_GROUP_DCA},
    {"propose_update_dca_plan", AI_TOOL_GROUP_DCA},
    {"propose_toggle_dca_plan", AI_TOOL_GROUP_DCA},
    {"propose_delete_dca_plan", AI_TOOL_GROUP_DCA},

    /* CASHFLOW */
    {"get_cashflow_schedules", AI_TOOL_GROUP_CASHFLOW},
    {"get_exchange_rate", AI_TOOL_GROUP_CASHFLOW | AI_TOOL_GROUP_CALC | AI_TOOL_GROUP_ASSET_TX},

    /* GOAL */
    {"get_savings_goals", AI_TOOL_GROUP_GOAL},
    {"propose_savings_goal", AI_TOOL_GROUP_GOAL},
    {"propose_delete_savings_goal", AI_TOOL_GROUP_GOAL},

    /* CALC */
    {"analyze_financial_health", AI_TOOL_GROUP_CALC},
    {"calculate_compound_interest", AI_TOOL_GROUP_CALC},
    {"calculate_loan_repayment", AI_TOOL_GROUP_CALC},

    /* WEB_NEWS */
    {"get_market_pulse", AI_TOOL_GROUP_WEB_NEWS},
    {"web_search", AI_TOOL_GROUP_WEB_NEWS},
    {"fetch_webpage", AI_TOOL_GROUP_WEB_NEWS},

    /* META_WRITE */
    {"propose_create_category", AI_TOOL_GROUP_META_WRITE},
    {"propose_create_tag", AI_TOOL_GROUP_META_WRITE},
};

/* ==================================================================== */
/* 内置意图规则（编译期兜底默认值，始终可用）                              */
/* ==================================================================== */

typedef struct {
    const char** keywords; /* 关键词字符串数组（默认规则指向静态区，数据驱动规则指向堆） */
    size_t       keyword_count;
    uint32_t     mask; /* 目标分组位掩码（允许 AI_TOOL_GROUP_ALL） */
} rr_rule_t;

typedef struct {
    rr_rule_t* rules; /* 堆分配，仅 replace_defaults 模式可为 0 条 */
    size_t     rule_count;
    bool       replace_defaults;
} rr_set_t;

/** 数据驱动规则容量上限（防止超大配置拖垮路由热路径） */
#define RR_MAX_RULES        256
#define RR_MAX_KEYWORDS     512 /* 单条规则关键词上限 */
#define RR_MAX_KW_LEN       64  /* 单个关键词字节长度上限 */
#define RR_MAX_FILE_BYTES   (1u << 20)

static const char* const s_kw_broad[] = {
    "综合",         "全面",       "体检",         "复盘",       "总结",
    "整体",         "所有",       "全部",         "诊断",       "overview",
    "full review",  "health check", "diagnos",    "summarize all",
};

static const char* const s_kw_expense[] = {
    "记账",   "记一笔",  "支出",         "消费",         "花了",     "花掉",     "买菜",
    "午饭",   "晚饭",    "早餐",         "咖啡",         "餐饮",     "日常",     "报销",
    "小票",   "账单",    "标签",         "批量",         "收入",     "工资",     "expense",
    "spend",  "receipt", "daily-expenses", "daily_expense",
};

static const char* const s_kw_asset_tx[] = {
    "资产",      "持仓",   "股票",   "基金",       "债券",       "黄金",       "加密",
    "比特币",    "买入",   "卖出",   "加仓",       "减仓",       "净值",       "市值",
    "盈亏",      "收益",   "交易",   "负债",       "信用卡",     "账户",       "估值",
    "holding",   "asset",  "stock",  "fund",       "portfolio",  "transaction", "/holdings",
    "/assets",   "/transactions",
};

static const char* const s_kw_transfer[] = {
    "转账", "转入", "转出", "调拨", "还款", "提现", "充值", "划转", "transfer", "repay",
};

static const char* const s_kw_budget[] = {
    "预算", "超支", "限额", "budget",
};

static const char* const s_kw_dca[] = {
    "定投", "止盈", "定期投", "dca", "/plans",
};

static const char* const s_kw_cashflow[] = {
    "现金流", "股息", "分红", "利息", "房租", "到期", "排期", "cashflow", "dividend", "/plans",
};

static const char* const s_kw_goal[] = {
    "目标", "储蓄", "存钱", "攒钱", "心愿", "goal", "saving", "/plans",
};

static const char* const s_kw_calc[] = {
    "复利",      "月供",   "等额本息", "贷款",     "房贷",     "车贷",
    "健康分",    "备用金", "汇率",     "换算",     "美元",     "港币",
    "日元",      "欧元",   "外汇",     "compound", "loan",     "mortgage",
    "exchange rate", "forex", "/market",
};

static const char* const s_kw_web_news[] = {
    "搜索",   "联网", "新闻", "脉搏", "资讯", "最新", "股价",  "金价",    "宏观",
    "网页",   "http://", "https://", "search", "news", "pulse", "/news", "/market",
};

static const char* const s_kw_meta_write[] = {
    "新建分类", "添加分类", "创建分类", "新建标签", "添加标签",
    "创建标签", "账本",     "category", "ledger",   "/categories",
};

static const rr_rule_t s_default_rules[] = {
    { (const char**)s_kw_expense, sizeof(s_kw_expense) / sizeof(s_kw_expense[0]),
      AI_TOOL_GROUP_EXPENSE },
    { (const char**)s_kw_asset_tx, sizeof(s_kw_asset_tx) / sizeof(s_kw_asset_tx[0]),
      AI_TOOL_GROUP_ASSET_TX },
    { (const char**)s_kw_transfer, sizeof(s_kw_transfer) / sizeof(s_kw_transfer[0]),
      AI_TOOL_GROUP_TRANSFER },
    { (const char**)s_kw_budget, sizeof(s_kw_budget) / sizeof(s_kw_budget[0]),
      AI_TOOL_GROUP_BUDGET },
    { (const char**)s_kw_dca, sizeof(s_kw_dca) / sizeof(s_kw_dca[0]), AI_TOOL_GROUP_DCA },
    { (const char**)s_kw_cashflow, sizeof(s_kw_cashflow) / sizeof(s_kw_cashflow[0]),
      AI_TOOL_GROUP_CASHFLOW },
    { (const char**)s_kw_goal, sizeof(s_kw_goal) / sizeof(s_kw_goal[0]), AI_TOOL_GROUP_GOAL },
    { (const char**)s_kw_calc, sizeof(s_kw_calc) / sizeof(s_kw_calc[0]), AI_TOOL_GROUP_CALC },
    { (const char**)s_kw_web_news, sizeof(s_kw_web_news) / sizeof(s_kw_web_news[0]),
      AI_TOOL_GROUP_WEB_NEWS },
    { (const char**)s_kw_meta_write, sizeof(s_kw_meta_write) / sizeof(s_kw_meta_write[0]),
      AI_TOOL_GROUP_META_WRITE },
};

/* 数据驱动规则状态：发布后的 rr_set_t 内容不可变，替换/清除只在锁内完成 */
static pthread_mutex_t s_rules_lock    = PTHREAD_MUTEX_INITIALIZER;
static rr_set_t*       s_loaded_set    = NULL;
static bool            s_rules_settled = false; /* 文件加载尝试已完成（成功/失败），不重试 */

static bool      rr_parse_group_value(const csilk_json_t* value, uint32_t* out_mask);
static void      rr_rules_ensure_file_loaded(void);

/* ==================================================================== */
/* 数据驱动规则：JSON 解析 / 安装 / 惰性文件加载                          */
/* ==================================================================== */

static void
rr_set_free(rr_set_t* set)
{
    if (set == NULL) {
        return;
    }
    for (size_t i = 0; i < set->rule_count; i++) {
        const char** kws = set->rules[i].keywords;
        for (size_t j = 0; j < set->rules[i].keyword_count; j++) {
            free((void*)kws[j]);
        }
        free(kws);
    }
    free(set->rules);
    free(set);
}

/**
 * @brief 解析规则 JSON 为堆分配的 rr_set_t（解析失败或全空合并规则返回 NULL）
 */
static rr_set_t*
rr_set_from_json(const char* json)
{
    if (json == NULL || json[0] == '\0') {
        return NULL;
    }
    csilk_json_t* root = csilk_json_parse(json);
    if (root == NULL || !csilk_json_is_object(root)) {
        csilk_json_free(root);
        return NULL;
    }

    bool replace_defaults = false;
    const csilk_json_t* rep = csilk_json_get(root, "replace_defaults");
    if (rep != NULL && csilk_json_is_bool(rep)) {
        replace_defaults = csilk_json_bool_value(rep);
    }

    const csilk_json_t* rules_arr = csilk_json_get(root, "rules");
    if (rules_arr == NULL || !csilk_json_is_array(rules_arr)) {
        csilk_json_free(root);
        return NULL;
    }
    int total = csilk_json_array_size(rules_arr);
    if (total < 0 || total > RR_MAX_RULES) {
        csilk_json_free(root);
        return NULL;
    }

    rr_set_t* set = (rr_set_t*)calloc(1, sizeof(rr_set_t));
    if (set == NULL) {
        csilk_json_free(root);
        return NULL;
    }
    set->replace_defaults = replace_defaults;
    set->rules = (rr_rule_t*)calloc(total > 0 ? (size_t)total : 1, sizeof(rr_rule_t));
    if (set->rules == NULL) {
        csilk_json_free(root);
        free(set);
        return NULL;
    }

    for (int i = 0; i < total; i++) {
        const csilk_json_t* rule = csilk_json_array_get(rules_arr, (size_t)i);
        if (rule == NULL || !csilk_json_is_object(rule)) {
            continue;
        }
        uint32_t mask = 0;
        if (!rr_parse_group_value(csilk_json_get(rule, "group"), &mask)) {
            continue;
        }
        const csilk_json_t* kw_arr = csilk_json_get(rule, "keywords");
        if (kw_arr == NULL || !csilk_json_is_array(kw_arr)) {
            continue;
        }
        int kw_total = csilk_json_array_size(kw_arr);
        if (kw_total <= 0 || kw_total > RR_MAX_KEYWORDS) {
            continue;
        }
        const char** kws = (const char**)calloc((size_t)kw_total, sizeof(const char*));
        if (kws == NULL) {
            goto oom;
        }
        size_t kw_kept = 0;
        for (int j = 0; j < kw_total; j++) {
            const csilk_json_t* item = csilk_json_array_get(kw_arr, (size_t)j);
            const char*         s = item ? csilk_json_string_value(item) : NULL;
            if (s == NULL || s[0] == '\0' || strlen(s) > RR_MAX_KW_LEN) {
                continue;
            }
            char* dup = strdup(s);
            if (dup == NULL) {
                for (size_t k = 0; k < kw_kept; k++) {
                    free((void*)kws[k]);
                }
                free(kws);
                goto oom;
            }
            kws[kw_kept++] = (const char*)dup;
        }
        if (kw_kept == 0) {
            free(kws);
            continue;
        }
        set->rules[set->rule_count].keywords      = kws;
        set->rules[set->rule_count].keyword_count = kw_kept;
        set->rules[set->rule_count].mask          = mask;
        set->rule_count++;
    }

    if (set->rule_count == 0 && !replace_defaults) {
        /* 空合并规则等价于内置默认，不激活 */
        rr_set_free(set);
        csilk_json_free(root);
        return NULL;
    }
    csilk_json_free(root);
    return set;

oom:
    csilk_json_free(root);
    rr_set_free(set);
    return NULL;
}

/**
 * @brief 发布新规则集（释放被替换的旧集；调用方无需持锁）
 */
static void
rr_install_set(rr_set_t* new_set)
{
    rr_set_t* old = NULL;
    pthread_mutex_lock(&s_rules_lock);
    old          = s_loaded_set;
    s_loaded_set = new_set;
    s_rules_settled = true;
    pthread_mutex_unlock(&s_rules_lock);
    rr_set_free(old);
}

int
ai_tool_router_apply_rules_json(const char* json)
{
    rr_set_t* set = rr_set_from_json(json);
    if (set == NULL) {
        return -1;
    }
    rr_install_set(set);
    return 0;
}

int
ai_tool_router_load_rules_file(const char* path)
{
    char path_buf[4096];
    if (path == NULL || path[0] == '\0') {
        path = config_env_get("AI_TOOL_ROUTING_KEYWORDS", path_buf, sizeof(path_buf),
                              "config/ai_tool_routing.json");
    }
    if (path == NULL || path[0] == '\0') {
        return -1;
    }

    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return -1; /* 文件缺失：默认安装不携带规则文件，静默保持内置默认 */
    }
    char* buf = (char*)malloc(RR_MAX_FILE_BYTES + 1);
    if (buf == NULL) {
        fclose(f);
        return -1;
    }
    size_t n = fread(buf, 1, RR_MAX_FILE_BYTES, f);
    bool   truncated = (n == RR_MAX_FILE_BYTES) && !feof(f);
    int    err = ferror(f) ? 1 : 0;
    fclose(f);
    buf[n] = '\0';
    if (err || truncated || n == 0) {
        free(buf);
        return -1;
    }

    rr_set_t* set = rr_set_from_json(buf);
    free(buf);
    if (set == NULL) {
        fprintf(stderr, "[tool_router] 规则文件解析失败，沿用内置默认规则: %s\n", path);
        return -1;
    }
    rr_install_set(set);
    return 0;
}

void
ai_tool_router_reset_rules(void)
{
    rr_set_t* old = NULL;
    pthread_mutex_lock(&s_rules_lock);
    old            = s_loaded_set;
    s_loaded_set   = NULL;
    s_rules_settled = false;
    pthread_mutex_unlock(&s_rules_lock);
    rr_set_free(old);
}

/**
 * @brief 首次路由时惰性加载外部规则文件（文件缺失/无效则保持内置默认）
 */
static void
rr_rules_ensure_file_loaded(void)
{
    if (ai_tool_router_load_rules_file(NULL) == 0) {
        return;
    }
    pthread_mutex_lock(&s_rules_lock);
    if (s_loaded_set == NULL) {
        s_rules_settled = true; /* 避免每次路由都尝试磁盘 IO */
    }
    pthread_mutex_unlock(&s_rules_lock);
}

/* ==================================================================== */
/* 关键词匹配与分组解析                                                    */
/* ==================================================================== */

static uint32_t
rr_group_name_mask(const char* name)
{
    static const struct {
        const char* name;
        uint32_t    mask;
    } s_names[] = {
        { "core", AI_TOOL_GROUP_CORE },
        { "expense", AI_TOOL_GROUP_EXPENSE },
        { "asset_tx", AI_TOOL_GROUP_ASSET_TX },
        { "transfer", AI_TOOL_GROUP_TRANSFER },
        { "budget", AI_TOOL_GROUP_BUDGET },
        { "dca", AI_TOOL_GROUP_DCA },
        { "cashflow", AI_TOOL_GROUP_CASHFLOW },
        { "goal", AI_TOOL_GROUP_GOAL },
        { "calc", AI_TOOL_GROUP_CALC },
        { "web_news", AI_TOOL_GROUP_WEB_NEWS },
        { "meta_write", AI_TOOL_GROUP_META_WRITE },
        { "all", AI_TOOL_GROUP_ALL },
    };
    if (name == NULL) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(s_names) / sizeof(s_names[0]); i++) {
        if (strcasecmp(name, s_names[i].name) == 0) {
            return s_names[i].mask;
        }
    }
    return 0;
}

static bool
rr_parse_group_value(const csilk_json_t* value, uint32_t* out_mask)
{
    if (value == NULL || out_mask == NULL) {
        return false;
    }
    if (csilk_json_is_string(value)) {
        uint32_t m = rr_group_name_mask(csilk_json_string_value(value));
        if (m == 0) {
            return false;
        }
        *out_mask = m;
        return true;
    }
    if (csilk_json_is_number(value)) {
        double d = csilk_json_number_value(value);
        if (d < 1.0 || d > (double)0xFFFFFFFFu) {
            return false;
        }
        *out_mask = (uint32_t)d;
        return true;
    }
    if (csilk_json_is_array(value)) {
        int n = csilk_json_array_size(value);
        if (n <= 0) {
            return false;
        }
        uint32_t m = 0;
        for (int i = 0; i < n; i++) {
            uint32_t mi = 0;
            if (!rr_parse_group_value(csilk_json_array_get(value, (size_t)i), &mi)) {
                return false;
            }
            m |= mi;
        }
        if (m == 0) {
            return false;
        }
        *out_mask = m;
        return true;
    }
    return false;
}

static bool
contains_ci(const char* haystack, const char* needle)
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
matches_any_keyword(const char* text, const char* const* keywords, size_t count)
{
    if (!text || !text[0]) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (contains_ci(text, keywords[i])) {
            return true;
        }
    }
    return false;
}

static uint32_t
lookup_tool_groups(const char* name)
{
    if (!name || !name[0]) {
        return AI_TOOL_GROUP_ALL; /* fail-open */
    }
    if (strncmp(name, "mcp:", 4) == 0 || strncmp(name, "mcp__", 5) == 0 ||
        strncmp(name, "mcp_local__", 11) == 0 || strncmp(name, "mcp_local:", 10) == 0) {
        return AI_TOOL_GROUP_CORE; /* 始终保留外部/本地 MCP 工具 */
    }
    size_t n = sizeof(s_tool_groups) / sizeof(s_tool_groups[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(s_tool_groups[i].name, name) == 0) {
            return s_tool_groups[i].groups;
        }
    }
    return AI_TOOL_GROUP_ALL; /* 未映射新工具 fail-open */
}

/* ==================================================================== */
/* 对外 API                                                              */
/* ==================================================================== */

bool
ai_tool_router_is_enabled(void)
{
    const char* env = getenv("MINEFOLIO_AI_TOOL_ROUTING");
    if (!env || !env[0]) {
        return true;
    }
    if (strcmp(env, "0") == 0 || strcasecmp(env, "false") == 0 || strcasecmp(env, "off") == 0) {
        return false;
    }
    return true;
}

uint32_t
ai_tool_router_classify_intent(const char* user_prompt, const char* runtime_context)
{
    if (!user_prompt || !user_prompt[0]) {
        return AI_TOOL_GROUP_ALL;
    }

    rr_set_t* loaded   = NULL;
    bool     replace  = false;

    pthread_mutex_lock(&s_rules_lock);
    if (s_loaded_set == NULL && !s_rules_settled) {
        /* 文件加载涉及磁盘 IO 与 JSON 解析，不在锁内执行 */
        pthread_mutex_unlock(&s_rules_lock);
        rr_rules_ensure_file_loaded();
        pthread_mutex_lock(&s_rules_lock);
    }
    loaded = s_loaded_set;
    if (loaded != NULL) {
        replace = loaded->replace_defaults;
    }

    uint32_t matched_bits = 0;

    if (!replace) {
        /* 内置 broad 规则：与历史行为严格一致 —— 仅匹配 user_prompt，命中即全量 */
        if (matches_any_keyword(user_prompt,
                                (const char* const*)s_kw_broad,
                                sizeof(s_kw_broad) / sizeof(s_kw_broad[0]))) {
            pthread_mutex_unlock(&s_rules_lock);
            return AI_TOOL_GROUP_ALL;
        }
        size_t def_n = sizeof(s_default_rules) / sizeof(s_default_rules[0]);
        for (size_t i = 0; i < def_n; i++) {
            const rr_rule_t* r = &s_default_rules[i];
            if (matches_any_keyword(user_prompt, r->keywords, r->keyword_count) ||
                matches_any_keyword(runtime_context, r->keywords, r->keyword_count)) {
                matched_bits |= r->mask;
            }
        }
    }

    if (loaded != NULL) {
        for (size_t i = 0; i < loaded->rule_count; i++) {
            const rr_rule_t* r = &loaded->rules[i];
            if (matches_any_keyword(user_prompt, r->keywords, r->keyword_count) ||
                matches_any_keyword(runtime_context, r->keywords, r->keyword_count)) {
                matched_bits |= r->mask;
            }
        }
    }

    pthread_mutex_unlock(&s_rules_lock);

    if (matched_bits == 0) {
        return AI_TOOL_GROUP_ALL;
    }
    return AI_TOOL_GROUP_CORE | matched_bits;
}

csilk_ai_tool_t*
ai_tool_router_select(const csilk_ai_tool_t* all_tools,
                      size_t                 all_count,
                      const char*            user_prompt,
                      const char*            runtime_context,
                      size_t*                out_count)
{
    if (out_count) {
        *out_count = 0;
    }
    if (!all_tools || all_count == 0 || !ai_tool_router_is_enabled()) {
        return NULL;
    }

    uint32_t active_mask = ai_tool_router_classify_intent(user_prompt, runtime_context);
    if (active_mask == AI_TOOL_GROUP_ALL) {
        return NULL;
    }

    size_t kept = 0;
    for (size_t i = 0; i < all_count; i++) {
        uint32_t g = lookup_tool_groups(all_tools[i].function.name);
        if ((g & active_mask) != 0) {
            kept++;
        }
    }

    if (kept == 0 || kept == all_count) {
        return NULL;
    }

    csilk_ai_tool_t* subset = (csilk_ai_tool_t*)malloc(sizeof(csilk_ai_tool_t) * kept);
    if (!subset) {
        return NULL;
    }

    size_t idx = 0;
    for (size_t i = 0; i < all_count; i++) {
        uint32_t g = lookup_tool_groups(all_tools[i].function.name);
        if ((g & active_mask) != 0) {
            subset[idx++] = all_tools[i];
        }
    }

    if (out_count) {
        *out_count = idx;
    }
    return subset;
}
