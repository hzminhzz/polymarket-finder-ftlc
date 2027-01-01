#include "wallet_ftlc_abi.h"
#include <cstdio>
#include <cstring>
#include <vector>

int main() {
    PmFtlcEngineCfg cfg{};
    pm_ftlc_get_engine_cfg(&cfg);
    int n_mkts = pm_ftlc_market_count();
    const char* t1 = "Highest temperature in New York on January 15?";
    const char* t2 = "Will Bitcoin be above $120,000 on February 1?";
    const char* t3 = "Lakers vs. Celtics NBA Game 4";
    int c1 = pm_ftlc_classify_title(t1, std::strlen(t1));
    int c2 = pm_ftlc_classify_title(t2, std::strlen(t2));
    int c3 = pm_ftlc_classify_title(t3, std::strlen(t3));
    uint64_t h1 = pm_ftlc_event_cluster_hash(t1, std::strlen(t1), 0);
    uint64_t h2 = pm_ftlc_event_cluster_hash("Highest temperature in New York on January 15? (42-43F)", 55, 0);
    if (h1 != h2) return 2;

    std::vector<PmFtlcPosInput> pos;
    int64_t now = 1800000000LL;
    for (int i = 0; i < 48; ++i) {
        bool win = (i % 5 != 0);
        double cost = 100.0;
        double price = 0.55;
        double pnl = win ? 81.8 : -100.0;
        uint32_t flags = (win ? 1u : 0u) | 2u | (i < 16 ? 4u : 0u) | 8u;
        pos.push_back({cost, pnl, price, win ? 181.8 : 0.0, static_cast<uint64_t>(i + 1), now - static_cast<int64_t>(i) * 86400LL * 2, flags, 0});
    }
    PmFtlcEvalOut out{};
    pm_ftlc_eval_wallet_soa(0, pos.data(), pos.size(), now, 180, -50.0, 2.0, 95.0, 92.0, &out);
    std::printf("streams=%d mkts=%d cls=%d,%d,%d gates=%d ev=%d roi=%.2f edge=%.2f z=%.3f alpha=%.2f\n",
                cfg.max_concurrent_streams, n_mkts, c1, c2, c3,
                out.gates_passed, out.events_count, out.roi_pct, out.edge_pct, out.event_z, out.alpha_score);
    return 0;
}
