#include "core/financial/amortization.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool
is_leap_year(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

static int
days_in_month(int year, int month)
{
    static const int mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) {
        return 30;
    }
    if (month == 2 && is_leap_year(year)) {
        return 29;
    }
    return mdays[month - 1];
}

static bool
parse_ymd(const char* ymd, int* out_y, int* out_m, int* out_d)
{
    if (!ymd || strlen(ymd) != 10 || ymd[4] != '-' || ymd[7] != '-') {
        return false;
    }
    int y = 0, m = 0, d = 0;
    if (sscanf(ymd, "%d-%d-%d", &y, &m, &d) != 3) {
        return false;
    }
    if (y < 1900 || y > 2200 || m < 1 || m > 12 || d < 1 || d > days_in_month(y, m)) {
        return false;
    }
    *out_y = y;
    *out_m = m;
    *out_d = d;
    return true;
}

static void
add_days_ymd(int y, int m, int d, int delta_days, int* out_y, int* out_m, int* out_d)
{
    while (delta_days > 0) {
        int dim = days_in_month(y, m);
        int rem = dim - d;
        if (delta_days <= rem) {
            d += delta_days;
            delta_days = 0;
        } else {
            delta_days -= (rem + 1);
            d = 1;
            m++;
            if (m > 12) {
                m = 1;
                y++;
            }
        }
    }
    *out_y = y;
    *out_m = m;
    *out_d = d;
}

static int
periods_per_year(const char* frequency)
{
    if (!frequency || !frequency[0] || strcmp(frequency, "monthly") == 0) {
        return 12;
    }
    if (strcmp(frequency, "weekly") == 0) {
        return 52;
    }
    if (strcmp(frequency, "biweekly") == 0) {
        return 26;
    }
    if (strcmp(frequency, "quarterly") == 0) {
        return 4;
    }
    if (strcmp(frequency, "semi_annual") == 0) {
        return 2;
    }
    if (strcmp(frequency, "annual") == 0) {
        return 1;
    }
    return 12;
}

static int
round_money_dec(decimal_t d, currency_t cur, money_t* out)
{
    int32_t   prec = (int32_t)currency_precision(cur);
    decimal_t rounded;
    if (decimal_round(d, prec, ROUND_HALF_UP, &rounded) != DECIMAL_OK) {
        return -1;
    }
    *out = money_from_decimal(rounded, cur);
    return 0;
}

/* 计算 (1 + r)^n，保持 scale=12 避免 600 期幂次溢出 */
static int
decimal_pow1p(decimal_t r, int n, decimal_t* out)
{
    decimal_t one = decimal_one();
    decimal_t base;
    if (decimal_add(one, r, &base) != DECIMAL_OK) {
        return -1;
    }
    if (decimal_round(base, 12, ROUND_HALF_UP, &base) != DECIMAL_OK) {
        return -1;
    }

    decimal_t res = one;
    int       exp = n;
    while (exp > 0) {
        if ((exp & 1) != 0) {
            decimal_t tmp;
            if (decimal_mul(res, base, &tmp) != DECIMAL_OK) {
                return -1;
            }
            if (decimal_round(tmp, 12, ROUND_HALF_UP, &res) != DECIMAL_OK) {
                return -1;
            }
        }
        exp >>= 1;
        if (exp > 0) {
            decimal_t sq;
            if (decimal_mul(base, base, &sq) != DECIMAL_OK) {
                return -1;
            }
            if (decimal_round(sq, 12, ROUND_HALF_UP, &base) != DECIMAL_OK) {
                return -1;
            }
        }
    }
    *out = res;
    return 0;
}

