#include "wallet_ftlc_abi.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// === FTLC PLUGIN 1: `toml` compile-time config loader ===
struct EngineToml {
    std::string_view version;
    int max_concurrent_streams;
    int max_host_connections;
    int cache_ttl_sec;
    int connect_timeout_ms;
    int request_timeout_ms;
};
constexpr EngineToml ENGINE_CFG = __load("../config/engine.toml");
static_assert(ENGINE_CFG.max_concurrent_streams >= 32);

// === FTLC PLUGIN 2: `sql` compile-time schema provider ===
__import("../config/cache_schema.sql");

// === FTLC PLUGIN 3: custom `pmgate` compile-time DSL provider ===
__import("../config/gates.pmgate");

// === FTLC PLUGIN 4: `layout` cache-line & zero-padding verifier ===
struct [[layout::tight]] [[layout::fits(64)]] PosRec64 {
    double cost;
    double pnl;
    double avg_price;
    double payout;
    uint64_t event_hash;
    int64_t ts;
    uint32_t flags;
    uint32_t market_tag;
    double _pad_aligned; // keeps exact 64B? wait: 4*8 + 2*8 + 2*4 = 56B -> 1 double = 64B
};
static_assert(sizeof(PosRec64) == 64);

// === FTLC PLUGIN 5: `soa` Structure-of-Arrays SIMD columnar transform ===
struct [[soa::layout]] PosSoA {
    double cost;
    double pnl;
    double avg_price;
    double payout;
    uint64_t event_hash;
    int64_t ts;
    uint32_t flags;
};

struct [[layout::tight]] HotSoAAccum {
    double total_cost;
    double total_pnl;
    double core_cost;
    double pnl_30d;
    double cost_30d;
    double expected_wins;
    double var_wins;
    double actual_wins;
    int32_t count_30d;
    int32_t count_total;
    int32_t no_sell_cnt;
    int32_t redeem_cnt;
};

static inline double acklam_norm_inv_cdf(double p) noexcept {
    if (p <= 0.0) return -8.0;
    if (p >= 1.0) return 8.0;
    static constexpr double a1 = -3.969683028665376e+01, a2 =  2.209460984245205e+02,
                            a3 = -2.759285104469687e+02, a4 =  1.383577518672690e+02,
                            a5 = -3.066479806614716e+01, a6 =  2.506628277459239e+00;
    static constexpr double b1 = -5.447609879822406e+01, b2 =  1.615858368580409e+02,
                            b3 = -1.556989798598866e+02, b4 =  6.680131188771972e+01,
                            b5 = -1.328068155288572e+01;
    static constexpr double c1 = -7.784894002430293e-03, c2 = -3.223964580411365e-01,
                            c3 = -2.400758277161838e+00, c4 = -2.549732539343734e+00,
                            c5 =  4.374664141464968e+00, c6 =  2.938163982698783e+00;
    static constexpr double d1 =  7.784695709041462e-03, d2 =  3.224671290700398e-01,
                            d3 =  2.445134137142996e+00, d4 =  3.754408661907416e+00;
    static constexpr double p_low = 0.02425, p_high = 1.0 - p_low;
    double q = 0.0, r = 0.0;
    if (p < p_low) {
        q = std::sqrt(-2.0 * std::log(p));
        return (((((c1*q + c2)*q + c3)*q + c4)*q + c5)*q + c6) / ((((d1*q + d2)*q + d3)*q + d4)*q + 1.0);
    }
    if (p <= p_high) {
        q = p - 0.5;
        r = q * q;
        return (((((a1*r + a2)*r + a3)*r + a4)*r + a5)*r + a6)*q / (((((b1*r + b2)*r + b3)*r + b4)*r + b5)*r + 1.0);
    }
    q = std::sqrt(-2.0 * std::log(1.0 - p));
    return -(((((c1*q + c2)*q + c3)*q + c4)*q + c5)*q + c6) / ((((d1*q + d2)*q + d3)*q + d4)*q + 1.0);
}

