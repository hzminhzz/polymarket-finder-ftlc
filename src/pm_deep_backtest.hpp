#pragma once
// Institutional Tier-1 Local Engine:
//   Stage A: Chronological Event Tape (/v2/activity + REDEEMABLE_LOST)
//   Stage B: Entry DNA, Markout (+5m/+1h/+6h/+24h), Pyramid vs Martingale, & Event-Driven Copy-Lag Backtester
//   Stage C: Local Co-Timing (+/-15s) & Leader/Follower/Sybil Cluster Detector (/v2/trades?condition=...)
// Runs 100% locally inside pm_wallet_ftlc (.exe / Linux) over HTTP/2 Multiplex.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct DeepEvent {
    int64_t ts = 0;
    std::string type;     // TRADE, REDEEM, SPLIT, MERGE
    std::string side;     // BUY, SELL, or empty
    std::string cid;
    std::string token_id;
    std::string title;
    std::string tx_hash;
    double size = 0.0;
    double usdc = 0.0;
    double price = 0.0;
};

struct PricePt {
    int64_t ts = 0;
    double price = 0.0;
};

static double lookup_price_at(const std::vector<PricePt>& curve, int64_t target_ts, int64_t max_dist_sec) {
    if (curve.empty()) return -1.0;
    auto it = std::lower_bound(curve.begin(), curve.end(), target_ts,
        [](const PricePt& a, int64_t t) { return a.ts < t; });
    double best_p = -1.0;
    int64_t best_d = max_dist_sec + 1;
    if (it != curve.end()) {
        int64_t d = std::llabs(it->ts - target_ts);
        if (d < best_d) { best_d = d; best_p = it->price; }
    }
    if (it != curve.begin()) {
        auto prev = std::prev(it);
        int64_t d = std::llabs(prev->ts - target_ts);
        if (d < best_d) { best_d = d; best_p = prev->price; }
    }
    return best_p;
}