bool
mf_amort_method_from_str(const char* s, mf_amort_method_t* out)
{
    if (!s || !out) {
        return false;
    }
    if (strcmp(s, "none") == 0 || s[0] == '\0') {
        *out = MF_AMORT_NONE;
        return true;
    }
    if (strcmp(s, "equal_installment") == 0) {
        *out = MF_AMORT_EQUAL_INSTALLMENT;
        return true;
    }
    if (strcmp(s, "equal_principal") == 0) {
        *out = MF_AMORT_EQUAL_PRINCIPAL;
        return true;
    }
    if (strcmp(s, "interest_only") == 0) {
        *out = MF_AMORT_INTEREST_ONLY;
        return true;
    }
    if (strcmp(s, "fixed_fee_installment") == 0) {
        *out = MF_AMORT_FIXED_FEE_INSTALLMENT;
        return true;
    }
    return false;
}

const char*
mf_amort_method_to_str(mf_amort_method_t method)
{
    switch (method) {
    case MF_AMORT_NONE:
        return "none";
    case MF_AMORT_EQUAL_INSTALLMENT:
        return "equal_installment";
    case MF_AMORT_EQUAL_PRINCIPAL:
        return "equal_principal";
    case MF_AMORT_INTEREST_ONLY:
        return "interest_only";
    case MF_AMORT_FIXED_FEE_INSTALLMENT:
        return "fixed_fee_installment";
    default:
        return "none";
    }
}

bool
mf_amort_is_valid_frequency(const char* frequency)
{
    if (!frequency || !frequency[0]) {
        return false;
    }
    return strcmp(frequency, "weekly") == 0 || strcmp(frequency, "biweekly") == 0 ||
           strcmp(frequency, "monthly") == 0 || strcmp(frequency, "quarterly") == 0 ||
           strcmp(frequency, "semi_annual") == 0 || strcmp(frequency, "annual") == 0;
}

int
mf_amort_next_due_date(const char* base_ymd,
                       const char* frequency,
                       int         day_of_period,
                       int         step,
                       char*       out_ymd,
                       size_t      out_cap)
{
    if (!base_ymd || !out_ymd || out_cap < 11 || step < 0) {
        return -1;
    }
    int y = 0, m = 0, d = 0;
    if (!parse_ymd(base_ymd, &y, &m, &d)) {
        return -1;
    }
    const char* eff_freq = (frequency && frequency[0]) ? frequency : "monthly";
    if (!mf_amort_is_valid_frequency(eff_freq)) {
        return -1;
    }
    if (step == 0) {
        snprintf(out_ymd, out_cap, "%04d-%02d-%02d", y, m, d);
        return 0;
    }

    if (strcmp(eff_freq, "weekly") == 0 || strcmp(eff_freq, "biweekly") == 0) {
        int stride = (strcmp(eff_freq, "weekly") == 0) ? 7 : 14;
        int ny = 0, nm = 0, nd = 0;
        add_days_ymd(y, m, d, step * stride, &ny, &nm, &nd);
        snprintf(out_ymd, out_cap, "%04d-%02d-%02d", ny, nm, nd);
        return 0;
    }

    int month_step = 1;
    if (strcmp(eff_freq, "quarterly") == 0) {
        month_step = 3;
    } else if (strcmp(eff_freq, "semi_annual") == 0) {
        month_step = 6;
    } else if (strcmp(eff_freq, "annual") == 0) {
        month_step = 12;
    }

    int total_months = (y * 12 + (m - 1)) + step * month_step;
    int ny = total_months / 12;
    int nm = (total_months % 12) + 1;
    int target_day = (day_of_period >= 1 && day_of_period <= 31) ? day_of_period : d;
    int max_dim = days_in_month(ny, nm);
    int nd = (target_day > max_dim) ? max_dim : target_day;
    snprintf(out_ymd, out_cap, "%04d-%02d-%02d", ny, nm, nd);
    return 0;
}

static int
compute_period_rate(const mf_amort_params_t* params, decimal_t* out_rate)
{
    if (decimal_is_negative(params->annual_rate_pct)) {
        return -1;
    }
    int ppy = periods_per_year(params->frequency);
    if (params->method == MF_AMORT_FIXED_FEE_INSTALLMENT) {
        /* 固定费率分期：annual_rate_pct 表示每期手续费率(%) */
        decimal_t hundred = decimal_from_int(100);
        return decimal_div(params->annual_rate_pct, hundred, 12, ROUND_HALF_UP, out_rate) ==
                       DECIMAL_OK
                   ? 0
                   : -1;
    }
    decimal_t divisor = decimal_from_int((int64_t)ppy * 100);
    return decimal_div(params->annual_rate_pct, divisor, 12, ROUND_HALF_UP, out_rate) == DECIMAL_OK
               ? 0
               : -1;
}

