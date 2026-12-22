#include "core/financial/analytics.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int
parse_ymd(const char* s, int* out_y, int* out_m, int* out_d)
{
    if (!s || strlen(s) < 10) {
        return -1;
    }
    if (s[4] != '-' || s[7] != '-') {
        return -1;
    }
    int y = 0;
    int m = 0;
    int d = 0;
    if (sscanf(s, "%4d-%2d-%2d", &y, &m, &d) != 3) {
        return -1;
    }
    if (y < 1900 || y > 2200 || m < 1 || m > 12 || d < 1 || d > 31) {
        return -1;
    }
    *out_y = y;
    *out_m = m;
    *out_d = d;
    return 0;
}

/* Howard Hinnant civil-from-days / days-from-civil algorithms (timezone-free) */
static long long
days_from_civil(int y, int m, int d)
{
    y -= (m <= 2);
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned  yoe = (unsigned)(y - (int)(era * 400));
    const unsigned  doy = (153U * (unsigned)(m + (m > 2 ? -3 : 9)) + 2U) / 5U + (unsigned)d - 1U;
    const unsigned  doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097LL + (long long)doe - 719468LL;
}

static void
civil_from_days(long long z, int* out_y, int* out_m, int* out_d)
{
    z += 719468LL;
    const long long era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    const unsigned  doe = (unsigned)(z - era * 146097LL);
    const unsigned  yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    const long long y   = (long long)yoe + era * 400LL;
    const unsigned  doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    const unsigned  mp  = (5U * doy + 2U) / 153U;
    const unsigned  d   = doy - (153U * mp + 2U) / 5U + 1U;
    const unsigned  m   = mp + (mp < 10U ? 3U : (unsigned)-9);
    *out_y              = (int)(y + (m <= 2U));
    *out_m              = (int)m;
    *out_d              = (int)d;
}

int
mf_analytics_date_diff_days(const char* date_a, const char* date_b, int* out_days)
{
    if (!date_a || !date_b || !out_days) {
        return -1;
    }
    int y1 = 0, m1 = 0, d1 = 0;
    int y2 = 0, m2 = 0, d2 = 0;
    if (parse_ymd(date_a, &y1, &m1, &d1) != 0 || parse_ymd(date_b, &y2, &m2, &d2) != 0) {
        return -1;
    }
    *out_days = (int)(days_from_civil(y2, m2, d2) - days_from_civil(y1, m1, d1));
    return 0;
}

int
mf_analytics_date_add_days(const char* date_str, int delta_days, char* out_buf, size_t out_sz)
{
    if (!date_str || !out_buf || out_sz < 11) {
        return -1;
    }
    int y = 0, m = 0, d = 0;
    if (parse_ymd(date_str, &y, &m, &d) != 0) {
        return -1;
    }
    long long z = days_from_civil(y, m, d) + (long long)delta_days;
    int       ny = 0, nm = 0, nd = 0;
    civil_from_days(z, &ny, &nm, &nd);
    snprintf(out_buf, out_sz, "%04d-%02d-%02d", ny, nm, nd);
    return 0;
}

