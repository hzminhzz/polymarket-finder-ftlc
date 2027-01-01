#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#ifdef __FTLC__
#define WF_TIGHT_64 [[layout::tight]] [[layout::fits(64)]]
#define WF_TIGHT_32 [[layout::tight]] [[layout::fits(32)]]
#else
#define WF_TIGHT_64
#define WF_TIGHT_32
#endif

namespace wf {

// Compact 64-byte position record (1 per cache line, zero heap strings, FTLC [[layout::fits(64)]])
// Replaces Python pandas DataFrame rows for O(1) memory footprint and microsecond wallet audits.
struct WF_TIGHT_64 PositionRec64 {
    uint64_t event_hash;      //  8B: FNV-1a hash of event_cluster_id (event_id / norm_slug / cid)
    uint64_t cond_hash;       //  8B: FNV-1a hash of condition_id
    double   true_cost;       //  8B: max(act_buy, entry_cost, total_cost, implied_cost)
    double   total_pnl;       //  8B: realized_pnl + unrealized_pnl
    double   avg_price;       //  8B: clipped/raw entry avg price [0..1]
    int64_t  first_ts;        //  8B: first buy/entry epoch sec (0 = unset)
    int64_t  last_ts;         //  8B: last event/exit epoch sec (0 = unset)
    uint32_t sell_cnt;        //  4B: matched SELL trade count
    uint16_t buy_cnt;         //  2B: matched BUY trade count
    uint8_t  outcome_code;    //  1B: 0=other, 1=yes, 2=no
    uint8_t  flags;           //  1B: bit0=is_open, bit1=is_hedged, bit2=has_split_merge, bit3=is_hold_expiry
};
static_assert(sizeof(PositionRec64) == 64, "PositionRec64 must be exactly 64 bytes");

static constexpr uint8_t POS_FLAG_OPEN        = 1u << 0;
static constexpr uint8_t POS_FLAG_HEDGED      = 1u << 1;
static constexpr uint8_t POS_FLAG_SPLIT_MERGE = 1u << 2;
static constexpr uint8_t POS_FLAG_HOLD_EXPIRY = 1u << 3;

struct PresetConfig {
    double   min_net_pnl          = 1000.0;
    double   min_pv_pct           = 3.0;
    double   max_inactive_days    = 7.0;
    double   quick_no_sell_pct    = 60.0;
    int32_t  min_markets          = 100;
    int32_t  max_markets_30d      = 600;
    int32_t  max_markets_window   = 5000;
    int32_t  max_act_pages        = 8;
    int32_t  min_events           = 25;
    int32_t  min_act_matched      = 25;
    double   min_hold_hours       = 3.0;
    double   live_cutoff_hours    = 1.5;
    double   max_live_cap_pct     = 20.0;
    double   min_zero_sell_pct    = 80.0;
    double   min_hold_redeem      = 80.0;
    double   min_true_roi         = 5.0;
    double   min_cap_edge         = 2.5;
    double   min_event_z          = 2.0;
    double   min_core_band        = 80.0;
    double   max_high_fav         = 15.0;
    double   max_hedged_pct       = 10.0;
    bool     require_ex_top5      = true;
    double   max_open_loss_ratio  = 0.35;
};

struct EvalMetrics {
    double   tot_cost         = 0.0;
    double   tot_pnl          = 0.0;
    double   roi_pct          = 0.0;
    double   cap_edge_pct     = 0.0;
    double   z_score          = 0.0;
    double   deflated_z       = 0.0;
    double   med_hold_hours   = 0.0;
    double   live_cap_pct     = 100.0;
    double   zero_sell_pct    = 0.0;
    double   redeem_pnl_pct   = 0.0;
    double   core_pct         = 0.0;
    double   high_fav_pct     = 0.0;
    double   hedged_pct       = 0.0;
    double   ex_top5          = 0.0;
    double   ex_top5_pct      = 0.0;
    double   open_pnl         = 0.0;
    double   pnl_30d          = 0.0;
    double   roi_30d          = 0.0;
    double   med_pos_30d      = 0.0;
    int32_t  gates            = 0;
    uint32_t fail_mask        = 0;
    uint32_t warn_mask        = 0;
    int32_t  n_settled        = 0;
    int32_t  n_matched        = 0;
    int32_t  n_events         = 0;
    int32_t  markets_30d      = 0;
    int32_t  n_30d            = 0;
    int32_t  sm_markets       = 0;
    int32_t  months_total     = 0;
    int32_t  months_pos       = 0;
    int32_t  wf_total         = 0;
    int32_t  wf_pos           = 0;
    bool     has_hold_data    = false;
    bool     is_recent_neg    = false;
    bool     open_baghold     = false;
    bool     has_ex_top5_pct  = false;
};

// Fail bitmask constants
static constexpr uint32_t FAIL_EVENTS        = 1u << 0;
static constexpr uint32_t FAIL_ACT_MATCH     = 1u << 1;
static constexpr uint32_t FAIL_HOLD_NA       = 1u << 2;
static constexpr uint32_t FAIL_HOLD_LOW      = 1u << 3;
static constexpr uint32_t FAIL_LIVE_CAP      = 1u << 4;
static constexpr uint32_t FAIL_ZERO_SELL     = 1u << 5;
static constexpr uint32_t FAIL_REDEEM        = 1u << 6;
static constexpr uint32_t FAIL_ROI           = 1u << 7;
static constexpr uint32_t FAIL_EDGE          = 1u << 8;
static constexpr uint32_t FAIL_EVZ           = 1u << 9;
static constexpr uint32_t FAIL_CORE_BAND     = 1u << 10;
static constexpr uint32_t FAIL_HIGH_FAV      = 1u << 11;
static constexpr uint32_t FAIL_HEDGE         = 1u << 12;
static constexpr uint32_t FAIL_EXTOP5        = 1u << 13;
static constexpr uint32_t FAIL_OPEN_BAGHOLD  = 1u << 14;

// Warning bitmask constants
static constexpr uint32_t WARN_SELLS_INCOMP  = 1u << 0;
static constexpr uint32_t WARN_Z_BELOW_EMAX  = 1u << 1;
static constexpr uint32_t WARN_RECENT_NEG    = 1u << 2;
static constexpr uint32_t WARN_EXTOP5_LOW    = 1u << 3;
static constexpr uint32_t WARN_HEDGE_NEAR    = 1u << 4;
static constexpr uint32_t WARN_OPEN_NEAR     = 1u << 5;

inline uint64_t fnv1a_64(std::string_view sv) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : sv) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