static int
compute_pmt(money_t principal, decimal_t period_rate, int n, money_t* out_pmt)
{
    int32_t prec = (int32_t)currency_precision(principal.currency);
    if (decimal_is_zero(period_rate)) {
        decimal_t q;
        if (decimal_div(
                principal.amount, decimal_from_int(n), prec, ROUND_HALF_UP, &q) != DECIMAL_OK) {
            return -1;
        }
        *out_pmt = money_from_decimal(q, principal.currency);
        return 0;
    }
    decimal_t factor;
    if (decimal_pow1p(period_rate, n, &factor) != 0) {
        return -1;
    }
    decimal_t denom;
    if (decimal_sub(factor, decimal_one(), &denom) != DECIMAL_OK || decimal_is_zero(denom)) {
        return -1;
    }
    decimal_t tmp, numer, pmt_dec;
    if (decimal_mul(principal.amount, period_rate, &tmp) != DECIMAL_OK) {
        return -1;
    }
    if (decimal_mul(tmp, factor, &numer) != DECIMAL_OK) {
        return -1;
    }
    if (decimal_div(numer, denom, prec, ROUND_HALF_UP, &pmt_dec) != DECIMAL_OK) {
        return -1;
    }
    *out_pmt = money_from_decimal(pmt_dec, principal.currency);
    return 0;
}