// Hot zero-alloc, zero-throw, zero-syscall SoA columnar reduction kernel!
__attribute__((noinline))
static HotSoAAccum reduce_pos_soa_hot(
    const double* __restrict cost,
    const double* __restrict pnl,
    const double* __restrict price,
    const uint32_t* __restrict flags,
    size_t n
) noexcept {
    HotSoAAccum acc{};
    double tc = 0.0, tp = 0.0, cc = 0.0, p30 = 0.0, c30 = 0.0;
    double ew = 0.0, vw = 0.0, aw = 0.0;
    int32_t n30 = 0, ns = 0, rd = 0;

    for (size_t i = 0; i < n; ++i) {
        const double c = cost[i];
        const double p = pnl[i];
        const double pr = price[i];
        const uint32_t fl = flags[i];

        tc += c;
        tp += p;
        if (fl & 2u) cc += c;
        if (fl & 4u) { p30 += p; c30 += c; ++n30; }
        if (!(fl & 16u)) ++ns;
        if (fl & 8u) ++rd;

        const double cp = (pr > 0.01 && pr < 0.99) ? pr : 0.5;
        ew += cp;
        vw += cp * (1.0 - cp);
        if (fl & 1u) aw += 1.0;
    }

    acc.total_cost = tc;
    acc.total_pnl = tp;
    acc.core_cost = cc;
    acc.pnl_30d = p30;
    acc.cost_30d = c30;
    acc.expected_wins = ew;
    acc.var_wins = vw;
    acc.actual_wins = aw;
    acc.count_30d = n30;
    acc.count_total = static_cast<int32_t>(n);
    acc.no_sell_cnt = ns;
    acc.redeem_cnt = rd;
    return acc;
}

static inline uint64_t fnv1a_lower(std::string_view sv) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : sv) {
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + 32);
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

// === FTLC PLUGIN 6: `re` compile-time DFA regexes for multi-market classification ===
extern "C" int pm_ftlc_classify_title(const char* title, size_t len) {
    if (!title || len == 0) return 9;
    char buf[512];
    const size_t n = len < 508 ? len : 508;
    buf[0] = ' ';
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(title[i]);
        buf[i + 1] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : static_cast<char>(c);
    }
    buf[n + 1] = ' ';
    std::string_view sv(buf, n + 2);

    if (re`(highest|lowest) temp|temperature|rainfall|precipitation|snowfall|hurricane|tornado|weather|celsius|fahrenheit|°[cf]`.search(sv))
        return 0; // WEATHER
    if (re`[^a-z](btc|bitcoin|eth|ethereum|sol|solana|xrp|doge|crypto|coinbase|binance|memecoin|fdv|airdrop|token)[^a-z]`.search(sv))
        return 3; // CRYPTO
    if (re`[^a-z](nba|nfl|nhl|mlb|ufc|epl|premier league|champions league|la liga|serie a|ncaa|f1|grand prix|super bowl|world cup|vs\.?)[^a-z]`.search(sv))
        return 2; // SPORTS
    if (re`[^a-z](fomc|fed|federal reserve|cpi|inflation|gdp|recession|unemployment|payroll|rate cut|rate hike|interest rate|bps)[^a-z]`.search(sv))
        return 4; // ECONOMICS
    if (re`[^a-z](s&p|nasdaq|dow jones|nvda|nvidia|tsla|tesla|aapl|apple|msft|amzn|googl|meta|earnings|ipo|stock|treasury|yield|oil|gold)[^a-z]`.search(sv))
        return 5; // FINANCE
    if (re`[^a-z](openai|chatgpt|claude|anthropic|gemini|gpt-|llm|spacex|starship|ai model|apple vision|tiktok|x\.com|elon musk)[^a-z]`.search(sv))
        return 6; // TECH
    if (re`[^a-z](trump|biden|harris|election|president|senate|congress|house of rep|governor|prime minister|tariff|nato|ceasefire|ukraine|israel|iran|china)[^a-z]`.search(sv))
        return 1; // POLITICS
    if (re`[^a-z](say|mention|tweet|speech|press conference|interview)[^a-z]`.search(sv))
        return 8; // MENTIONS
    if (re`[^a-z](oscar|grammy|emmy|box office|netflix|spotify|movie|album|billboard|gta|taylor swift|mrbeast)[^a-z]`.search(sv))
        return 7; // CULTURE
    return 9; // OVERALL
}