// Acklam's rational approximation for inverse standard normal CDF (max error < 1.15e-9)
// Pure C++23 noexcept, zero external deps, matches Python NormalDist().inv_cdf().
inline double norm_inv_cdf(double p) noexcept {
    if (p <= 1e-15) p = 1e-15;
    if (p >= 1.0 - 1e-15) p = 1.0 - 1e-15;

    static constexpr double a[6] = {
        -3.969683028665376e+01,  2.209460984245205e+02,
        -2.759285104469687e+02,  1.383577518672690e+02,
        -3.066479806614716e+01,  2.506628277459239e+00
    };
    static constexpr double b[5] = {
        -5.447609879822406e+01,  1.615858368580409e+02,
        -1.556989798598866e+02,  6.680131188771972e+01,
        -1.328068155288572e+01
    };
    static constexpr double c[6] = {
        -7.784894002430293e-03, -3.223964580411365e-01,
        -2.400758277161838e+00, -2.549732539343734e+00,
         4.374664141464968e+00,  2.938163982698783e+00
    };
    static constexpr double d[4] = {
         7.784695709041462e-03,  3.224671290700398e-01,
         2.445134137142996e+00,  3.754408661907416e+00
    };

    constexpr double plow = 0.02425;
    constexpr double phigh = 1.0 - plow;
    if (p < plow) {
        const double q = std::sqrt(-2.0 * std::log(p));
        return (((((c[0]*q + c[1])*q + c[2])*q + c[3])*q + c[4])*q + c[5]) /
               ((((d[0]*q + d[1])*q + d[2])*q + d[3])*q + 1.0);
    }
    if (p <= phigh) {
        const double q = p - 0.5;
        const double r = q * q;
        return (((((a[0]*r + a[1])*r + a[2])*r + a[3])*r + a[4])*r + a[5]) * q /
               (((((b[0]*r + b[1])*r + b[2])*r + b[3])*r + b[4])*r + 1.0);
    }
    const double q = std::sqrt(-2.0 * std::log(1.0 - p));
    return -(((((c[0]*q + c[1])*q + c[2])*q + c[3])*q + c[4])*q + c[5]) /
            ((((d[0]*q + d[1])*q + d[2])*q + d[3])*q + 1.0);
}