int
mf_amort_generate_schedule(const mf_amort_params_t* params,
                           mf_amort_period_t*       out_periods,
                           size_t                   max_periods,
                           size_t*                  out_count,
                           mf_amort_summary_t*      out_summary)
{
    if (!params || !money_is_positive(params->principal) || params->total_periods < 1 ||
        params->total_periods > MF_AMORT_MAX_PERIODS) {
        return -1;
    }
    if (out_periods && max_periods < (size_t)params->total_periods) {
        return -1;
    }
    int y = 0, m = 0, d = 0;
    if (!parse_ymd(params->start_date, &y, &m, &d)) {
        return -1;
    }
    const char* freq = (params->frequency[0]) ? params->frequency : "monthly";
    if (!mf_amort_is_valid_frequency(freq)) {
        return -1;
    }

    currency_t cur = params->principal.currency;
    money_t    p0;
    if (money_round(params->principal, ROUND_HALF_UP, &p0) != DECIMAL_OK ||
        !money_is_positive(p0)) {
        return -1;
    }

    decimal_t period_rate = decimal_zero();
    if (compute_period_rate(params, &period_rate) != 0) {
        return -1;
    }

    money_t pmt = money_zero(cur);
    money_t base_principal = money_zero(cur);
    money_t fixed_fee = money_zero(cur);
    int     n = params->total_periods;

    if (params->method == MF_AMORT_EQUAL_INSTALLMENT) {
        if (compute_pmt(p0, period_rate, n, &pmt) != 0) {
            return -1;
        }
    } else if (params->method == MF_AMORT_EQUAL_PRINCIPAL ||
               params->method == MF_AMORT_FIXED_FEE_INSTALLMENT) {
        int32_t   prec = (int32_t)currency_precision(cur);
        decimal_t q;
        if (decimal_div(p0.amount, decimal_from_int(n), prec, ROUND_HALF_UP, &q) != DECIMAL_OK) {
            return -1;
        }
        base_principal = money_from_decimal(q, cur);
        if (params->method == MF_AMORT_FIXED_FEE_INSTALLMENT) {
            decimal_t fee_dec;
            if (decimal_mul(p0.amount, period_rate, &fee_dec) != DECIMAL_OK ||
                round_money_dec(fee_dec, cur, &fixed_fee) != 0) {
                return -1;
            }
        }
    }

    mf_amort_summary_t summary;
    memset(&summary, 0, sizeof(summary));
    summary.principal_total = money_zero(cur);
    summary.interest_total = money_zero(cur);
    summary.fee_total = money_zero(cur);
    summary.repayment_total = money_zero(cur);
    summary.first_period_amount = money_zero(cur);
    summary.last_period_amount = money_zero(cur);

    money_t rem = p0;
    for (int k = 1; k <= n; k++) {
        mf_amort_period_t row;
        memset(&row, 0, sizeof(row));
        row.period_no = k;
        if (mf_amort_next_due_date(
                params->start_date, freq, params->day_of_period, k - 1, row.due_date,
                sizeof(row.due_date)) != 0) {
            return -1;
        }
        row.principal = money_zero(cur);
        row.interest = money_zero(cur);
        row.fee = money_zero(cur);

        if (params->method == MF_AMORT_NONE) {
            row.fee = p0;
            row.total = p0;
            row.remaining_principal = money_zero(cur);
        } else if (params->method == MF_AMORT_EQUAL_INSTALLMENT) {
            decimal_t int_raw;
            if (decimal_mul(rem.amount, period_rate, &int_raw) != DECIMAL_OK ||
                round_money_dec(int_raw, cur, &row.interest) != 0) {
                return -1;
            }
            if (k == n) {
                row.principal = rem;
            } else if (decimal_is_zero(period_rate)) {
                row.principal = (money_cmp(pmt, rem) > 0) ? rem : pmt;
            } else {
                money_t diff;
                if (money_sub(pmt, row.interest, &diff) != DECIMAL_OK) {
                    return -1;
                }
                if (money_is_negative(diff)) {
                    diff = money_zero(cur);
                }
                row.principal = (money_cmp(diff, rem) > 0) ? rem : diff;
            }
            if (money_sub(rem, row.principal, &rem) != DECIMAL_OK ||
                money_add(row.principal, row.interest, &row.total) != DECIMAL_OK) {
                return -1;
            }
            row.remaining_principal = rem;
        } else if (params->method == MF_AMORT_EQUAL_PRINCIPAL) {
            decimal_t int_raw;
            if (decimal_mul(rem.amount, period_rate, &int_raw) != DECIMAL_OK ||
                round_money_dec(int_raw, cur, &row.interest) != 0) {
                return -1;
            }
            row.principal = (k == n || money_cmp(base_principal, rem) > 0) ? rem : base_principal;
            if (money_sub(rem, row.principal, &rem) != DECIMAL_OK ||
                money_add(row.principal, row.interest, &row.total) != DECIMAL_OK) {
                return -1;
            }
            row.remaining_principal = rem;
        } else if (params->method == MF_AMORT_INTEREST_ONLY) {
            decimal_t int_raw;
            if (decimal_mul(p0.amount, period_rate, &int_raw) != DECIMAL_OK ||
                round_money_dec(int_raw, cur, &row.interest) != 0) {
                return -1;
            }
            row.principal = (k == n) ? rem : money_zero(cur);
            if (k == n) {
                rem = money_zero(cur);
            }
            if (money_add(row.principal, row.interest, &row.total) != DECIMAL_OK) {
                return -1;
            }
            row.remaining_principal = rem;
        } else if (params->method == MF_AMORT_FIXED_FEE_INSTALLMENT) {
            row.fee = fixed_fee;
            row.principal = (k == n || money_cmp(base_principal, rem) > 0) ? rem : base_principal;
            if (money_sub(rem, row.principal, &rem) != DECIMAL_OK ||
                money_add(row.principal, row.fee, &row.total) != DECIMAL_OK) {
                return -1;
            }
            row.remaining_principal = rem;
        } else {
            return -1;
        }

        if (money_add(summary.principal_total, row.principal, &summary.principal_total) !=
                DECIMAL_OK ||
            money_add(summary.interest_total, row.interest, &summary.interest_total) !=
                DECIMAL_OK ||
            money_add(summary.fee_total, row.fee, &summary.fee_total) != DECIMAL_OK ||
            money_add(summary.repayment_total, row.total, &summary.repayment_total) != DECIMAL_OK) {
            return -1;
        }
        if (k == 1) {
            summary.first_period_amount = row.total;
        }
        if (k == n) {
            summary.last_period_amount = row.total;
        }
        if (out_periods) {
            out_periods[k - 1] = row;
        }
    }

    if (out_count) {
        *out_count = (size_t)n;
    }
    if (out_summary) {
        *out_summary = summary;
    }
    return 0;
}