extern "C" uint64_t pm_ftlc_event_cluster_hash(const char* title, size_t len, int market_id) {
    if (!title || len == 0) return 0;
    char buf[512];
    const size_t n = len < 510 ? len : 510;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(title[i]);
        buf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : static_cast<char>(c);
    }
    std::string_view sv(buf, n);

    if (market_id == 0) {
        if (auto m = re`in ([a-z .'-]+) on ([a-z]+ \d{1,2})`.search_groups(sv)) {
            char kbuf[256];
            size_t k = 0;
            for (char c : m[1]) if (k < 200) kbuf[k++] = c;
            kbuf[k++] = '|';
            for (char c : m[2]) if (k < 254) kbuf[k++] = c;
            return fnv1a_lower(std::string_view(kbuf, k));
        }
    } else if (market_id == 3) {
        if (auto m = re`(bitcoin|btc|ethereum|eth|solana|sol|xrp|doge).*(on |by )([a-z]+ \d{1,2})`.search_groups(sv)) {
            char kbuf[256];
            size_t k = 0;
            for (char c : m[1]) if (k < 200) kbuf[k++] = c;
            kbuf[k++] = '|';
            for (char c : m[3]) if (k < 254) kbuf[k++] = c;
            return fnv1a_lower(std::string_view(kbuf, k));
        }
    }
    return fnv1a_lower(sv);
}

extern "C" void pm_ftlc_get_engine_cfg(PmFtlcEngineCfg* out) {
    if (!out) return;
    out->max_concurrent_streams = ENGINE_CFG.max_concurrent_streams;
    out->max_host_connections = ENGINE_CFG.max_host_connections;
    out->cache_ttl_sec = ENGINE_CFG.cache_ttl_sec;
    out->connect_timeout_ms = ENGINE_CFG.connect_timeout_ms;
    out->request_timeout_ms = ENGINE_CFG.request_timeout_ms;
}

extern "C" const char* pm_ftlc_get_cache_ddl(void) { return wallet_cache_v11::sql_create; }
extern "C" const char* pm_ftlc_get_runs_ddl(void) { return scan_runs_v11::sql_create; }
extern "C" int pm_ftlc_market_count(void) { return pmgate::MARKET_COUNT; }
extern "C" int pm_ftlc_market_id(const char* name) {
    return name ? pmgate::market_id_from_name(name) : 0;
}

extern "C" void pm_ftlc_get_market_spec(int mid, PmFtlcMarketSpec* out) {
    if (!out) return;
    if (mid < 0 || mid >= pmgate::MARKET_COUNT) mid = 0;
    const auto& s = pmgate::SPECS[mid];
    out->name = s.name;
    out->min_pnl = s.min_pnl;
    out->min_pv = s.min_pv;
    out->max_buy_age_d = s.max_buy_age_d;
    out->min_nosell_pct = s.min_nosell_pct;
    out->max_30d_mkts = s.max_30d_mkts;
    out->min_events = s.min_events;
    out->min_roi = s.min_roi;
    out->min_edge = s.min_edge;
    out->min_z = s.min_z;
    out->min_core_pct = s.min_core_pct;
    out->max_hedge_pct = s.max_hedge_pct;
    out->max_open_loss_pct = s.max_open_loss_pct;
    out->mutually_exclusive = s.mutually_exclusive ? 1 : 0;
}

extern "C" double pm_ftlc_emax_z(int n_trials) {
    if (n_trials <= 1) return 0.0;
    static constexpr double EM = 0.5772156649015329;
    static constexpr double E1 = 2.7182818284590452;
    const double n = static_cast<double>(n_trials);
    return (1.0 - EM) * acklam_norm_inv_cdf(1.0 - 1.0 / n) + EM * acklam_norm_inv_cdf(1.0 - 1.0 / (n * E1));
}

extern "C" double pm_ftlc_fwer_z(int n_trials, double alpha) {
    if (n_trials <= 1) return 1.959963984540054;
    const double p = 1.0 - alpha / (2.0 * static_cast<double>(n_trials));
    return acklam_norm_inv_cdf(p);
}

