#pragma once
// Portable C++23 compatibility layer for native Windows (MSVC 2022) builds of pm_wallet_ftlc.cpp.
// Mirrors the exact FTLC 0.6.1 compile-time plugin outputs from:
//   - config/engine.toml
//   - config/cache_schema.sql
//   - config/gates.pmgate
//   - soa::Vector<PosSoA>
//   - Windows Schannel HTTP/2 libcurl + sqlite3 + zlib + Windows system proxy detection.

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

#include <curl/curl.h>
#include <sqlite3.h>
#include <zlib.h>
#ifdef PM_USE_LIBDEFLATE
#include <libdeflate.h>
#endif
#ifdef PM_USE_MIMALLOC
#include <mimalloc-new-delete.h>
#endif

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#include <shellapi.h>
#endif

// ---- config/engine.toml mirror ----
struct EngineToml {
    std::string_view version;
    int max_concurrent_streams;
    int max_host_connections;
    int cache_ttl_sec;
    int connect_timeout_ms;
    int request_timeout_ms;
};

inline constexpr EngineToml ENGINE_CFG = {
    "12.3-ftlc-win-native",
    96,
    24,
    43200,
    5000,
    12000
};

// ---- config/cache_schema.sql mirror ----
namespace wallet_cache_v11 {
inline constexpr const char* sql_create =
    "CREATE TABLE IF NOT EXISTS wallet_cache_v11 ("
    "k TEXT PRIMARY KEY NOT NULL,"
    "ts INTEGER NOT NULL,"
    "data BLOB NOT NULL);";
}
namespace scan_runs_v11 {
inline constexpr const char* sql_create =
    "CREATE TABLE IF NOT EXISTS scan_runs_v11 ("
    "run_id INTEGER PRIMARY KEY NOT NULL,"
    "ts INTEGER NOT NULL,"
    "markets TEXT NOT NULL,"
    "elapsed_ms INTEGER NOT NULL,"
    "total_lb INTEGER NOT NULL,"
    "t3_audited INTEGER NOT NULL,"
    "candidates INTEGER NOT NULL);";
}