int
mf_analytics_calc_twrr_and_risk(const mf_analytics_day_input_t* days,
                                size_t                          n_days,
                                double                          risk_free_annual,
                                mf_analytics_nav_point_t*       out_points,
                                mf_analytics_risk_summary_t*    out_summary)
{
    if (!out_summary) {
        return -1;
    }
    memset(out_summary, 0, sizeof(*out_summary));

    if (!days || n_days == 0) {
        return 0;
    }

    double cum_factor = 1.0;
    double peak_nav   = 100.0;
    char   peak_date[16];
    snprintf(peak_date, sizeof(peak_date), "%s", days[0].date);

    /* Welford 在线均值与方差统计（仅统计存在有效投资基线的活跃日） */
    int    active_count = 0;
    double mean_r       = 0.0;
    double m2_r         = 0.0;

    for (size_t i = 0; i < n_days; i++) {
        double start_nav = days[i].start_nav;
        double end_nav   = days[i].end_nav;
        double cf        = days[i].net_external_cf;

        double denom = (cf > 0.0) ? (start_nav + cf) : start_nav;
        double r_t   = 0.0;
        bool   is_active = (denom > 1e-8);
        if (is_active) {
            r_t = (end_nav - start_nav - cf) / denom;
            if (r_t < -0.999999) {
                r_t = -0.999999;
            }
            cum_factor *= (1.0 + r_t);

            active_count++;
            double delta = r_t - mean_r;
            mean_r += delta / (double)active_count;
            double delta2 = r_t - mean_r;
            m2_r += delta * delta2;
        }

        double nav_idx = 100.0 * cum_factor;
        if (nav_idx > peak_nav + 1e-9) {
            peak_nav = nav_idx;
            snprintf(peak_date, sizeof(peak_date), "%s", days[i].date);
        }

        double dd_pct = 0.0;
        if (peak_nav > 1e-8 && nav_idx < peak_nav) {
            dd_pct = ((nav_idx - peak_nav) / peak_nav) * 100.0; /* <= 0 */
        }

        double dd_mag = -dd_pct;
        if (dd_mag > out_summary->max_drawdown_pct) {
            out_summary->max_drawdown_pct = dd_mag;
            snprintf(out_summary->max_drawdown_peak_date,
                     sizeof(out_summary->max_drawdown_peak_date),
                     "%s",
                     peak_date);
            snprintf(out_summary->max_drawdown_trough_date,
                     sizeof(out_summary->max_drawdown_trough_date),
                     "%s",
                     days[i].date);
        }

        if (out_points) {
            snprintf(out_points[i].date, sizeof(out_points[i].date), "%s", days[i].date);
            out_points[i].nav_index        = nav_idx;
            out_points[i].cumulative_pct   = (cum_factor - 1.0) * 100.0;
            out_points[i].daily_return_pct = r_t * 100.0;
            out_points[i].drawdown_pct     = dd_pct;
            out_points[i].market_value     = end_nav;
            out_points[i].net_cashflow     = cf;
        }
    }

    out_summary->twrr_pct     = (cum_factor - 1.0) * 100.0;
    out_summary->trading_days = active_count;

    int span_days = 0;
    if (n_days >= 2 &&
        mf_analytics_date_diff_days(days[0].date, days[n_days - 1].date, &span_days) == 0 &&
        span_days >= 30 && cum_factor > 1e-8) {
        out_summary->annualized_valid = true;
        out_summary->twrr_annualized_pct =
            (pow(cum_factor, 365.0 / (double)span_days) - 1.0) * 100.0;
    } else {
        out_summary->annualized_valid    = false;
        out_summary->twrr_annualized_pct = 0.0;
    }

    if (active_count >= 2) {
        double var_daily = m2_r / (double)(active_count - 1);
        double std_daily = var_daily > 0.0 ? sqrt(var_daily) : 0.0;
        out_summary->annualized_volatility_pct = std_daily * sqrt(252.0) * 100.0;
        if (std_daily > 1e-10) {
            double daily_rf          = risk_free_annual / 252.0;
            out_summary->sharpe_ratio = ((mean_r - daily_rf) / std_daily) * sqrt(252.0);
        }
    }

    return 0;
}

static double
xirr_npv(const mf_analytics_cashflow_t* cf, const double* years, size_t n, double rate)
{
    double sum  = 0.0;
    double base = 1.0 + rate;
    if (base <= 1e-9) {
        base = 1e-9;
    }
    for (size_t i = 0; i < n; i++) {
        sum += cf[i].amount * pow(base, -years[i]);
    }
    return sum;
}

static double
xirr_dnpv(const mf_analytics_cashflow_t* cf, const double* years, size_t n, double rate)
{
    double sum  = 0.0;
    double base = 1.0 + rate;
    if (base <= 1e-9) {
        base = 1e-9;
    }
    for (size_t i = 0; i < n; i++) {
        if (years[i] != 0.0) {
            sum += -years[i] * cf[i].amount * pow(base, -years[i] - 1.0);
        }
    }
    return sum;
}

