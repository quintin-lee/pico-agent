#pragma once

static bool
key_is_dropped(const char* k)
{
    if (!k || !k[0]) {
        return false;
    }
    return strcasecmp(k, "user_id") == 0 || strcasecmp(k, "owner_user_id") == 0 ||
           strcasecmp(k, "member_user_id") == 0;
}

/* Opaque keys: string values are not scanned for PII text (URL / token / timestamp / code etc.),
 * to avoid masking breaking machine-readable structures. draft_token is a *_token key and must be skipped to avoid breaking HMAC. */
static bool
key_is_opaque(const char* k)
{
    if (!k || !k[0]) {
        return false;
    }
    if (strcasecmp(k, "token") == 0) {
        return true;
    }
    size_t n = strlen(k);
    if (n > 6 && strcasecmp(k + n - 6, "_token") == 0) {
        return true;
    }
    static const char* opaque_keys[] = {
        "url",
        "link",
        "href",
        "icon",
        "quote_source",
        "symbol",
        "currency",
        "locale",
        "timezone",
        "mermaid",
        "id",
        "created_at",
        "updated_at",
        "last_sync_at",
        "date",
        "deadline",
        "expense_date",
        "transaction_date",
        "report_date",
    };
    for (size_t i = 0; i < sizeof(opaque_keys) / sizeof(opaque_keys[0]); ++i) {
        if (strcasecmp(k, opaque_keys[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* Never treated as an amount (ratio / count / identifier / quote) */
static bool
key_is_never_amount(const char* k)
{
    if (!k || !k[0]) {
        return false;
    }
    if (strcasecmp(k, "id") == 0 || strcasecmp(k, "total") == 0 || strcasecmp(k, "close") == 0 ||
        strcasecmp(k, "open") == 0 || strcasecmp(k, "high") == 0 || strcasecmp(k, "low") == 0 ||
        strcasecmp(k, "volume") == 0 || strcasecmp(k, "price") == 0 ||
        strcasecmp(k, "currency") == 0 || strcasecmp(k, "status") == 0 ||
        strcasecmp(k, "grade") == 0 || strcasecmp(k, "version") == 0 ||
        strcasecmp(k, "sort_order") == 0) {
        return true;
    }
    static const char* never_sub[] = {"pct",
                                      "percent",
                                      "ratio",
                                      "rate",
                                      "count",
                                      "score",
                                      "months",
                                      "days",
                                      "year",
                                      "quantity",
                                      "qty",
                                      "weight",
                                      "page",
                                      "size"};
    for (size_t i = 0; i < sizeof(never_sub) / sizeof(never_sub[0]); ++i) {
        if (strstr(k, never_sub[i])) {
            return true;
        }
    }
    size_t n = strlen(k);
    if (n > 3 && strcasecmp(k + n - 3, "_id") == 0) {
        return true;
    }
    return false;
}

/* Amount keys: exact match + total_ prefix + amount-like suffixes */
static bool
key_is_amount(const char* k)
{
    if (!k || !k[0] || key_is_never_amount(k)) {
        return false;
    }
    static const char* exact[] = {"amount",
                                  "balance",
                                  "balance_after",
                                  "delta",
                                  "cost_basis",
                                  "current_value",
                                  "net_value",
                                  "net_worth",
                                  "liquid_cash",
                                  "avg_burn",
                                  "avg_monthly_burn",
                                  "avg_income",
                                  "monthly_income",
                                  "monthly_expense",
                                  "monthly_limit",
                                  "monthly_budget_limit",
                                  "fee",
                                  "current_amount",
                                  "remaining_amount",
                                  "spent_amount",
                                  "budget_amount",
                                  "projected_amount",
                                  "hist_avg_amount",
                                  "suggested_daily_limit_amount",
                                  "total_value",
                                  "unit_cost",
                                  "avg_cost",
                                  "cost",
                                  "net_savings",
                                  "invested_assets",
                                  "final_balance",
                                  "total_principal",
                                  "total_interest",
                                  "monthly_payment",
                                  "total_repayment",
                                  "loan_amount",
                                  "principal",
                                  "interest",
                                  "gap",
                                  "target_amount",
                                  "income",
                                  "expense",
                                  "savings",
                                  "total_income",
                                  "total_expense",
                                  "total_assets",
                                  "total_liabilities",
                                  "total_debt",
                                  "total_market_value",
                                  "total_cost_basis",
                                  "total_floating_pnl",
                                  "total_realized_pnl",
                                  "floating_pnl",
                                  "realized_pnl",
                                  "market_value",
                                  "unrealized_pnl",
                                  "budget",
                                  "projected",
                                  "liquid",
                                  "cur_total",
                                  "expected_amount",
                                  "inflows",
                                  "outflows",
                                  "mom_diff",
                                  "tx_inflows",
                                  "current_expense",
                                  "prev_expense",
                                  "monthly_burn",
                                  "monthly_surplus",
                                  "total_budget",
                                  "total_projected",
                                  "stale_annual_saving",
                                  "avg_amt",
                                  "avg_sq"};
    for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); ++i) {
        if (strcasecmp(k, exact[i]) == 0) {
            return true;
        }
    }
    if (strncasecmp(k, "total_", 6) == 0) {
        return true;
    }
    size_t             n = strlen(k);
    static const char* suffixes[] = {"_amount",
                                     "_balance",
                                     "_value",
                                     "_cost",
                                     "_income",
                                     "_expense",
                                     "_pnl",
                                     "_cash",
                                     "_debt",
                                     "_assets",
                                     "_liabilities",
                                     "_burn",
                                     "_savings",
                                     "_payment",
                                     "_interest",
                                     "_principal",
                                     "_repayment",
                                     "_worth",
                                     "_budget",
                                     "_projected",
                                     "_saving",
                                     "_surplus"};
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); ++i) {
        size_t slen = strlen(suffixes[i]);
        if (n > slen && strcasecmp(k + n - slen, suffixes[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* Fields completely removed in ratio-only mode: all numeric fields and side-channel fields that could reveal absolute values */