extern "C" void pm_ftlc_eval_wallet_soa(
    int market_id,
    const PmFtlcPosInput* positions,
    size_t n_pos,
    int64_t now_ts,
    int window_days,
    double open_unrealized_pnl,
    double hedge_pct,
    double lb_no_sell_pct,
    double lb_redeem_pct,
    PmFtlcEvalOut* out
) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    if (market_id < 0 || market_id >= pmgate::MARKET_COUNT) market_id = 0;
    const auto& spec = pmgate::SPECS[market_id];
    if (!positions || n_pos == 0) return;

    // Load into FTLC `soa::Vector<PosSoA>` for contiguous SIMD columnar reduction
    soa::Vector<PosSoA> vec;
    vec.reserve(n_pos);
    for (size_t i = 0; i < n_pos; ++i) {
        vec.push_back(PosSoA{
            positions[i].cost,
            positions[i].pnl,
            positions[i].avg_price,
            positions[i].payout,
            positions[i].event_hash,
            positions[i].ts,
            positions[i].flags
        });
    }

    const HotSoAAccum acc = reduce_pos_soa_hot(
        vec.cost().data(), vec.pnl().data(), vec.avg_price().data(), vec.flags().data(), vec.size()
    );

    // Event-level discrete aggregation (handles mutually-exclusive ladders cleanly)
    struct EvAgg {
        double cost = 0.0, pnl = 0.0, sum_p = 0.0, win_flag = 0.0;
        int legs = 0;
        bool in_30d = false;
        int64_t max_ts = 0;
    };
    std::unordered_map<uint64_t, EvAgg> evmap;
    evmap.reserve(n_pos);

    int n_buckets = std::max(1, std::min(6, window_days / 30));
    double bucket_pnl[6] = {0, 0, 0, 0, 0, 0};
    bool bucket_active[6] = {false, false, false, false, false, false};

    for (size_t i = 0; i < n_pos; ++i) {
        const auto& r = positions[i];
        auto& e = evmap[r.event_hash];
        e.cost += r.cost;
        e.pnl += r.pnl;
        e.sum_p += (r.avg_price > 0.01 && r.avg_price < 0.99) ? r.avg_price : 0.5;
        if (r.flags & 1u) e.win_flag = 1.0;
        e.legs++;
        if (r.flags & 4u) e.in_30d = true;
        if (r.ts > e.max_ts) e.max_ts = r.ts;

        int64_t age_s = now_ts - r.ts;
        if (age_s >= 0) {
            int b = static_cast<int>(age_s / (30LL * 86400LL));
            if (b >= 0 && b < n_buckets) {
                bucket_pnl[b] += r.pnl;
                bucket_active[b] = true;
            }
        }
    }

    std::vector<double> ev_pnls;
    ev_pnls.reserve(evmap.size());
    double ev_exp_wins = 0.0, ev_var_wins = 0.0, ev_act_wins = 0.0;
    double ev_edge_num = 0.0;
    int ev_30d = 0;

    for (const auto& [h, e] : evmap) {
        ev_pnls.push_back(e.pnl);
        if (e.in_30d) ++ev_30d;
        double p_ev = spec.mutually_exclusive
            ? std::fmin(0.95, std::fmax(0.05, e.sum_p))
            : std::fmin(0.95, std::fmax(0.05, e.sum_p / std::max(1, e.legs)));
        double won = (e.pnl > 0.0) ? 1.0 : 0.0;
        ev_exp_wins += p_ev;
        ev_var_wins += p_ev * (1.0 - p_ev);
        ev_act_wins += won;
        ev_edge_num += (won - p_ev);
    }

    const int n_ev = static_cast<int>(evmap.size());
    const double event_z = (ev_var_wins > 1e-6) ? ((ev_act_wins - ev_exp_wins) / std::sqrt(ev_var_wins)) : 0.0;
    const double edge_pct = (n_ev > 0) ? (100.0 * ev_edge_num / static_cast<double>(n_ev)) : 0.0;
    const double roi_pct = (acc.total_cost > 1e-6) ? (100.0 * acc.total_pnl / acc.total_cost) : 0.0;
    const double core_pct = (acc.total_cost > 1e-6) ? (100.0 * acc.core_cost / acc.total_cost) : 0.0;

    // ExTop5
    std::sort(ev_pnls.begin(), ev_pnls.end(), std::greater<double>());
    double top5_sum = 0.0;
    for (size_t i = 0; i < std::min<size_t>(5, ev_pnls.size()); ++i) {
        if (ev_pnls[i] > 0.0) top5_sum += ev_pnls[i];
    }
    const double ex5_pnl = acc.total_pnl - top5_sum;
    const double ex5_pct = (acc.total_pnl > 1e-6) ? (100.0 * ex5_pnl / acc.total_pnl) : 0.0;

    // 30d streak
    int streak_pos = 0, streak_act = 0;
    for (int b = 0; b < n_buckets; ++b) {
        if (bucket_active[b]) {
            ++streak_act;
            if (bucket_pnl[b] > 0.0) ++streak_pos;
        }
    }

    const double no_sell_pct = (lb_no_sell_pct >= 0.0)
        ? lb_no_sell_pct
        : (acc.count_total > 0 ? 100.0 * acc.no_sell_cnt / acc.count_total : 100.0);
    const double redeem_pct = (lb_redeem_pct >= 0.0)
        ? lb_redeem_pct
        : (acc.count_total > 0 ? 100.0 * acc.redeem_cnt / acc.count_total : 100.0);
    const double open_loss_pct = (open_unrealized_pnl < 0.0 && acc.total_pnl > 1e-6)
        ? (100.0 * (-open_unrealized_pnl) / acc.total_pnl) : 0.0;

    // 4-Gate evaluation using FTLC `pmgate` compiled market spec
    const bool g1 = (n_ev >= spec.min_events) && (acc.total_cost >= 1500.0) && (acc.count_total >= 35);
    const bool g2 = (no_sell_pct >= spec.min_nosell_pct) && (redeem_pct >= 50.0);
    const bool g3 = (roi_pct >= spec.min_roi) && (edge_pct >= spec.min_edge) && (event_z >= spec.min_z);
    const bool g4 = (core_pct >= spec.min_core_pct) && (hedge_pct <= spec.max_hedge_pct) &&
                    (ex5_pct >= 10.0) && (open_loss_pct <= spec.max_open_loss_pct);

    const int mask = (g1 ? 1 : 0) | (g2 ? 2 : 0) | (g3 ? 4 : 0) | (g4 ? 8 : 0);
    const int passed = (g1 ? 1 : 0) + (g2 ? 1 : 0) + (g3 ? 1 : 0) + (g4 ? 1 : 0);

    // FTLC `pmgate` compiled branchless Alpha Score (0..100)
    const double alpha = pmgate::eval_alpha_score(
        market_id, event_z, edge_pct, roi_pct, ex5_pct, core_pct,
        hedge_pct, open_loss_pct, static_cast<double>(streak_pos),
        static_cast<double>(n_ev), no_sell_pct, acc.total_pnl
    );

    out->total_cost = acc.total_cost;
    out->total_pnl = acc.total_pnl;
    out->roi_pct = roi_pct;
    out->edge_pct = edge_pct;
    out->event_z = event_z;
    out->ex_top5_pnl = ex5_pnl;
    out->ex_top5_pct = ex5_pct;
    out->core_20_80_pct = core_pct;
    out->no_sell_pct = no_sell_pct;
    out->redeem_pct = redeem_pct;
    out->pnl_30d = acc.pnl_30d;
    out->roi_30d = (acc.cost_30d > 1e-6) ? (100.0 * acc.pnl_30d / acc.cost_30d) : 0.0;
    out->avg_size_30d = (acc.count_30d > 0) ? (acc.cost_30d / acc.count_30d) : 0.0;
    out->hedge_pct = hedge_pct;
    out->open_loss_pct = open_loss_pct;
    out->alpha_score = alpha;
    out->events_count = n_ev;
    out->events_30d = ev_30d;
    out->markets_count = acc.count_total;
    out->markets_30d = acc.count_30d;
    out->streak_30d = streak_pos;
    out->streak_total = streak_act;
    out->gates_passed = passed;
    out->gate_mask = mask;
}