inline double calc_evt_max_z(int32_t n_scanned) noexcept {
    constexpr double EULER_GAMMA = 0.5772156649015329;
    const double n = static_cast<double>(n_scanned < 2 ? 2 : n_scanned);
    const double q1 = std::clamp(1.0 / n, 1e-12, 0.5);
    const double q2 = std::clamp(1.0 / (n * 2.71828182845904523536), 1e-12, 0.5);
    const double z1 = -norm_inv_cdf(q1);
    const double z2 = -norm_inv_cdf(q2);
    const double out = (1.0 - EULER_GAMMA) * z1 + EULER_GAMMA * z2;
    return out > 0.0 ? out : 0.0;
}

inline double calc_fwer_z(int32_t n_scanned, double alpha = 0.05) noexcept {
    const double n = static_cast<double>(n_scanned < 2 ? 2 : n_scanned);
    const double q = std::clamp(alpha / n, 1e-12, 0.5);
    const double out = -norm_inv_cdf(q);
    return out > 0.0 ? out : 0.0;
}

// Hot zero-alloc single-pass accumulator over PositionRec64 array (FTLC --facts verified)
struct HotAccum {
    double  tot_cost        = 0.0;
    double  tot_pnl         = 0.0;
    double  open_pnl        = 0.0;
    double  edge_num        = 0.0;
    double  core_cost       = 0.0;
    double  high_fav_cost   = 0.0;
    double  hedged_cost     = 0.0;
    double  matched_pos_pnl = 0.0;
    double  hold_pos_pnl    = 0.0;
    double  pnl_30d         = 0.0;
    double  cost_30d        = 0.0;
    double  live_cost       = 0.0;
    double  hold_cost_sum   = 0.0;
    double  top5_pnl[5]     = {0.0, 0.0, 0.0, 0.0, 0.0};
    int32_t n_settled       = 0;
    int32_t n_matched       = 0;
    int32_t n_zero_sell     = 0;
    int32_t n_30d           = 0;
    int32_t sm_markets      = 0;
    int32_t top5_cnt        = 0;
};