int
mf_amort_calc_period(const mf_amort_params_t* params,
                     int                      period_no,
                     money_t                  current_remaining_principal,
                     int                      remaining_periods,
                     mf_amort_period_t*       out_period)
{
    if (!params || !out_period || period_no < 1) {
        return -1;
    }
    if (params->method == MF_AMORT_NONE) {
        memset(out_period, 0, sizeof(*out_period));
        out_period->period_no = period_no;
        if (mf_amort_next_due_date(params->start_date,
                                   params->frequency,
                                   params->day_of_period,
                                   period_no - 1,
                                   out_period->due_date,
                                   sizeof(out_period->due_date)) != 0) {
            return -1;
        }
        money_t p0;
        if (money_round(params->principal, ROUND_HALF_UP, &p0) != DECIMAL_OK) {
            return -1;
        }
        out_period->principal = money_zero(p0.currency);
        out_period->interest = money_zero(p0.currency);
        out_period->fee = p0;
        out_period->total = p0;
        out_period->remaining_principal = money_zero(p0.currency);
        return 0;
    }

    if (money_is_positive(current_remaining_principal) && remaining_periods >= 1 &&
        remaining_periods <= MF_AMORT_MAX_PERIODS) {
        mf_amort_params_t sub = *params;
        sub.principal = current_remaining_principal;
        sub.total_periods = remaining_periods;
        /* 固定费率分期若按原总本金收每期费率，仍沿用原 params->principal 计算手续费 */
        mf_amort_period_t* rows = calloc(MF_AMORT_MAX_PERIODS, sizeof(*rows));
        if (!rows) {
            return -1;
        }
        size_t cnt = 0;
        if (mf_amort_generate_schedule(&sub, rows, MF_AMORT_MAX_PERIODS, &cnt, NULL) != 0 ||
            cnt == 0) {
            free(rows);
            return -1;
        }
        *out_period = rows[0];
        free(rows);
        out_period->period_no = period_no;
        if (params->method == MF_AMORT_FIXED_FEE_INSTALLMENT) {
            decimal_t rate_dec = decimal_zero();
            money_t   orig_fee = money_zero(params->principal.currency);
            decimal_t fee_raw;
            if (compute_period_rate(params, &rate_dec) != 0 ||
                decimal_mul(params->principal.amount, rate_dec, &fee_raw) != DECIMAL_OK ||
                round_money_dec(fee_raw, params->principal.currency, &orig_fee) != 0) {
                return -1;
            }
            out_period->fee = orig_fee;
            if (money_add(out_period->principal, out_period->fee, &out_period->total) !=
                DECIMAL_OK) {
                return -1;
            }
        }
        if (mf_amort_next_due_date(params->start_date,
                                   params->frequency,
                                   params->day_of_period,
                                   period_no - 1,
                                   out_period->due_date,
                                   sizeof(out_period->due_date)) != 0) {
            return -1;
        }
        return 0;
    }

    if (period_no > params->total_periods || params->total_periods > MF_AMORT_MAX_PERIODS) {
        return -1;
    }
    mf_amort_period_t* rows = calloc(MF_AMORT_MAX_PERIODS, sizeof(*rows));
    if (!rows) {
        return -1;
    }
    size_t cnt = 0;
    if (mf_amort_generate_schedule(params, rows, MF_AMORT_MAX_PERIODS, &cnt, NULL) != 0 ||
        (size_t)period_no > cnt) {
        free(rows);
        return -1;
    }
    *out_period = rows[period_no - 1];
    free(rows);
    return 0;
}
