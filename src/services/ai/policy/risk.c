#include "services/ai/policy/risk.h"
#include "common/db.h"
#include <math.h>
#include <string.h>
#include <strings.h>

const char*
ai_risk_level_to_string(ai_risk_level_t level)
{
    switch (level) {
    case AI_RISK_READ_ONLY:
        return "READ_ONLY";
    case AI_RISK_LOW:
        return "LOW";
    case AI_RISK_MEDIUM:
        return "MEDIUM";
    case AI_RISK_HIGH:
        return "HIGH";
    case AI_RISK_CRITICAL:
        return "CRITICAL";
    default:
        return "UNKNOWN";
    }
}

ai_risk_level_t
ai_risk_level_from_string(const char* str)
{
    if (!str) {
        return AI_RISK_LOW;
    }
    if (strcmp(str, "READ_ONLY") == 0 || strcmp(str, "read_only") == 0) {
        return AI_RISK_READ_ONLY;
    }
    if (strcmp(str, "LOW") == 0 || strcmp(str, "low") == 0) {
        return AI_RISK_LOW;
    }
    if (strcmp(str, "MEDIUM") == 0 || strcmp(str, "medium") == 0) {
        return AI_RISK_MEDIUM;
    }
    if (strcmp(str, "HIGH") == 0 || strcmp(str, "high") == 0) {
        return AI_RISK_HIGH;
    }
    if (strcmp(str, "CRITICAL") == 0 || strcmp(str, "critical") == 0) {
        return AI_RISK_CRITICAL;
    }
    return AI_RISK_LOW;
}

static const double k_risk_overflow_amount = 1e18;

static double
extract_object_amount(const csilk_json_t* obj, const char* fallback_currency)
{
    if (!obj || !csilk_json_is_object(obj)) {
        return 0.0;
    }

    static const char* const k_amount_keys[] = {"amount",
                                              "total_amount",
                                              "value",
                                              "cost",
                                              "fee",
                                              "limit",
                                              "target_amount",
                                              NULL};

    double max_field = 0.0;
    for (int i = 0; k_amount_keys[i]; i++) {
        if (!csilk_json_get(obj, k_amount_keys[i])) {
            continue;
        }
        double v = db_get_num(obj, k_amount_keys[i]);
        if (!isfinite(v)) {
            return k_risk_overflow_amount;
        }
        double av = fabs(v);
        if (av > max_field) {
            max_field = av;
        }
    }

    bool has_price = (csilk_json_get(obj, "price") != NULL);
    bool has_qty = (csilk_json_get(obj, "quantity") != NULL);
    if (has_price || has_qty) {
        double price = has_price ? db_get_num(obj, "price") : 0.0;
        double qty = has_qty ? db_get_num(obj, "quantity") : 0.0;
        if (!isfinite(price) || !isfinite(qty)) {
            return k_risk_overflow_amount;
        }
        double notional = fabs(price) * fabs(qty);
        if (!isfinite(notional)) {
            return k_risk_overflow_amount;
        }
        if (notional > max_field) {
            max_field = notional;
        }
    }

    /* Amount participates in risk assessment at face value (fallback_currency kept for signature compatibility) */
    (void)fallback_currency;

    return max_field;
}

