#include "core/financial/currency.h"
#include <ctype.h>
#include <string.h>

/**
 * @file currency.c
 * @brief 货币元数据与货币代码解析实现
 *
 * 本文件负责货币代码（如 "CNY"/"USD"）的标准化处理与展示精度（小数位数）查询。
 * 货币本身不承载金额数值，仅描述「代码 + 展示精度」这一对元信息；真正的数值
 * 运算由 money_t / price_t / rate_t 等类型委托 decimal_t 完成。
 */

/* =========================================================================
 * 常用货币常量（只读静态定义）
 *
 * precision 表示该货币在展示/结算时保留的小数位数：
 * - 法币通常保留 2 位（分/美分）；
 * - 日元 JPY 没有辅币单位，精度为 0；
 * - 加密货币 BTC/ETH 精度为 8（对应聪 satoshi / wei 的常用展示粒度）。
 * CURRENCY_NONE 表示「未指定货币」，其 code 为空串，所有比较中会回退为 CNY。
 * ========================================================================= */
const currency_t CURRENCY_CNY = {.code = "CNY", .precision = 2};
const currency_t CURRENCY_USD = {.code = "USD", .precision = 2};
const currency_t CURRENCY_EUR = {.code = "EUR", .precision = 2};
const currency_t CURRENCY_HKD = {.code = "HKD", .precision = 2};
const currency_t CURRENCY_JPY = {.code = "JPY", .precision = 0};
const currency_t CURRENCY_GBP = {.code = "GBP", .precision = 2};
const currency_t CURRENCY_AUD = {.code = "AUD", .precision = 2};
const currency_t CURRENCY_CAD = {.code = "CAD", .precision = 2};
const currency_t CURRENCY_SGD = {.code = "SGD", .precision = 2};
const currency_t CURRENCY_BTC = {.code = "BTC", .precision = 8};
const currency_t CURRENCY_ETH = {.code = "ETH", .precision = 8};
const currency_t CURRENCY_USDT = {.code = "USDT", .precision = 2};
const currency_t CURRENCY_NONE = {.code = "", .precision = 2};

/**
 * @brief 从字符串构造货币对象，并自动推导其展示精度
 *
 * 处理流程：
 * 1. 空指针或空串 → 返回 CURRENCY_NONE；
 * 2. 逐字符转大写（只取前 CURRENCY_CODE_LEN - 1 个字符，保证尾部有 '\0'）；
 * 3. 按代码查表确定精度：
 *    - 零精度货币：JPY/KRW/VND/IDR；
 *    - 三位精度货币：BHD/KWD/OMR/JOD（第纳尔/第拉姆体系）；
 *    - 八位精度货币：BTC/ETH/SOL/BNB（主流加密货币）；
 *    - 其余默认 2 位。
 *
 * 注意：即使代码不是预定义常量，本函数仍会返回一个合法的 currency_t，
 * 其 code 为大写后的原字符串、precision 为默认 2。
 *
 * @param code 货币代码字符串（大小写不敏感）
 * @return 标准化后的货币对象
 */
currency_t
currency_from_str(const char* code)
{
    if (!code || !*code) {
        return CURRENCY_NONE;
    }

    currency_t cur;
    memset(&cur, 0, sizeof(cur));

    /* 逐字符转大写并截断到缓冲区容量内 */
    size_t len = 0;
    while (code[len] && len < CURRENCY_CODE_LEN - 1) {
        cur.code[len] = (char)toupper((unsigned char)code[len]);
        len++;
    }
    cur.code[len] = '\0';

    /* 按 ISO 代码/加密货币惯例解析展示精度 */
    if (strcmp(cur.code, "JPY") == 0 || strcmp(cur.code, "KRW") == 0 ||
        strcmp(cur.code, "VND") == 0 || strcmp(cur.code, "IDR") == 0) {
        cur.precision = 0;
    } else if (strcmp(cur.code, "BHD") == 0 || strcmp(cur.code, "KWD") == 0 ||
               strcmp(cur.code, "OMR") == 0 || strcmp(cur.code, "JOD") == 0) {
        cur.precision = 3;
    } else if (strcmp(cur.code, "BTC") == 0 || strcmp(cur.code, "ETH") == 0 ||
               strcmp(cur.code, "SOL") == 0 || strcmp(cur.code, "BNB") == 0) {
        cur.precision = 8;
    } else {
        cur.precision = 2; /* CNY、USD、EUR、HKD、GBP 等法币默认 2 位 */
    }

    return cur;
}

/**
 * @brief 获取货币代码字符串，空货币回退为 "CNY"
 *
 * 该函数保证调用方拿到的永远是非空 C 字符串，便于直接拼接到 JSON 或日志。
 * 回退到 CNY 与 currency_equals() 的规则保持一致：空代码在语义上等价于人民币。
 *
 * @param cur 货币对象指针；为 NULL 时同样回退为 "CNY"
 * @return 货币代码字符串（静态存储期，调用方不得释放）
 */
const char*
currency_code(const currency_t* cur)
{
    if (!cur || cur->code[0] == '\0') {
        return "CNY";
    }
    return cur->code;
}

/**
 * @brief 大小写不敏感地比较两个货币是否相同
 *
 * 空代码被视为 "CNY"，因此 CURRENCY_NONE 与 CURRENCY_CNY 比较结果相等。
 * 这是为了兼容历史数据中未写入 currency 字段、实际按人民币处理的记录。
 *
 * @param a 第一个货币对象
 * @param b 第二个货币对象
 * @return true 表示货币相同；false 表示不同
 */
bool
currency_equals(currency_t a, currency_t b)
{
    const char* ca = a.code[0] != '\0' ? a.code : "CNY";
    const char* cb = b.code[0] != '\0' ? b.code : "CNY";
    return strcasecmp(ca, cb) == 0;
}

/**
 * @brief 判断货币对象是否有效（是否携带非空代码）
 *
 * 有效性仅检查代码非空，不校验该代码是否在受支持列表内——系统允许自定义币种。
 *
 * @param cur 待检查的货币对象
 * @return true 表示代码非空；false 表示未指定货币
 */
bool
currency_is_valid(currency_t cur)
{
    return cur.code[0] != '\0';
}

/**
 * @brief 获取货币展示精度（小数位数）
 *
 * 该精度用于 money/price 转字符串时的定点舍入，以及金额比较时的最小粒度。
 *
 * @param cur 货币对象
 * @return 小数位数（0/2/3/8 等）
 */
uint8_t
currency_precision(currency_t cur)
{
    return cur.precision;
}
