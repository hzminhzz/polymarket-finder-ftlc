#pragma once
#include <cstddef>
#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

struct PmFtlcEngineCfg {
    int max_concurrent_streams;
    int max_host_connections;
    int cache_ttl_sec;
    int connect_timeout_ms;
    int request_timeout_ms;
};

struct PmFtlcMarketSpec {
    const char* name;
    double min_pnl;
    double min_pv;
    double max_buy_age_d;
    double min_nosell_pct;
    int max_30d_mkts;
    int min_events;
    double min_roi;
    double min_edge;
    double min_z;
    double min_core_pct;
    double max_hedge_pct;
    double max_open_loss_pct;
    int mutually_exclusive;
};

struct PmFtlcPosInput {
    double cost;
    double pnl;
    double avg_price;
    double payout;
    uint64_t event_hash;
    int64_t ts;
    uint32_t flags; // bit0=win, bit1=core_20_80, bit2=in_30d, bit3=redeem_like, bit4=early_sell
    uint32_t market_tag;
};

struct PmFtlcEvalOut {
    double total_cost;
    double total_pnl;
    double roi_pct;
    double edge_pct;
    double event_z;
    double ex_top5_pnl;
    double ex_top5_pct;
    double core_20_80_pct;
    double no_sell_pct;
    double redeem_pct;
    double pnl_30d;
    double roi_30d;
    double avg_size_30d;
    double hedge_pct;
    double open_loss_pct;
    double alpha_score;
    int events_count;
    int events_30d;
    int markets_count;
    int markets_30d;
    int streak_30d;
    int streak_total;
    int gates_passed;
    int gate_mask; // bit0..bit3
};

void pm_ftlc_get_engine_cfg(PmFtlcEngineCfg* out);
const char* pm_ftlc_get_cache_ddl(void);
const char* pm_ftlc_get_runs_ddl(void);
int pm_ftlc_market_count(void);
int pm_ftlc_market_id(const char* name);
void pm_ftlc_get_market_spec(int mid, PmFtlcMarketSpec* out);

// Compile-time DFA regex market & event classifier (FTLC `re` plugin)
// Returns market_id (0=WEATHER,1=POLITICS,2=SPORTS,3=CRYPTO,4=ECONOMICS,5=FINANCE,6=TECH,7=CULTURE,8=MENTIONS,9=OVERALL)
int pm_ftlc_classify_title(const char* title, size_t len);
// Extracts a normalized event cluster hash using compile-time DFA regexes
uint64_t pm_ftlc_event_cluster_hash(const char* title, size_t len, int market_id);

// Statistical helpers
double pm_ftlc_emax_z(int n_trials);
double pm_ftlc_fwer_z(int n_trials, double alpha);

// SoA-vectorized + pmgate-compiled wallet evaluator
void pm_ftlc_eval_wallet_soa(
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
);

#ifdef __cplusplus
}
#endif