[[gnu::noinline]] inline HotAccum accumulate_positions_hot(
    const PositionRec64* recs,
    size_t count,
    int64_t cut_30d_ts,
    double live_cutoff_sec) noexcept {
    HotAccum a{};
    for (size_t i = 0; i < count; ++i) {
        const PositionRec64& r = recs[i];
        if (r.flags & POS_FLAG_OPEN) {
            a.open_pnl += r.total_pnl;
            continue;
        }
        ++a.n_settled;
        const double c = r.true_cost > 0.0 ? r.true_cost : 0.0;
        const double p = r.avg_price < 0.02 ? 0.02 : (r.avg_price > 0.98 ? 0.98 : r.avg_price);
        a.tot_cost += c;
        a.tot_pnl  += r.total_pnl;

        if (c > 0.05) {
            double rp = p * (1.0 + r.total_pnl / c);
            if (rp < 0.0) rp = 0.0;
            if (rp > 1.0) rp = 1.0;
            a.edge_num += (rp - p) * c;
        }

        if (r.avg_price >= 0.20 && r.avg_price <= 0.80) a.core_cost += c;
        if (r.avg_price >= 0.85) a.high_fav_cost += c;
        if (r.flags & POS_FLAG_HEDGED) a.hedged_cost += c;
        if (r.flags & POS_FLAG_SPLIT_MERGE) ++a.sm_markets;

        if (r.buy_cnt > 0 || r.sell_cnt > 0) {
            ++a.n_matched;
            if (r.sell_cnt == 0) ++a.n_zero_sell;
            if (r.total_pnl > 0.0) {
                a.matched_pos_pnl += r.total_pnl;
                if (r.flags & POS_FLAG_HOLD_EXPIRY) a.hold_pos_pnl += r.total_pnl;
            }
        }

        if (r.first_ts > 0 && r.last_ts >= r.first_ts) {
            const double hold_sec = static_cast<double>(r.last_ts - r.first_ts);
            a.hold_cost_sum += c;
            if (hold_sec < live_cutoff_sec) a.live_cost += c;
        }

        if (r.last_ts >= cut_30d_ts) {
            ++a.n_30d;
            a.pnl_30d += r.total_pnl;
            a.cost_30d += c;
        }

        // Maintain top-5 positive/largest PnL values inline without allocating or sorting all rows
        if (a.top5_cnt < 5) {
            a.top5_pnl[a.top5_cnt++] = r.total_pnl;
            for (int k = a.top5_cnt - 1; k > 0 && a.top5_pnl[k] > a.top5_pnl[k - 1]; --k) {
                const double tmp = a.top5_pnl[k];
                a.top5_pnl[k] = a.top5_pnl[k - 1];
                a.top5_pnl[k - 1] = tmp;
            }
        } else if (r.total_pnl > a.top5_pnl[4]) {
            a.top5_pnl[4] = r.total_pnl;
            for (int k = 4; k > 0 && a.top5_pnl[k] > a.top5_pnl[k - 1]; --k) {
                const double tmp = a.top5_pnl[k];
                a.top5_pnl[k] = a.top5_pnl[k - 1];
                a.top5_pnl[k - 1] = tmp;
            }
        }
    }
    return a;
}

inline double median_inplace(std::vector<double>& v) noexcept {
    if (v.empty()) return 0.0;
    const size_t n = v.size();
    const size_t mid = n / 2;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid), v.end());
    const double hi = v[mid];
    if ((n & 1u) != 0u) return hi;
    const double lo = *std::max_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid));
    return 0.5 * (lo + hi);
}