// ---- config/gates.pmgate mirror ----
namespace pmgate {
struct MarketSpec {
    const char* name;
    double min_pnl, min_pv, max_buy_age_d, min_nosell_pct;
    int max_30d_mkts, min_events;
    double min_roi, min_edge, min_z, min_core_pct, max_hedge_pct, max_open_loss_pct;
    bool mutually_exclusive;
};

inline constexpr int MARKET_COUNT = 10;
inline constexpr MarketSpec SPECS[MARKET_COUNT] = {
    {"WEATHER",   1000.0, 0.01, 7.0,  50.0, 600, 25, 5.0, 3.0, 2.0, 50.0, 10.0, 35.0, true},
    {"POLITICS",  2000.0, 0.01, 14.0, 45.0, 500, 20, 5.0, 3.0, 2.0, 40.0, 12.0, 35.0, true},
    {"SPORTS",    1500.0, 0.01, 7.0,  55.0, 900, 35, 4.0, 2.5, 2.0, 55.0, 15.0, 30.0, true},
    {"CRYPTO",    2000.0, 0.01, 7.0,  40.0, 800, 25, 5.0, 3.0, 2.0, 45.0, 15.0, 35.0, true},
    {"ECONOMICS", 1500.0, 0.01, 14.0, 50.0, 500, 20, 5.0, 3.0, 2.0, 45.0, 12.0, 35.0, true},
    {"FINANCE",   2000.0, 0.01, 14.0, 45.0, 600, 20, 5.0, 3.0, 2.0, 45.0, 12.0, 35.0, true},
    {"TECH",      1500.0, 0.01, 14.0, 45.0, 500, 20, 5.0, 3.0, 2.0, 45.0, 12.0, 35.0, true},
    {"CULTURE",   1000.0, 0.01, 14.0, 50.0, 600, 20, 5.0, 3.0, 2.0, 45.0, 12.0, 35.0, true},
    {"MENTIONS",  1000.0, 0.01, 14.0, 50.0, 600, 20, 5.0, 3.0, 2.0, 45.0, 12.0, 35.0, true},
    {"OVERALL",   2500.0, 0.01, 7.0,  45.0, 800, 30, 5.0, 3.0, 2.0, 45.0, 12.0, 35.0, false},
};

inline int market_id_from_name(std::string_view nm) noexcept {
    for (int i = 0; i < MARKET_COUNT; ++i) {
        if (nm == SPECS[i].name) return i;
    }
    return 0;
}

inline double eval_alpha_score(int mid, double z, double edge, double roi, double ex5_pct, double core_pct,
                               double hedge_pct, double open_loss_pct, double streak, double events,
                               double no_sell_pct, double pnl) noexcept {
    (void)events;
    auto clamp01 = [](double v) { return std::fmin(100.0, std::fmax(0.0, v)); };
    auto lg1p = [](double v) { return std::log1p(std::fmax(0.0, v)); };
    double s = 0.0;
    switch (mid) {
        case 0: // WEATHER
            s = clamp01(24.0*std::tanh(z/3.0) + 18.0*std::tanh(edge/12.0) + 16.0*std::tanh(roi/25.0) + 14.0*(ex5_pct/100.0) + 12.0*(core_pct/100.0) + 10.0*(streak/5.0) + 6.0*(no_sell_pct/100.0) - 0.6*hedge_pct - 0.4*open_loss_pct);
            break;
        case 1: // POLITICS
            s = clamp01(26.0*std::tanh(z/3.0) + 18.0*std::tanh(edge/10.0) + 16.0*std::tanh(roi/20.0) + 16.0*(ex5_pct/100.0) + 10.0*(core_pct/100.0) + 8.0*(streak/5.0) + 6.0*std::tanh(lg1p(pnl/1000.0)/4.0) - 0.5*hedge_pct - 0.4*open_loss_pct);
            break;
        case 2: // SPORTS
            s = clamp01(28.0*std::tanh(z/3.2) + 18.0*std::tanh(edge/8.0) + 16.0*std::tanh(roi/15.0) + 14.0*(ex5_pct/100.0) + 10.0*(core_pct/100.0) + 8.0*(streak/5.0) + 6.0*(no_sell_pct/100.0) - 0.5*hedge_pct - 0.4*open_loss_pct);
            break;
        case 3: // CRYPTO
            s = clamp01(25.0*std::tanh(z/3.0) + 18.0*std::tanh(edge/10.0) + 17.0*std::tanh(roi/20.0) + 16.0*(ex5_pct/100.0) + 10.0*(core_pct/100.0) + 8.0*(streak/5.0) + 6.0*std::tanh(lg1p(pnl/1000.0)/4.0) - 0.5*hedge_pct - 0.4*open_loss_pct);
            break;
        case 4: // ECONOMICS
            s = clamp01(26.0*std::tanh(z/3.0) + 20.0*std::tanh(edge/10.0) + 16.0*std::tanh(roi/20.0) + 14.0*(ex5_pct/100.0) + 10.0*(core_pct/100.0) + 8.0*(streak/5.0) + 6.0*(no_sell_pct/100.0) - 0.5*hedge_pct - 0.4*open_loss_pct);
            break;
        case 5: // FINANCE
            s = clamp01(26.0*std::tanh(z/3.0) + 18.0*std::tanh(edge/10.0) + 16.0*std::tanh(roi/20.0) + 16.0*(ex5_pct/100.0) + 10.0*(core_pct/100.0) + 8.0*(streak/5.0) + 6.0*std::tanh(lg1p(pnl/1000.0)/4.0) - 0.5*hedge_pct - 0.4*open_loss_pct);
            break;
        case 6: // TECH
            s = clamp01(25.0*std::tanh(z/3.0) + 18.0*std::tanh(edge/10.0) + 17.0*std::tanh(roi/20.0) + 16.0*(ex5_pct/100.0) + 10.0*(core_pct/100.0) + 8.0*(streak/5.0) + 6.0*(no_sell_pct/100.0) - 0.5*hedge_pct - 0.4*open_loss_pct);
            break;
        case 7: // CULTURE
        case 8: // MENTIONS
            s = clamp01(24.0*std::tanh(z/3.0) + 18.0*std::tanh(edge/12.0) + 16.0*std::tanh(roi/22.0) + 16.0*(ex5_pct/100.0) + 10.0*(core_pct/100.0) + 10.0*(streak/5.0) + 6.0*(no_sell_pct/100.0) - 0.5*hedge_pct - 0.4*open_loss_pct);
            break;
        case 9: // OVERALL
            s = clamp01(26.0*std::tanh(z/3.0) + 18.0*std::tanh(edge/10.0) + 16.0*std::tanh(roi/20.0) + 16.0*(ex5_pct/100.0) + 10.0*(core_pct/100.0) + 8.0*(streak/5.0) + 6.0*std::tanh(lg1p(pnl/1000.0)/4.0) - 0.5*hedge_pct - 0.4*open_loss_pct);
            break;
        default:
            s = 0.0;
            break;
    }
    return std::isfinite(s) ? clamp01(s) : 0.0;
}
} // namespace pmgate