void
ai_risk_extract_amounts(const csilk_json_t* args, double* out_max_amount, double* out_total_amount)
{
    double max_amt = 0.0;
    double total_amt = 0.0;

    if (args && csilk_json_is_object(args)) {
        max_amt = extract_object_amount(args, NULL);
        total_amt = max_amt;

        const csilk_json_t* actions = csilk_json_get(args, "actions");
        if (actions && csilk_json_is_array(actions)) {
            size_t count = csilk_json_array_size(actions);
            double batch_sum = 0.0;
            for (size_t i = 0; i < count; i++) {
                const csilk_json_t* item = csilk_json_array_get(actions, i);
                double item_amt = extract_object_amount(item, NULL);

                const csilk_json_t* sub_arguments = csilk_json_get(item, "arguments");
                if (sub_arguments && csilk_json_is_object(sub_arguments)) {
                    double sub_amt = extract_object_amount(sub_arguments, NULL);
                    if (sub_amt > item_amt) {
                        item_amt = sub_amt;
                    }
                }
                const csilk_json_t* sub_args = csilk_json_get(item, "args");
                if (sub_args && csilk_json_is_object(sub_args)) {
                    double sub_amt = extract_object_amount(sub_args, NULL);
                    if (sub_amt > item_amt) {
                        item_amt = sub_amt;
                    }
                }

                if (item_amt > max_amt) {
                    max_amt = item_amt;
                }
                if (!isfinite(item_amt)) {
                    batch_sum = k_risk_overflow_amount;
                } else if (item_amt > 0.0) {
                    batch_sum += item_amt;
                    if (!isfinite(batch_sum)) {
                        batch_sum = k_risk_overflow_amount;
                    }
                }
            }
            if (!isfinite(batch_sum)) {
                total_amt = k_risk_overflow_amount;
            } else if (batch_sum > total_amt) {
                total_amt = batch_sum;
            }
        }
    }

    if (out_max_amount) {
        *out_max_amount = max_amt;
    }
    if (out_total_amount) {
        *out_total_amount = total_amt;
    }
}

ai_risk_level_t
ai_risk_assess(const char* tool_name, const csilk_json_t* args)
{
    if (!tool_name || !tool_name[0]) {
        return AI_RISK_READ_ONLY;
    }

    /* 1. Explicitly very high-risk tools (destructive operations) */
    if (strcmp(tool_name, "read_file") == 0 || strcmp(tool_name, "list_dir") == 0 ||
        strcmp(tool_name, "search_files") == 0 || strcmp(tool_name, "find_files") == 0 ||
        strcmp(tool_name, "file_outline") == 0 ||
        strcmp(tool_name, "lsp_query") == 0 ||
        strcmp(tool_name, "view_image") == 0 || strcmp(tool_name, "update_plan") == 0 ||
        strcmp(tool_name, "list_agents") == 0 || strcmp(tool_name, "wait_agent") == 0 ||
        strcmp(tool_name, "list_mcp_resources") == 0 ||
        strcmp(tool_name, "read_mcp_resource") == 0) {
        return AI_RISK_READ_ONLY;
    }
    if (strcmp(tool_name, "apply_patch") == 0 || strcmp(tool_name, "shell_poll") == 0 ||
        strcmp(tool_name, "shell_stop") == 0) {
        return AI_RISK_MEDIUM;
    }
    if (strcmp(tool_name, "shell_exec") == 0 || strcmp(tool_name, "shell_start") == 0 ||
        strcmp(tool_name, "run_checks") == 0) {
        return AI_RISK_HIGH;
    }
    if (strcmp(tool_name, "reset_account") == 0 || strcmp(tool_name, "clear_all_data") == 0 ||
        strcmp(tool_name, "truncate_tables") == 0) {
        return AI_RISK_CRITICAL;
    }

    /* 2. Check parameter amounts (including extended fields and batch cumulative amounts), dynamically escalating risk */
    double max_amount = 0.0;
    double total_amount = 0.0;
    ai_risk_extract_amounts(args, &max_amount, &total_amount);
    double amount = total_amount > max_amount ? total_amount : max_amount;

    /* 3. Execution-type write operations (Execution) */
    if (strncmp(tool_name, "confirm_", 8) == 0) {
        if (amount >= 50000.0) {
            return AI_RISK_CRITICAL;
        }
        return AI_RISK_HIGH;
    }

    /* 4. Proposal-type draft generation operations (Proposal) */
    if (strncmp(tool_name, "propose_", 8) == 0 || strncmp(tool_name, "draft_", 6) == 0) {
        if (amount >= 50000.0) {
            return AI_RISK_HIGH;
        }
        return AI_RISK_MEDIUM;
    }

    /* 5. Simulation and auxiliary calculation tools */
    if (strncmp(tool_name, "calculate_", 10) == 0 || strcmp(tool_name, "web_search") == 0) {
        return AI_RISK_LOW;
    }

    /* 6. Query-type tools */
    if (strncmp(tool_name, "get_", 4) == 0 || strncmp(tool_name, "query_", 6) == 0 ||
        strncmp(tool_name, "list_", 5) == 0) {
        return AI_RISK_READ_ONLY;
    }

    return AI_RISK_LOW;
}