// Full 4-Gate + Weather mutually-exclusive Event-Z evaluator (replaces pandas WalletEvaluator)
inline EvalMetrics evaluate_wallet(
    const std::vector<PositionRec64>& positions,
    const PresetConfig& cfg,
    bool is_weather,
    double evt_max_z,
    bool sells_complete,
    int64_t now_ts) {
    EvalMetrics m{};
    if (positions.empty()) return m;

    const int64_t cut_30d = now_ts - 30LL * 86400LL;
    const HotAccum a = accumulate_positions_hot(
        positions.data(), positions.size(), cut_30d, cfg.live_cutoff_hours * 3600.0);
    if (a.n_settled == 0) return m;

    m.n_settled  = a.n_settled;
    m.n_matched  = a.n_matched;
    m.n_30d      = a.n_30d;
    m.sm_markets = a.sm_markets;
    m.tot_cost   = a.tot_cost;
    m.tot_pnl    = a.tot_pnl;
    m.open_pnl   = a.open_pnl;
    m.pnl_30d    = a.pnl_30d;
    m.roi_30d    = (a.cost_30d > 0.0) ? (a.pnl_30d / a.cost_30d * 100.0) : 0.0;
    m.roi_pct    = (a.tot_cost > 0.0) ? (a.tot_pnl / a.tot_cost * 100.0) : 0.0;
    m.cap_edge_pct = (a.edge_num / (a.tot_cost > 1.0 ? a.tot_cost : 1.0)) * 100.0;

    const double denom_cost = a.tot_cost > 1.0 ? a.tot_cost : 1.0;
    m.core_pct     = a.core_cost / denom_cost * 100.0;
    m.high_fav_pct = a.high_fav_cost / denom_cost * 100.0;
    m.hedged_pct   = a.hedged_cost / denom_cost * 100.0;
    m.zero_sell_pct = (a.n_matched > 0) ? (static_cast<double>(a.n_zero_sell) / a.n_matched * 100.0) : 0.0;
    m.redeem_pnl_pct = (a.matched_pos_pnl > 0.0) ? (a.hold_pos_pnl / a.matched_pos_pnl * 100.0) : 0.0;

    double top5_sum = 0.0;
    for (int k = 0; k < a.top5_cnt; ++k) top5_sum += a.top5_pnl[k];
    m.ex_top5 = a.tot_pnl - top5_sum;
    if (a.tot_pnl > 0.0) {
        m.has_ex_top5_pct = true;
        m.ex_top5_pct = m.ex_top5 / a.tot_pnl * 100.0;
    }

    // Collect medians, unique 30d markets, WF 30d windows, monthly PnL, and event-sorted indices
    std::vector<double> matched_holds;
    std::vector<double> all_holds;
    std::vector<double> costs_30d;
    std::vector<double> costs_all;
    std::vector<uint64_t> m30_cids;
    std::vector<size_t> ev_order;
    matched_holds.reserve(static_cast<size_t>(a.n_settled));
    all_holds.reserve(static_cast<size_t>(a.n_settled));
    costs_all.reserve(static_cast<size_t>(a.n_settled));
    ev_order.reserve(static_cast<size_t>(a.n_settled));

    // WF 30d buckets: [90..60), [60..30), [30..-1)
    int32_t wf_cnt[3] = {0, 0, 0};
    double  wf_sum[3] = {0.0, 0.0, 0.0};

    // Monthly PnL buckets (year*12 + month)
    struct MonthBucket { int32_t ym; double pnl; };
    std::vector<MonthBucket> months;

    for (size_t i = 0; i < positions.size(); ++i) {
        const PositionRec64& r = positions[i];
        if (r.flags & POS_FLAG_OPEN) continue;

        costs_all.push_back(r.true_cost);
        if (r.true_cost > 0.0) ev_order.push_back(i);

        if (r.first_ts > 0 && r.last_ts >= r.first_ts) {
            const double h = static_cast<double>(r.last_ts - r.first_ts) / 3600.0;
            all_holds.push_back(h);
            if (r.buy_cnt > 0 || r.sell_cnt > 0) matched_holds.push_back(h);
        }

        if (r.last_ts > 0) {
            if (r.last_ts >= cut_30d) {
                costs_30d.push_back(r.true_cost);
                if (r.cond_hash != 0) m30_cids.push_back(r.cond_hash);
            }
            const int64_t age = now_ts - r.last_ts;
            if (age <= 90LL * 86400LL && age > 60LL * 86400LL) { ++wf_cnt[0]; wf_sum[0] += r.total_pnl; }
            else if (age <= 60LL * 86400LL && age > 30LL * 86400LL) { ++wf_cnt[1]; wf_sum[1] += r.total_pnl; }
            else if (age <= 30LL * 86400LL && age > -86400LL) { ++wf_cnt[2]; wf_sum[2] += r.total_pnl; }

            // Fast UTC year-month key (civil calendar from Unix days)
            const int64_t z = (r.last_ts / 86400LL) + 719468LL;
            const int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
            const uint64_t doe = static_cast<uint64_t>(z - era * 146097LL);
            const uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
            const int64_t y = static_cast<int64_t>(yoe) + era * 400;
            const uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
            const uint64_t mp = (5 * doy + 2) / 153;
            const int32_t mo = static_cast<int32_t>(mp < 10 ? mp + 3 : mp - 9);
            const int32_t yr = static_cast<int32_t>(y + (mo <= 2 ? 1 : 0));
            const int32_t ym = yr * 12 + mo;
            bool found = false;
            for (auto& mb : months) {
                if (mb.ym == ym) { mb.pnl += r.total_pnl; found = true; break; }
            }
            if (!found) months.push_back({ym, r.total_pnl});
        }
    }

    m.med_pos_30d = (costs_30d.size() >= 10) ? median_inplace(costs_30d) : median_inplace(costs_all);
    std::sort(m30_cids.begin(), m30_cids.end());
    m30_cids.erase(std::unique(m30_cids.begin(), m30_cids.end()), m30_cids.end());
    m.markets_30d = static_cast<int32_t>(m30_cids.size());

    auto& hold_src = (matched_holds.size() >= 5) ? matched_holds : all_holds;
    m.has_hold_data = hold_src.size() >= 5;
    if (m.has_hold_data) {
        m.med_hold_hours = median_inplace(hold_src);
        m.live_cap_pct = a.live_cost / (a.hold_cost_sum > 1.0 ? a.hold_cost_sum : 1.0) * 100.0;
    }

    for (int k = 0; k < 3; ++k) {
        if (wf_cnt[k] >= 5) {
            ++m.wf_total;
            if (wf_sum[k] > 0.0) ++m.wf_pos;
        }
    }
    if (a.n_settled >= 10) {
        m.months_total = static_cast<int32_t>(months.size());
        for (const auto& mb : months) {
            if (mb.pnl > 0.0) ++m.months_pos;
        }
    }

    // Event-Z (exact discrete mutually-exclusive variance for Weather, conservative sum-of-stds otherwise)
    std::sort(ev_order.begin(), ev_order.end(), [&](size_t i, size_t j) {
        if (positions[i].event_hash != positions[j].event_hash)
            return positions[i].event_hash < positions[j].event_hash;
        return positions[i].cond_hash < positions[j].cond_hash;
    });

    double sum_var = 0.0;
    int32_t n_ev = 0;
    size_t idx = 0;
    while (idx < ev_order.size()) {
        const uint64_t eh = positions[ev_order[idx]].event_hash;
        size_t end = idx + 1;
        while (end < ev_order.size() && positions[ev_order[end]].event_hash == eh) ++end;
        ++n_ev;

        const size_t group_len = end - idx;
        if (group_len == 1) {
            const auto& r = positions[ev_order[idx]];
            const double p = std::clamp(r.avg_price, 0.02, 0.98);
            const double s = r.true_cost * std::sqrt((1.0 - p) / p);
            sum_var += s * s;
            idx = end;
            continue;
        }

        bool used_me = false;
        if (is_weather) {
            bool all_yn = true;
            for (size_t k = idx; k < end; ++k) {
                const auto& r = positions[ev_order[k]];
                if ((r.outcome_code != 1 && r.outcome_code != 2) || r.cond_hash == 0) {
                    all_yn = false;
                    break;
                }
            }
            if (all_yn) {
                struct CidAgg { uint64_t cid; double s_yes, s_no, q_num, q_den; };
                std::vector<CidAgg> cids;
                for (size_t k = idx; k < end; ++k) {
                    const auto& r = positions[ev_order[k]];
                    const double p = std::clamp(r.avg_price, 0.02, 0.98);
                    const double sh = r.true_cost / p;
                    if (cids.empty() || cids.back().cid != r.cond_hash) {
                        cids.push_back({r.cond_hash, 0.0, 0.0, 0.0, 0.0});
                    }
                    auto& d = cids.back();
                    if (r.outcome_code == 1) {
                        d.s_yes += sh;
                        d.q_num += r.true_cost * p;
                    } else {
                        d.s_no += sh;
                        d.q_num += r.true_cost * (1.0 - p);
                    }
                    d.q_den += r.true_cost;
                }
                if (cids.size() >= 2) {
                    double sum_q = 0.0;
                    for (const auto& d : cids) sum_q += (d.q_num / d.q_den);
                    if (sum_q > 0.0 && sum_q <= 1.20) {
                        const double scale = sum_q > 1.0 ? (1.0 / sum_q) : 1.0;
                        double sum_qn = 0.0, b0 = 0.0;
                        for (const auto& d : cids) {
                            sum_qn += (d.q_num / d.q_den) * scale;
                            b0 += d.s_no;
                        }
                        const double q0 = std::max(0.0, 1.0 - sum_qn);
                        double mu = q0 * b0;
                        for (const auto& d : cids) {
                            const double qn = (d.q_num / d.q_den) * scale;
                            const double pk = b0 + d.s_yes - d.s_no;
                            mu += qn * pk;
                        }
                        double var_ev = q0 * (b0 - mu) * (b0 - mu);
                        for (const auto& d : cids) {
                            const double qn = (d.q_num / d.q_den) * scale;
                            const double pk = b0 + d.s_yes - d.s_no;
                            var_ev += qn * (pk - mu) * (pk - mu);
                        }
                        sum_var += (var_ev > 0.0 ? var_ev : 0.0);
                        used_me = true;
                    }
                }
            }
        }
        if (!used_me) {
            double s_ev = 0.0;
            for (size_t k = idx; k < end; ++k) {
                const auto& r = positions[ev_order[k]];
                const double p = std::clamp(r.avg_price, 0.02, 0.98);
                s_ev += r.true_cost * std::sqrt((1.0 - p) / p);
            }
            sum_var += s_ev * s_ev;
        }
        idx = end;
    }

    m.n_events = n_ev;
    m.z_score = (sum_var > 0.0) ? (a.tot_pnl / std::sqrt(sum_var)) : 0.0;
    m.deflated_z = m.z_score - evt_max_z;

    // 4-Gate Checks (identical semantics to v9.3.2)
    uint32_t g1 = 0, g2 = 0, g3 = 0, g4 = 0;
    if (m.n_events < cfg.min_events) g1 |= FAIL_EVENTS;
    if (m.n_matched < cfg.min_act_matched) g1 |= FAIL_ACT_MATCH;
    if (!m.has_hold_data) g1 |= FAIL_HOLD_NA;
    else if (m.med_hold_hours <= cfg.min_hold_hours) g1 |= FAIL_HOLD_LOW;
    if (m.has_hold_data && m.live_cap_pct > cfg.max_live_cap_pct) g1 |= FAIL_LIVE_CAP;

    if (m.zero_sell_pct <= cfg.min_zero_sell_pct) g2 |= FAIL_ZERO_SELL;
    if (m.redeem_pnl_pct <= cfg.min_hold_redeem) g2 |= FAIL_REDEEM;

    if (m.roi_pct < cfg.min_true_roi) g3 |= FAIL_ROI;
    if (m.cap_edge_pct < cfg.min_cap_edge) g3 |= FAIL_EDGE;
    if (m.z_score <= cfg.min_event_z) g3 |= FAIL_EVZ;

    m.open_baghold = m.open_pnl < -cfg.max_open_loss_ratio * std::max(a.tot_pnl, 1.0);
    if (m.core_pct <= cfg.min_core_band) g4 |= FAIL_CORE_BAND;
    if (m.high_fav_pct > cfg.max_high_fav) g4 |= FAIL_HIGH_FAV;
    if (m.hedged_pct >= cfg.max_hedged_pct) g4 |= FAIL_HEDGE;
    if (cfg.require_ex_top5 && m.ex_top5 <= 0.0) g4 |= FAIL_EXTOP5;
    if (m.open_baghold) g4 |= FAIL_OPEN_BAGHOLD;

    m.fail_mask = g1 | g2 | g3 | g4;
    m.gates = (g1 == 0 ? 1 : 0) + (g2 == 0 ? 1 : 0) + (g3 == 0 ? 1 : 0) + (g4 == 0 ? 1 : 0);

    // Non-blocking warnings
    m.is_recent_neg = (m.n_30d >= 5 && m.pnl_30d < -0.5);
    if (!sells_complete) m.warn_mask |= WARN_SELLS_INCOMP;
    if (m.deflated_z < 0.0) m.warn_mask |= WARN_Z_BELOW_EMAX;
    if (m.is_recent_neg) m.warn_mask |= WARN_RECENT_NEG;
    if (m.has_ex_top5_pct && m.ex_top5_pct > 0.0 && m.ex_top5_pct < 10.0) m.warn_mask |= WARN_EXTOP5_LOW;
    if (m.hedged_pct >= 7.0 && m.hedged_pct < cfg.max_hedged_pct) m.warn_mask |= WARN_HEDGE_NEAR;
    if (!m.open_baghold && a.tot_pnl > 0.0 && m.open_pnl < -0.20 * a.tot_pnl) m.warn_mask |= WARN_OPEN_NEAR;

    return m;
}

}  // namespace wf