int
mf_analytics_calc_xirr(const mf_analytics_cashflow_t* cashflows,
                       size_t                         n,
                       double*                        out_xirr_pct,
                       bool*                          out_valid)
{
    if (!out_xirr_pct || !out_valid) {
        return -1;
    }
    *out_xirr_pct = 0.0;
    *out_valid    = false;

    if (!cashflows || n < 2) {
        return 0;
    }

    bool   has_pos = false;
    bool   has_neg = false;
    double years_buf[512];
    bool   heap_used = (n > 512);
    double* years    = heap_used ? (double*)malloc(n * sizeof(double)) : years_buf;
    if (!years) {
        return -1;
    }

    int max_days = 0;
    for (size_t i = 0; i < n; i++) {
        if (cashflows[i].amount > 1e-8) {
            has_pos = true;
        } else if (cashflows[i].amount < -1e-8) {
            has_neg = true;
        }
        int diff = 0;
        if (mf_analytics_date_diff_days(cashflows[0].date, cashflows[i].date, &diff) != 0) {
            if (heap_used) {
                free(years);
            }
            return -1;
        }
        if (diff > max_days) {
            max_days = diff;
        }
        years[i] = (double)diff / 365.0;
    }

    if (!has_pos || !has_neg || max_days <= 0) {
        if (heap_used) {
            free(years);
        }
        return 0;
    }

    /* 1) 牛顿-拉夫逊法快速收敛 */
    double r = 0.1;
    for (int iter = 0; iter < 60; iter++) {
        double f  = xirr_npv(cashflows, years, n, r);
        double df = xirr_dnpv(cashflows, years, n, r);
        if (fabs(f) < 1e-6) {
            *out_xirr_pct = r * 100.0;
            *out_valid    = true;
            if (heap_used) {
                free(years);
            }
            return 0;
        }
        if (fabs(df) < 1e-12) {
            break;
        }
        double next_r = r - f / df;
        if (next_r <= -0.999 || next_r > 50.0 || isnan(next_r) || isinf(next_r)) {
            break;
        }
        if (fabs(next_r - r) < 1e-7) {
            *out_xirr_pct = next_r * 100.0;
            *out_valid    = true;
            if (heap_used) {
                free(years);
            }
            return 0;
        }
        r = next_r;
    }

    /* 2) 二分法兜底寻根 */
    double lo   = -0.99;
    double hi   = 10.0;
    double f_lo = xirr_npv(cashflows, years, n, lo);
    double f_hi = xirr_npv(cashflows, years, n, hi);
    if (f_lo * f_hi <= 0.0) {
        for (int iter = 0; iter < 80; iter++) {
            double mid   = 0.5 * (lo + hi);
            double f_mid = xirr_npv(cashflows, years, n, mid);
            if (fabs(f_mid) < 1e-6 || (hi - lo) < 1e-7) {
                *out_xirr_pct = mid * 100.0;
                *out_valid    = true;
                break;
            }
            if ((f_lo > 0.0 && f_mid > 0.0) || (f_lo < 0.0 && f_mid < 0.0)) {
                lo   = mid;
                f_lo = f_mid;
            } else {
                hi   = mid;
                f_hi = f_mid;
            }
        }
    }

    if (heap_used) {
        free(years);
    }
    return 0;
}

int
mf_analytics_align_benchmark(const mf_analytics_nav_point_t*     nav_points,
                             size_t                              n_nav,
                             const mf_analytics_benchmark_bar_t* bars,
                             size_t                              n_bars,
                             mf_analytics_benchmark_point_t*     out_points,
                             double*                             out_bench_cum_pct,
                             double*                             out_excess_pct,
                             bool*                               out_has_data)
{
    if (!out_bench_cum_pct || !out_excess_pct || !out_has_data) {
        return -1;
    }
    *out_bench_cum_pct = 0.0;
    *out_excess_pct    = 0.0;
    *out_has_data      = false;

    if (!nav_points || n_nav == 0 || !bars || n_bars == 0 || !out_points) {
        return 0;
    }

    /* 找每一天 <= date 的最新收盘价（前向填充），若早于首日行情则取首日有效价 */
    double base_close = 0.0;
    size_t bar_idx    = 0;
    double last_close = 0.0;

    for (size_t i = 0; i < n_bars; i++) {
        if (bars[i].close_price > 0.0) {
            last_close = bars[i].close_price;
            break;
        }
    }
    if (last_close <= 0.0) {
        return 0;
    }

    for (size_t i = 0; i < n_nav; i++) {
        const char* target_date = nav_points[i].date;
        while (bar_idx < n_bars && strcmp(bars[bar_idx].date, target_date) <= 0) {
            if (bars[bar_idx].close_price > 0.0) {
                last_close = bars[bar_idx].close_price;
            }
            bar_idx++;
        }
        if (base_close <= 0.0) {
            base_close = last_close;
        }

        double nav_idx = 100.0 * (last_close / base_close);
        double cum_pct = (last_close / base_close - 1.0) * 100.0;
        double excess  = nav_points[i].cumulative_pct - cum_pct;

        snprintf(out_points[i].date, sizeof(out_points[i].date), "%s", target_date);
        out_points[i].close_price    = last_close;
        out_points[i].nav_index      = nav_idx;
        out_points[i].cumulative_pct = cum_pct;
        out_points[i].excess_pct     = excess;
    }

    *out_bench_cum_pct = out_points[n_nav - 1].cumulative_pct;
    *out_excess_pct    = out_points[n_nav - 1].excess_pct;
    *out_has_data      = true;
    return 0;
}
