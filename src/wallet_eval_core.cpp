#include "wallet_types.hpp"

#include <cstdio>
#include <vector>

int main() {
    using namespace wf;
    const double em = calc_evt_max_z(1000);
    const double fw = calc_fwer_z(1000);
    const int64_t now_ts = 1798791317LL;

    std::vector<PositionRec64> pos;
    pos.reserve(40);
    for (int i = 0; i < 40; ++i) {
        PositionRec64 r{};
        r.event_hash   = static_cast<uint64_t>(i + 100);
        r.cond_hash    = static_cast<uint64_t>(i + 1000);
        r.true_cost    = 100.0 + (i % 5) * 10.0;
        r.total_pnl    = (i % 5 == 0) ? -30.0 : 75.0;
        r.avg_price    = 0.45 + (i % 5) * 0.05;
        r.first_ts     = now_ts - static_cast<int64_t>(i * 2 + 2) * 86400LL;
        r.last_ts      = r.first_ts + 12LL * 3600LL;
        r.buy_cnt      = 1;
        r.sell_cnt     = 0;
        r.outcome_code = 1;
        r.flags        = POS_FLAG_HOLD_EXPIRY;
        pos.push_back(r);
    }

    PresetConfig cfg{};
    const EvalMetrics m = evaluate_wallet(pos, cfg, true, em, true, now_ts);
    std::printf("emax_z=%.4f fwer=%.4f gates=%d events=%d roi=%.2f edge=%.2f z=%.3f ex5=%.1f core=%.1f\n",
                em, fw, m.gates, m.n_events, m.roi_pct, m.cap_edge_pct, m.z_score, m.ex_top5, m.core_pct);
    return (m.gates == 4 && m.n_events == 40) ? 0 : 1;
}