// ---- SoA columnar PosSoA container (matches FTLC soa::Vector<PosSoA> API) ----
struct PosSoA {
    double cost;
    double pnl;
    double avg_price;
    uint64_t event_hash;
    int64_t ts;
    uint32_t flags;
};

namespace soa {
template <typename T>
struct Vector;

template <>
struct Vector<PosSoA> {
    std::vector<double> cost_;
    std::vector<double> pnl_;
    std::vector<double> avg_price_;
    std::vector<uint64_t> event_hash_;
    std::vector<int64_t> ts_;
    std::vector<uint32_t> flags_;

    void reserve(size_t n) {
        cost_.reserve(n);
        pnl_.reserve(n);
        avg_price_.reserve(n);
        event_hash_.reserve(n);
        ts_.reserve(n);
        flags_.reserve(n);
    }
    void push_back(const PosSoA& v) {
        cost_.push_back(v.cost);
        pnl_.push_back(v.pnl);
        avg_price_.push_back(v.avg_price);
        event_hash_.push_back(v.event_hash);
        ts_.push_back(v.ts);
        flags_.push_back(v.flags);
    }
    size_t size() const noexcept { return cost_.size(); }
    const std::vector<double>& cost() const noexcept { return cost_; }
    const std::vector<double>& pnl() const noexcept { return pnl_; }
    const std::vector<double>& avg_price() const noexcept { return avg_price_; }
    const std::vector<uint32_t>& flags() const noexcept { return flags_; }
};
} // namespace soa

// ---- Windows system proxy auto-detection (respects Clash / V2Ray / Windows IE proxy) ----
inline std::string detect_windows_system_proxy() {
#ifdef _WIN32
    if (std::getenv("HTTPS_PROXY") || std::getenv("https_proxy") ||
        std::getenv("HTTP_PROXY") || std::getenv("http_proxy")) {
        return {}; // libcurl already honors standard env vars
    }
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG cfg{};
    if (WinHttpGetIEProxyConfigForCurrentUser(&cfg)) {
        std::string out;
        if (cfg.lpszProxy) {
            int len = WideCharToMultiByte(CP_UTF8, 0, cfg.lpszProxy, -1, nullptr, 0, nullptr, nullptr);
            if (len > 1) {
                std::string raw(static_cast<size_t>(len - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, cfg.lpszProxy, -1, raw.data(), len, nullptr, nullptr);
                // Windows proxy string can be "127.0.0.1:7890" or "http=127.0.0.1:7890;https=127.0.0.1:7890"
                auto pos = raw.find("https=");
                if (pos != std::string::npos) {
                    size_t st = pos + 6;
                    size_t end = raw.find(';', st);
                    out = raw.substr(st, end == std::string::npos ? std::string::npos : end - st);
                } else {
                    auto hpos = raw.find("http=");
                    if (hpos != std::string::npos) {
                        size_t st = hpos + 5;
                        size_t end = raw.find(';', st);
                        out = raw.substr(st, end == std::string::npos ? std::string::npos : end - st);
                    } else if (raw.find('=') == std::string::npos) {
                        out = raw;
                    }
                }
            }
            GlobalFree(cfg.lpszProxy);
        }
        if (cfg.lpszAutoConfigUrl) GlobalFree(cfg.lpszAutoConfigUrl);
        if (cfg.lpszProxyBypass) GlobalFree(cfg.lpszProxyBypass);
        return out;
    }
#endif
    return {};
}