static void run_deep_analyze(
    const std::string& raw_addr,
    int lag_sec,
    double slip_bps,
    double copy_stake,
    Http2Reactor& http,
    TwoLayerCache& cache
) {
    auto t0 = std::chrono::steady_clock::now();
    const int64_t now_ts = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::string addr = raw_addr;
    for (char& c : addr) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);

    lag_sec = std::max(0, std::min(86400, lag_sec));
    slip_bps = std::max(0.0, std::min(1000.0, slip_bps));
    if (copy_stake <= 0.0) copy_stake = 100.0;

    // ==================== STAGE A: CHRONOLOGICAL EVENT TAPE + UNREDEEMED LOSSES ====================
    std::vector<DeepEvent> events;
    events.reserve(1500);
    std::string cursor;
    for (int pg = 0; pg < 3; ++pg) {
        std::string url = "https://data-api.polymarket.com/v2/activity?user=" + addr + "&limit=500";
        if (!cursor.empty()) url += "&cursor=" + http.url_encode(cursor);
        std::vector<std::shared_ptr<const std::string>> bodies;
        std::string ckey = "deep_act_p" + std::to_string(pg) + ":" + addr + ":" + (cursor.size() > 12 ? cursor.substr(0, 12) : cursor);
        http.batch_get_shared({url}, {ckey}, &cache, now_ts, 4, bodies);
        if (bodies.empty() || !bodies[0] || bodies[0]->empty()) break;
        int cnt = 0;
        std::string nc = jscan::parse_data_array(*bodies[0], [&](std::string_view b, size_t& p) {
            DeepEvent ev;
            while (p < b.size()) {
                jscan::skip_ws(b, p);
                if (p >= b.size() || b[p] == '}') { ++p; break; }
                if (b[p] == ',') { ++p; continue; }
                auto k = jscan::read_str(b, p);
                jscan::skip_ws(b, p);
                if (p < b.size() && b[p] == ':') ++p;
                jscan::skip_ws(b, p);
                switch (k.size()) {
                    case 4:
                        if (k == "type") { auto v = jscan::read_str(b, p); ev.type.assign(v.data(), v.size()); }
                        else if (k == "side") { auto v = jscan::read_str(b, p); ev.side.assign(v.data(), v.size()); }
                        else if (k == "size") ev.size = jscan::read_num(b, p);
                        else jscan::skip_val(b, p);
                        break;
                    case 5:
                        if (k == "price") ev.price = jscan::read_num(b, p);
                        else if (k == "asset") { auto v = jscan::read_str(b, p); ev.token_id.assign(v.data(), v.size()); }
                        else if (k == "title") { auto v = jscan::read_str(b, p); ev.title.assign(v.data(), v.size()); }
                        else jscan::skip_val(b, p);
                        break;
                    case 8:
                        if (k == "token_id") { auto v = jscan::read_str(b, p); ev.token_id.assign(v.data(), v.size()); }
                        else jscan::skip_val(b, p);
                        break;
                    case 9:
                        if (k == "timestamp") ev.ts = static_cast<int64_t>(jscan::read_num(b, p));
                        else if (k == "usdc_size") ev.usdc = jscan::read_num(b, p);
                        else jscan::skip_val(b, p);
                        break;
                    case 12:
                        if (k == "condition_id") { auto v = jscan::read_str(b, p); ev.cid.assign(v.data(), v.size()); }
                        else jscan::skip_val(b, p);
                        break;
                    case 16:
                        if (k == "transaction_hash") { auto v = jscan::read_str(b, p); ev.tx_hash.assign(v.data(), v.size()); }
                        else jscan::skip_val(b, p);
                        break;
                    default:
                        jscan::skip_val(b, p);
                        break;
                }
            }
            if (ev.price <= 0.0 && ev.size > 1e-6 && ev.usdc > 0.0) ev.price = ev.usdc / ev.size;
            if (ev.usdc <= 0.0 && ev.size > 0.0 && ev.price > 0.0) ev.usdc = ev.size * ev.price;
            if (ev.ts > 0) { events.push_back(std::move(ev)); ++cnt; }
        });
        if (cnt < 500 || nc.empty()) break;
        cursor = std::move(nc);
    }

    // Fetch REDEEMABLE_LOST + OPEN positions in parallel to expose ghost losses & live marks
    std::vector<std::string> pos_urls = {
        "https://data-api.polymarket.com/v2/positions?user=" + addr + "&status=REDEEMABLE_LOST&limit=200",
        "https://data-api.polymarket.com/v2/positions?user=" + addr + "&status=OPEN&limit=200"
    };
    std::vector<std::string> pos_keys = { "deep_rlost:" + addr, "deep_open:" + addr };
    std::vector<std::shared_ptr<const std::string>> pos_bodies;
    http.batch_get_shared(pos_urls, pos_keys, &cache, now_ts, 4, pos_bodies);

    double ghost_loss_usd = 0.0;
    int ghost_loss_cnt = 0;
    std::unordered_map<std::string, double> cur_token_px;
    if (pos_bodies.size() >= 1 && pos_bodies[0] && !pos_bodies[0]->empty()) {
        jscan::parse_data_array(*pos_bodies[0], [&](std::string_view b, size_t& p) {
            double cost = 0.0, sz = 0.0, ap = 0.0;
            std::string tok;
            while (p < b.size()) {
                jscan::skip_ws(b, p);
                if (p >= b.size() || b[p] == '}') { ++p; break; }
                if (b[p] == ',') { ++p; continue; }
                auto k = jscan::read_str(b, p);
                jscan::skip_ws(b, p);
                if (p < b.size() && b[p] == ':') ++p;
                jscan::skip_ws(b, p);
                if (k == "total_cost_usdc") cost = jscan::read_num(b, p);
                else if (k == "current_size" || k == "total_size") sz = jscan::read_num(b, p);
                else if (k == "avg_price") ap = jscan::read_num(b, p);
                else if (k == "token_id") tok = std::string(jscan::read_str(b, p));
                else jscan::skip_val(b, p);
            }
            double c = std::max(cost, sz * ap);
            if (c > 0.5) { ghost_loss_usd += c; ++ghost_loss_cnt; }
            if (!tok.empty()) cur_token_px[tok] = 0.0;
        });
    }
    if (pos_bodies.size() >= 2 && pos_bodies[1] && !pos_bodies[1]->empty()) {
        jscan::parse_data_array(*pos_bodies[1], [&](std::string_view b, size_t& p) {
            double cp = -1.0;
            std::string tok;
            while (p < b.size()) {
                jscan::skip_ws(b, p);
                if (p >= b.size() || b[p] == '}') { ++p; break; }
                if (b[p] == ',') { ++p; continue; }
                auto k = jscan::read_str(b, p);
                jscan::skip_ws(b, p);
                if (p < b.size() && b[p] == ':') ++p;
                jscan::skip_ws(b, p);
                if (k == "current_price") cp = jscan::read_num(b, p, -1.0);
                else if (k == "token_id") tok = std::string(jscan::read_str(b, p));
                else jscan::skip_val(b, p);
            }
            if (!tok.empty() && cp >= 0.0) cur_token_px[tok] = cp;
        });
    }

    // Sort chronologically (oldest -> newest) for zero-lookahead event-driven replay!
    std::sort(events.begin(), events.end(), [](const DeepEvent& a, const DeepEvent& b) {
        if (a.ts != b.ts) return a.ts < b.ts;
        return a.tx_hash < b.tx_hash;
    });

    // Rank top tokens & conditions by BUY notional for Stage B (prices-history) & Stage C (cluster trades)
    std::unordered_map<std::string, double> tok_vol, cid_vol;
    for (const auto& ev : events) {
        if (ev.type == "TRADE" && ev.side == "BUY") {
            if (!ev.token_id.empty()) tok_vol[ev.token_id] += ev.usdc;
            if (!ev.cid.empty()) cid_vol[ev.cid] += ev.usdc;
        }
    }
    std::vector<std::pair<double, std::string>> top_toks, top_cids;
    for (const auto& [k, v] : tok_vol) top_toks.emplace_back(v, k);
    for (const auto& [k, v] : cid_vol) top_cids.emplace_back(v, k);
    std::sort(top_toks.begin(), top_toks.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::sort(top_cids.begin(), top_cids.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    if (top_toks.size() > 20) top_toks.resize(20);
    if (top_cids.size() > 8) top_cids.resize(8);

    // ==================== STAGE B + C IN ONE PARALLEL HTTP/2 MULTIPLEX WAVE ====================
    std::vector<std::string> wave_urls, wave_keys;
    const size_t n_tok = top_toks.size();
    const size_t n_cid = top_cids.size();
    wave_urls.reserve(n_tok + n_cid);
    wave_keys.reserve(n_tok + n_cid);
    for (size_t i = 0; i < n_tok; ++i) {
        wave_urls.push_back("https://data-api.polymarket.com/v2/prices-history?token_id=" + top_toks[i].second + "&interval=1w");
        wave_keys.push_back("ph1w:" + top_toks[i].second);
    }
    for (size_t i = 0; i < n_cid; ++i) {
        wave_urls.push_back("https://data-api.polymarket.com/v2/trades?condition=" + top_cids[i].second + "&taker_only=false&limit=500");
        wave_keys.push_back("ctrd500:" + top_cids[i].second);
    }
    std::vector<std::shared_ptr<const std::string>> wave_bodies;
    http.batch_get_shared(wave_urls, wave_keys, &cache, now_ts, 24, wave_bodies);

    // Parse price curves in parallel across all cores!
    const size_t n_curves = std::min(n_tok, wave_bodies.size());
    std::vector<std::vector<PricePt>> curve_vec(n_curves);
    pm_pool().parallel_for(n_curves, [&](size_t i) {
        if (!wave_bodies[i] || wave_bodies[i]->empty()) return;
        auto& pts = curve_vec[i];
        pts.reserve(256);
        jscan::parse_data_array(*wave_bodies[i], [&](std::string_view b, size_t& p) {
            int64_t ts = 0;
            double px = -1.0;
            while (p < b.size()) {
                jscan::skip_ws(b, p);
                if (p >= b.size() || b[p] == '}') { ++p; break; }
                if (b[p] == ',') { ++p; continue; }
                auto k = jscan::read_str(b, p);
                jscan::skip_ws(b, p);
                if (p < b.size() && b[p] == ':') ++p;
                jscan::skip_ws(b, p);
                if (k == "t" || k == "timestamp") ts = static_cast<int64_t>(jscan::read_num(b, p));
                else if (k == "p" || k == "price") px = jscan::read_num(b, p, -1.0);
                else jscan::skip_val(b, p);
            }
            if (ts > 0 && px >= 0.0) pts.push_back({ts, px});
        });
        if (!pts.empty()) {
            std::sort(pts.begin(), pts.end(), [](const PricePt& a, const PricePt& b) { return a.ts < b.ts; });
        }
    });
    std::unordered_map<std::string, std::vector<PricePt>> curves;
    curves.reserve(n_curves * 2 + 4);
    for (size_t i = 0; i < n_curves; ++i) {
        if (!curve_vec[i].empty()) curves[top_toks[i].second] = std::move(curve_vec[i]);
    }

    // ==================== EVENT-DRIVEN LEDGER REPLAY & ENTRY DNA ====================
    struct InvSlot {
        double shares = 0.0;
        double cost_usd = 0.0;
        double last_buy_px = -1.0;
        int64_t first_buy_ts = 0;
        // Copy-sim slot (fixed stake scaled by user lag & slippage)
        double copy_shares = 0.0;
        double copy_cost = 0.0;
        double copy_5m_shares = 0.0;
        double copy_5m_cost = 0.0;
        double copy_1h_shares = 0.0;
        double copy_1h_cost = 0.0;
    };
    std::unordered_map<std::string, InvSlot> inv;

    int buys_cnt = 0, sells_cnt = 0, redeems_cnt = 0;
    int pyramid_up = 0, avg_down = 0;
    int hour_hist[24] = {};
    int bucket_cnt[5] = {}; // <20c, 20-40, 40-60, 60-80, >80c
    double bucket_mk1h_sum[5] = {};
    int bucket_mk1h_n[5] = {};

    double pre1h_sum = 0.0, pre24h_sum = 0.0;
    int pre1h_n = 0, pre24h_n = 0;
    double mk5m_sum = 0.0, mk1h_sum = 0.0, mk6h_sum = 0.0, mk24h_sum = 0.0;
    int mk5m_n = 0, mk1h_n = 0, mk6h_n = 0, mk24h_n = 0;
    double hold_sec_sum = 0.0;
    int hold_n = 0;
    std::vector<double> buy_stakes;

    double w_eq = 0.0, w_peak = 0.0, w_mdd = 0.0, w_cost_total = 0.0;
    double c_eq = 0.0, c_peak = 0.0, c_mdd = 0.0, c_cost_total = 0.0;
    double c5m_eq = 0.0, c1h_eq = 0.0;
    int c_wins = 0, c_losses = 0;
    double c_gross_win = 0.0, c_gross_loss = 0.0;
    std::vector<double> c_trade_rets;

    struct EqPt { int64_t ts; double w_eq; double c_eq; };
    std::vector<EqPt> eq_curve;
    struct LogRow {
        int64_t ts;
        std::string action;
        double price;
        double usdc;
        double mk1h_c;
        double copy_pnl;
        std::string title;
    };
    std::vector<LogRow> log_rows;

    const double slip_frac = slip_bps / 10000.0;

    for (const auto& ev : events) {
        const std::string key = !ev.token_id.empty() ? ev.token_id : ev.cid;
        auto& slot = inv[key];
        double mk1h_c = 0.0;
        double ev_copy_pnl = 0.0;

        if (ev.type == "TRADE" && ev.side == "BUY" && ev.price > 0.001 && ev.price < 0.999) {
            ++buys_cnt;
            buy_stakes.push_back(ev.usdc);
            int hr = static_cast<int>((ev.ts / 3600) % 24);
            if (hr >= 0 && hr < 24) ++hour_hist[hr];

            // Scaling DNA: Pyramid-Up vs Martingale/Average-Down
            if (slot.shares > 1e-4 && slot.last_buy_px > 0.0) {
                if (ev.price > slot.last_buy_px + 0.005) ++pyramid_up;
                else if (ev.price < slot.last_buy_px - 0.005) ++avg_down;
            }
            if (slot.first_buy_ts == 0) slot.first_buy_ts = ev.ts;
            slot.last_buy_px = ev.price;
            slot.shares += ev.size;
            slot.cost_usd += ev.usdc;
            w_cost_total += ev.usdc;

            int bidx = std::min(4, std::max(0, static_cast<int>(ev.price * 5.0)));
            ++bucket_cnt[bidx];

            // Lookup historical price curve for Entry DNA + Markout + Copy-Lag fill price!
            double fill_lag = ev.price;
            double fill_5m = ev.price;
            double fill_1h = ev.price;
            auto cit = curves.find(ev.token_id);
            if (cit != curves.end()) {
                const auto& cv = cit->second;
                double p_m1h = lookup_price_at(cv, ev.ts - 3600, 1800);
                double p_m24h = lookup_price_at(cv, ev.ts - 86400, 7200);
                double p_p5m = lookup_price_at(cv, ev.ts + 300, 600);
                double p_p1h = lookup_price_at(cv, ev.ts + 3600, 1800);
                double p_p6h = lookup_price_at(cv, ev.ts + 21600, 7200);
                double p_p24h = lookup_price_at(cv, ev.ts + 86400, 14400);
                if (p_m1h > 0.0) { pre1h_sum += (ev.price - p_m1h); ++pre1h_n; }
                if (p_m24h > 0.0) { pre24h_sum += (ev.price - p_m24h); ++pre24h_n; }
                if (p_p5m > 0.0) { mk5m_sum += (p_p5m - ev.price); ++mk5m_n; fill_5m = p_p5m; }
                if (p_p1h > 0.0) {
                    double m1 = p_p1h - ev.price;
                    mk1h_sum += m1; ++mk1h_n;
                    mk1h_c = m1 * 100.0;
                    bucket_mk1h_sum[bidx] += mk1h_c;
                    ++bucket_mk1h_n[bidx];
                    fill_1h = p_p1h;
                }
                if (p_p6h > 0.0) { mk6h_sum += (p_p6h - ev.price); ++mk6h_n; }
                if (p_p24h > 0.0) { mk24h_sum += (p_p24h - ev.price); ++mk24h_n; }
                if (lag_sec > 0) {
                    double pl = lookup_price_at(cv, ev.ts + lag_sec, std::max<int64_t>(600, lag_sec));
                    if (pl > 0.01 && pl < 0.99) fill_lag = pl;
                }
            }
            double exec_px = std::min(0.995, fill_lag + slip_frac);
            double exec_5m = std::min(0.995, fill_5m + slip_frac);
            double exec_1h = std::min(0.995, fill_1h + slip_frac);

            slot.copy_shares += copy_stake / exec_px;
            slot.copy_cost += copy_stake;
            c_cost_total += copy_stake;
            slot.copy_5m_shares += copy_stake / exec_5m;
            slot.copy_5m_cost += copy_stake;
            slot.copy_1h_shares += copy_stake / exec_1h;
            slot.copy_1h_cost += copy_stake;

            log_rows.push_back({ev.ts, "BUY", ev.price, ev.usdc, mk1h_c, 0.0, ev.title});
        } else if (ev.type == "TRADE" && ev.side == "SELL" && ev.size > 0.0) {
            ++sells_cnt;
            if (slot.first_buy_ts > 0 && ev.ts >= slot.first_buy_ts) {
                hold_sec_sum += static_cast<double>(ev.ts - slot.first_buy_ts);
                ++hold_n;
            }
            double frac = (slot.shares > 1e-6) ? std::min(1.0, ev.size / slot.shares) : 1.0;
            double w_cb = slot.cost_usd * frac;
            double w_pnl = ev.usdc - w_cb;
            slot.shares = std::max(0.0, slot.shares - ev.size);
            slot.cost_usd = std::max(0.0, slot.cost_usd - w_cb);
            w_eq += w_pnl;

            if (slot.copy_shares > 1e-6) {
                double exit_px = std::max(0.005, ev.price - slip_frac);
                double c_sh = slot.copy_shares * frac;
                double c_cb = slot.copy_cost * frac;
                ev_copy_pnl = c_sh * exit_px - c_cb;
                slot.copy_shares -= c_sh;
                slot.copy_cost -= c_cb;
                c_eq += ev_copy_pnl;
                c_trade_rets.push_back(c_cb > 1e-6 ? ev_copy_pnl / c_cb : 0.0);
                if (ev_copy_pnl >= 0.0) { ++c_wins; c_gross_win += ev_copy_pnl; }
                else { ++c_losses; c_gross_loss += -ev_copy_pnl; }

                double c5_sh = slot.copy_5m_shares * frac, c5_cb = slot.copy_5m_cost * frac;
                c5m_eq += c5_sh * exit_px - c5_cb;
                slot.copy_5m_shares -= c5_sh; slot.copy_5m_cost -= c5_cb;
                double c1_sh = slot.copy_1h_shares * frac, c1_cb = slot.copy_1h_cost * frac;
                c1h_eq += c1_sh * exit_px - c1_cb;
                slot.copy_1h_shares -= c1_sh; slot.copy_1h_cost -= c1_cb;
            }
            w_peak = std::max(w_peak, w_eq); w_mdd = std::max(w_mdd, w_peak - w_eq);
            c_peak = std::max(c_peak, c_eq); c_mdd = std::max(c_mdd, c_peak - c_eq);
            eq_curve.push_back({ev.ts, w_eq, c_eq});
            log_rows.push_back({ev.ts, "SELL", ev.price, ev.usdc, 0.0, ev_copy_pnl, ev.title});
        } else if (ev.type == "REDEEM") {
            ++redeems_cnt;
            if (slot.first_buy_ts > 0 && ev.ts >= slot.first_buy_ts) {
                hold_sec_sum += static_cast<double>(ev.ts - slot.first_buy_ts);
                ++hold_n;
            }
            double payout_per_share = (ev.size > 1e-6 && ev.usdc > 0.0) ? std::min(1.0, ev.usdc / ev.size) : 1.0;
            double w_pnl = ev.usdc - slot.cost_usd;
            slot.shares = 0.0; slot.cost_usd = 0.0;
            w_eq += w_pnl;

            if (slot.copy_shares > 1e-6) {
                ev_copy_pnl = slot.copy_shares * payout_per_share - slot.copy_cost;
                double cb = slot.copy_cost;
                slot.copy_shares = 0.0; slot.copy_cost = 0.0;
                c_eq += ev_copy_pnl;
                c_trade_rets.push_back(cb > 1e-6 ? ev_copy_pnl / cb : 0.0);
                if (ev_copy_pnl >= 0.0) { ++c_wins; c_gross_win += ev_copy_pnl; }
                else { ++c_losses; c_gross_loss += -ev_copy_pnl; }

                c5m_eq += slot.copy_5m_shares * payout_per_share - slot.copy_5m_cost;
                slot.copy_5m_shares = 0.0; slot.copy_5m_cost = 0.0;
                c1h_eq += slot.copy_1h_shares * payout_per_share - slot.copy_1h_cost;
                slot.copy_1h_shares = 0.0; slot.copy_1h_cost = 0.0;
            }
            w_peak = std::max(w_peak, w_eq); w_mdd = std::max(w_mdd, w_peak - w_eq);
            c_peak = std::max(c_peak, c_eq); c_mdd = std::max(c_mdd, c_peak - c_eq);
            eq_curve.push_back({ev.ts, w_eq, c_eq});
            log_rows.push_back({ev.ts, "REDEEM", payout_per_share, ev.usdc, 0.0, ev_copy_pnl, ev.title});
        }
    }

    // Mark remaining unredeemed inventory using live/REDEEMABLE_LOST prices so unredeemed losers aren't hidden!
    for (auto& [k, slot] : inv) {
        if (slot.copy_shares > 1e-6) {
            auto it = cur_token_px.find(k);
            double mp = (it != cur_token_px.end()) ? it->second : -1.0;
            if (mp >= 0.0) {
                double w_u = slot.shares * mp - slot.cost_usd;
                double c_u = slot.copy_shares * mp - slot.copy_cost;
                w_eq += w_u;
                c_eq += c_u;
                c5m_eq += slot.copy_5m_shares * mp - slot.copy_5m_cost;
                c1h_eq += slot.copy_1h_shares * mp - slot.copy_1h_cost;
                c_trade_rets.push_back(slot.copy_cost > 1e-6 ? c_u / slot.copy_cost : 0.0);
                if (c_u >= 0.0) { ++c_wins; c_gross_win += c_u; }
                else { ++c_losses; c_gross_loss += -c_u; }
                w_peak = std::max(w_peak, w_eq); w_mdd = std::max(w_mdd, w_peak - w_eq);
                c_peak = std::max(c_peak, c_eq); c_mdd = std::max(c_mdd, c_peak - c_eq);
                eq_curve.push_back({now_ts, w_eq, c_eq});
            }
        }
    }

    // Compute Sharpe & DNA stats
    double c_sharpe = 0.0;
    if (c_trade_rets.size() >= 3) {
        double mean = 0.0;
        for (double r : c_trade_rets) mean += r;
        mean /= static_cast<double>(c_trade_rets.size());
        double var = 0.0;
        for (double r : c_trade_rets) var += (r - mean) * (r - mean);
        double sd = std::sqrt(var / static_cast<double>(c_trade_rets.size() - 1));
        if (sd > 1e-6) c_sharpe = (mean / sd) * std::sqrt(static_cast<double>(c_trade_rets.size()));
    }
    const double win_rate = (c_wins + c_losses > 0) ? (100.0 * c_wins / static_cast<double>(c_wins + c_losses)) : 0.0;
    const double pf = (c_gross_loss > 1e-6) ? (c_gross_win / c_gross_loss) : (c_gross_win > 0.0 ? 9.99 : 0.0);
    const double pyr_pct = (pyramid_up + avg_down > 0) ? (100.0 * pyramid_up / static_cast<double>(pyramid_up + avg_down)) : 50.0;
    const double avg_hold_h = (hold_n > 0) ? (hold_sec_sum / static_cast<double>(hold_n) / 3600.0) : 0.0;
    int peak_utc = 0;
    for (int h = 1; h < 24; ++h) if (hour_hist[h] > hour_hist[peak_utc]) peak_utc = h;
    double med_stake = 0.0;
    if (!buy_stakes.empty()) {
        std::sort(buy_stakes.begin(), buy_stakes.end());
        med_stake = buy_stakes[buy_stakes.size() / 2];
    }

    const double pre1h_c = pre1h_n > 0 ? (pre1h_sum / pre1h_n * 100.0) : 0.0;
    const double pre24h_c = pre24h_n > 0 ? (pre24h_sum / pre24h_n * 100.0) : 0.0;
    const double mk5m_c = mk5m_n > 0 ? (mk5m_sum / mk5m_n * 100.0) : 0.0;
    const double mk1h_avg_c = mk1h_n > 0 ? (mk1h_sum / mk1h_n * 100.0) : 0.0;
    const double mk6h_c = mk6h_n > 0 ? (mk6h_sum / mk6h_n * 100.0) : 0.0;
    const double mk24h_c = mk24h_n > 0 ? (mk24h_sum / mk24h_n * 100.0) : 0.0;

    std::string style = "Balanced Value";
    if (bucket_cnt[4] > buys_cnt / 2) style = "Bond / High-Prob Arb (>80c)";
    else if (pre1h_n >= 3 && pre1h_c <= -2.0) style = "Dip Buyer / Mean-Reverter";
    else if (pre1h_n >= 3 && pre1h_c >= 2.0) style = "Momentum / News Sniper";
    else if (bucket_cnt[0] + bucket_cnt[1] > buys_cnt / 2) style = "Underdog / Tail Hunter (<40c)";

    // ==================== STAGE C: LOCAL CO-TIMING (+/-15s) & LEADER/FOLLOWER CLUSTERER ====================
    struct TargetFill { int64_t ts; std::string side; };
    std::unordered_map<std::string, std::vector<TargetFill>> target_by_cid;
    for (const auto& ev : events) {
        if (ev.type == "TRADE" && !ev.cid.empty()) {
            target_by_cid[ev.cid].push_back({ev.ts, ev.side});
        }
    }
    struct PeerStat {
        int co_fills = 0;
        int tight_2s = 0;
        double sum_dt = 0.0;
        std::unordered_set<std::string> cids;
        std::string name;
    };
    std::unordered_map<std::string, PeerStat> peers;

    for (size_t i = 0; i < n_cid && (n_tok + i) < wave_bodies.size(); ++i) {
        const std::string& cid = top_cids[i].second;
        const auto& bp = wave_bodies[n_tok + i];
        auto tit = target_by_cid.find(cid);
        if (!bp || bp->empty() || tit == target_by_cid.end()) continue;
        const std::string& body = *bp;
        const auto& tfills = tit->second;
        jscan::parse_data_array(body, [&](std::string_view b, size_t& p) {
            std::string pw, side, nm;
            int64_t ts = 0;
            while (p < b.size()) {
                jscan::skip_ws(b, p);
                if (p >= b.size() || b[p] == '}') { ++p; break; }
                if (b[p] == ',') { ++p; continue; }
                auto k = jscan::read_str(b, p);
                jscan::skip_ws(b, p);
                if (p < b.size() && b[p] == ':') ++p;
                jscan::skip_ws(b, p);
                if (k == "proxy_wallet") pw = std::string(jscan::read_str(b, p));
                else if (k == "side") side = std::string(jscan::read_str(b, p));
                else if (k == "name" || k == "pseudonym") {
                    auto v = jscan::read_str(b, p);
                    if (nm.empty() && !v.empty()) nm = std::string(v);
                } else if (k == "timestamp") ts = static_cast<int64_t>(jscan::read_num(b, p));
                else jscan::skip_val(b, p);
            }
            for (char& c : pw) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
            if (pw.empty() || pw == addr || ts <= 0) return;
            for (const auto& tf : tfills) {
                if (tf.side != side) continue;
                int64_t dt = ts - tf.ts; // >0 means peer traded AFTER target (target is LEADER)
                if (std::llabs(dt) <= 15) {
                    auto& ps = peers[pw];
                    ++ps.co_fills;
                    if (std::llabs(dt) <= 2) ++ps.tight_2s;
                    ps.sum_dt += static_cast<double>(dt);
                    ps.cids.insert(cid);
                    if (ps.name.empty() && !nm.empty()) ps.name = nm;
                    break;
                }
            }
        });
    }

    struct PeerOut { std::string addr, name, role; int co_fills, mkts; double avg_dt; };
    std::vector<PeerOut> cluster_peers;
    int followers_cnt = 0, leaders_cnt = 0, sybils_cnt = 0;
    for (const auto& [pw, ps] : peers) {
        if (ps.co_fills < 2) continue;
        double avg_dt = ps.sum_dt / static_cast<double>(ps.co_fills);
        std::string role = "CO_TRADER";
        if (ps.tight_2s >= 2 || std::fabs(avg_dt) <= 2.0) { role = "SYBIL_DESK"; ++sybils_cnt; }
        else if (avg_dt > 2.0) { role = "FOLLOWER"; ++followers_cnt; }
        else { role = "LEADER"; ++leaders_cnt; }
        cluster_peers.push_back({pw, ps.name.empty() ? pw.substr(0, 10) : ps.name, role, ps.co_fills, static_cast<int>(ps.cids.size()), avg_dt});
    }
    std::sort(cluster_peers.begin(), cluster_peers.end(), [](const PeerOut& a, const PeerOut& b) {
        if (a.co_fills != b.co_fills) return a.co_fills > b.co_fills;
        return a.mkts > b.mkts;
    });
    if (cluster_peers.size() > 20) cluster_peers.resize(20);

    std::string role_verdict = "INDEPENDENT";
    if (leaders_cnt > followers_cnt && leaders_cnt >= 1) role_verdict = "COPY_BOT / FOLLOWER";
    else if (followers_cnt >= 1) role_verdict = "ORIGINATOR / LEADER";
    else if (sybils_cnt >= 1) role_verdict = "MULTI_WALLET DESK";

    std::string creme_tier = "WATCHLIST";
    if (c_eq > 0.0 && mk1h_avg_c >= 0.0 && ghost_loss_usd < std::max(500.0, w_eq * 0.4) && role_verdict != "COPY_BOT / FOLLOWER") {
        creme_tier = (c_sharpe >= 1.5 && win_rate >= 55.0) ? "CRÈME TIER-S" : "CRÈME TIER-A";
    } else if (ghost_loss_usd > std::max(1000.0, w_eq * 0.5)) {
        creme_tier = "TRAP (GHOST LOSSES)";
    }

    // Downsample equity curve to max 50 points for crisp UI chart rendering
    std::vector<EqPt> eq_out;
    if (eq_curve.size() <= 50) eq_out = eq_curve;
    else {
        for (size_t i = 0; i < 50; ++i) {
            size_t idx = (i * (eq_curve.size() - 1)) / 49;
            eq_out.push_back(eq_curve[idx]);
        }
    }
    // Keep latest 40 trade log rows
    if (log_rows.size() > 40) {
        log_rows.erase(log_rows.begin(), log_rows.end() - 40);
    }

    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::ostringstream oss;
    oss << "{\"type\":\"deep_result\",\"addr\":\"" << json_esc(addr) << "\",\"elapsed\":" << elapsed
        << ",\"events_total\":" << events.size() << ",\"buys\":" << buys_cnt << ",\"sells\":" << sells_cnt << ",\"redeems\":" << redeems_cnt
        << ",\"creme_tier\":\"" << json_esc(creme_tier) << "\",\"style\":\"" << json_esc(style)
        << "\",\"role\":\"" << json_esc(role_verdict) << "\""
        << ",\"ghost_loss_usd\":" << ghost_loss_usd << ",\"ghost_loss_cnt\":" << ghost_loss_cnt
        << ",\"pre1h_c\":" << pre1h_c << ",\"pre24h_c\":" << pre24h_c
        << ",\"mk5m_c\":" << mk5m_c << ",\"mk1h_c\":" << mk1h_avg_c << ",\"mk6h_c\":" << mk6h_c << ",\"mk24h_c\":" << mk24h_c
        << ",\"pyramid_pct\":" << pyr_pct << ",\"pyramid_up\":" << pyramid_up << ",\"avg_down\":" << avg_down
        << ",\"peak_utc\":" << peak_utc << ",\"avg_hold_h\":" << avg_hold_h << ",\"med_stake\":" << med_stake
        << ",\"wallet_pnl\":" << w_eq << ",\"wallet_mdd\":" << w_mdd
        << ",\"copy_pnl\":" << c_eq << ",\"copy_mdd\":" << c_mdd
        << ",\"copy_roi\":" << (c_cost_total > 1e-6 ? (100.0 * c_eq / c_cost_total) : 0.0)
        << ",\"copy_sharpe\":" << c_sharpe << ",\"copy_winrate\":" << win_rate << ",\"copy_pf\":" << pf
        << ",\"copy_5m_pnl\":" << c5m_eq << ",\"copy_1h_pnl\":" << c1h_eq
        << ",\"lag_sec\":" << lag_sec << ",\"slip_bps\":" << slip_bps << ",\"copy_stake\":" << copy_stake
        << ",\"buckets\":[";
    for (int i = 0; i < 5; ++i) {
        if (i) oss << ",";
        oss << "{\"cnt\":" << bucket_cnt[i] << ",\"mk1h_c\":" << (bucket_mk1h_n[i] > 0 ? bucket_mk1h_sum[i] / bucket_mk1h_n[i] : 0.0) << "}";
    }
    oss << "],\"eq_curve\":[";
    for (size_t i = 0; i < eq_out.size(); ++i) {
        if (i) oss << ",";
        oss << "{\"ts\":" << eq_out[i].ts << ",\"w\":" << eq_out[i].w_eq << ",\"c\":" << eq_out[i].c_eq << "}";
    }
    oss << "],\"clusters\":[";
    for (size_t i = 0; i < cluster_peers.size(); ++i) {
        if (i) oss << ",";
        oss << "{\"addr\":\"" << json_esc(cluster_peers[i].addr) << "\",\"name\":\"" << json_esc(cluster_peers[i].name)
            << "\",\"role\":\"" << json_esc(cluster_peers[i].role) << "\",\"co_fills\":" << cluster_peers[i].co_fills
            << ",\"mkts\":" << cluster_peers[i].mkts << ",\"avg_dt\":" << cluster_peers[i].avg_dt << "}";
    }
    oss << "],\"logs\":[";
    for (size_t i = 0; i < log_rows.size(); ++i) {
        if (i) oss << ",";
        oss << "{\"ts\":" << log_rows[i].ts << ",\"act\":\"" << log_rows[i].action
            << "\",\"px\":" << log_rows[i].price << ",\"usdc\":" << log_rows[i].usdc
            << ",\"mk1h_c\":" << log_rows[i].mk1h_c << ",\"cpnl\":" << log_rows[i].copy_pnl
            << ",\"title\":\"" << json_esc(log_rows[i].title) << "\"}";
    }
    oss << "]}\n";
    std::string out = oss.str();
    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fflush(stdout);
}
