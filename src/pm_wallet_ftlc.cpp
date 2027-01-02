#ifndef PM_PORTABLE_CXX
#include <dlfcn.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <immintrin.h>
#define PM_CPU_PAUSE() _mm_pause()
#elif defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
#define PM_CPU_PAUSE() __builtin_ia32_pause()
#else
#define PM_CPU_PAUSE() std::this_thread::yield()
#endif

// Persistent lock-free work-stealing thread pool (all physical cores, zero per-call allocs)
struct WorkerPool {
    using Trampoline = void(*)(void*, size_t);
    std::vector<std::thread> workers;
    std::condition_variable cv_work;
    std::condition_variable cv_done;
    Trampoline cur_fn = nullptr;
    void* cur_ctx = nullptr;
    size_t cur_n = 0;
    std::atomic<size_t> next_idx{0};
    std::atomic<size_t> generation{0};
    std::atomic<size_t> active_workers{0};
    std::mutex mtx;
    std::atomic<bool> stop{false};

    explicit WorkerPool(unsigned hw = 0) {
        if (hw == 0) hw = std::thread::hardware_concurrency();
        if (hw < 1) hw = 1;
        if (hw > 16) hw = 16;
        const unsigned n_bg = (hw > 1) ? (hw - 1) : 0;
        workers.reserve(n_bg);
        for (unsigned i = 0; i < n_bg; ++i) {
            workers.emplace_back([this]() { worker_loop(); });
        }
    }

    ~WorkerPool() {
        {
            std::lock_guard<std::mutex> lk(mtx);
            stop.store(true, std::memory_order_release);
        }
        cv_work.notify_all();
        for (auto& t : workers) {
            if (t.joinable()) t.join();
        }
    }

    void worker_loop() {
        size_t my_gen = 0;
        for (;;) {
            // Brief spin (~20us) to catch back-to-back Stage 2/3/4 waves without kernel futex latency
            int spin = 0;
            while (generation.load(std::memory_order_acquire) == my_gen && !stop.load(std::memory_order_relaxed) && spin < 2000) {
                ++spin;
                PM_CPU_PAUSE();
            }
            if (generation.load(std::memory_order_acquire) == my_gen && !stop.load(std::memory_order_relaxed)) {
                std::unique_lock<std::mutex> lk(mtx);
                cv_work.wait(lk, [&]() { return stop.load(std::memory_order_relaxed) || generation.load(std::memory_order_acquire) != my_gen; });
            }
            if (stop.load(std::memory_order_relaxed)) return;
            my_gen = generation.load(std::memory_order_acquire);
            Trampoline fn = cur_fn;
            void* ctx = cur_ctx;
            size_t n = cur_n;
            for (;;) {
                size_t i = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (i >= n) break;
                fn(ctx, i);
            }
            if (active_workers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lk(mtx);
                cv_done.notify_one();
            }
        }
    }

    template <class Fn>
    void parallel_for(size_t n, Fn&& fn) {
        if (n == 0) return;
        if (n == 1 || workers.empty()) {
            for (size_t i = 0; i < n; ++i) fn(i);
            return;
        }
        auto tramp = [](void* p, size_t idx) { (*static_cast<Fn*>(p))(idx); };
        {
            std::lock_guard<std::mutex> lk(mtx);
            cur_fn = tramp;
            cur_ctx = &fn;
            cur_n = n;
            next_idx.store(0, std::memory_order_relaxed);
            active_workers.store(workers.size(), std::memory_order_release);
            generation.fetch_add(1, std::memory_order_release);
        }
        cv_work.notify_all();
        for (;;) {
            size_t i = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (i >= n) break;
            fn(i);
        }
        int spin = 0;
        while (active_workers.load(std::memory_order_acquire) != 0 && spin < 4000) {
            ++spin;
            PM_CPU_PAUSE();
        }
        if (active_workers.load(std::memory_order_acquire) != 0) {
            std::unique_lock<std::mutex> lk(mtx);
            cv_done.wait(lk, [&]() { return active_workers.load(std::memory_order_acquire) == 0; });
        }
    }
};

static inline WorkerPool& pm_pool() {
    static WorkerPool pool;
    return pool;
}

#ifdef PM_PORTABLE_CXX
#include "pm_win_compat.hpp"
#define PM_NOINLINE
#define PM_TIGHT_ATTR
#define PM_CB(fn) (fn)
#else
#define PM_NOINLINE __attribute__((noinline))
#define PM_TIGHT_ATTR [[layout::tight]]
#define PM_CB(fn) __builtin_ftl_callback(fn)
#endif

// ============================================================================
// 1. FTLC 0.6.1 6-PLUGIN COMPILE-TIME CORE (toml, sql, pmgate, layout, soa, re)
// ============================================================================

#ifndef PM_PORTABLE_CXX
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

__import("../config/cache_schema.sql");
__import("../config/gates.pmgate");

struct [[soa::layout]] PosSoA {
    double cost;
    double pnl;
    double avg_price;
    uint64_t event_hash;
    int64_t ts;
    uint32_t flags; // bit0=win, bit1=core_20_80, bit2=in_30d, bit3=redeem, bit4=early_sell
};
#endif

struct PM_TIGHT_ATTR HotSoAAccum {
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

PM_NOINLINE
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

static inline double calc_emax_z(int n_trials) noexcept {
    if (n_trials <= 1) return 0.0;
    static constexpr double EM = 0.5772156649015329;
    static constexpr double E1 = 2.7182818284590452;
    const double n = static_cast<double>(n_trials);
    return (1.0 - EM) * acklam_norm_inv_cdf(1.0 - 1.0 / n) + EM * acklam_norm_inv_cdf(1.0 - 1.0 / (n * E1));
}

static inline double calc_fwer_z(int n_trials, double alpha = 0.05) noexcept {
    if (n_trials <= 1) return 1.959963984540054;
    return acklam_norm_inv_cdf(1.0 - alpha / (2.0 * static_cast<double>(n_trials)));
}

static inline uint64_t fnv1a_sv(std::string_view sv) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : sv) {
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + 32);
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

#ifndef PM_PORTABLE_CXX
#include "pm_ftlc_dfa.hpp"
#else
static int classify_title_dfa(std::string_view title) {
    if (title.empty()) return 9;
    char buf[512];
    const size_t n = title.size() < 508 ? title.size() : 508;
    buf[0] = ' ';
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(title[i]);
        buf[i + 1] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : static_cast<char>(c);
    }
    buf[n + 1] = ' ';
    std::string_view sv(buf, n + 2);

    static const std::regex r_weather("(highest|lowest) temp|temperature|rainfall|precipitation|snowfall|hurricane|tornado|weather|celsius|fahrenheit|\xc2\xb0[cf]");
    static const std::regex r_crypto("[^a-z](btc|bitcoin|eth|ethereum|sol|solana|xrp|doge|crypto|coinbase|binance|memecoin|fdv|airdrop|token)[^a-z]");
    static const std::regex r_sports("[^a-z](nba|nfl|nhl|mlb|ufc|epl|premier league|champions league|la liga|serie a|ncaa|f1|grand prix|super bowl|world cup|vs\\.?)[^a-z]");
    static const std::regex r_econ("[^a-z](fomc|fed|federal reserve|cpi|inflation|gdp|recession|unemployment|payroll|rate cut|rate hike|interest rate|bps)[^a-z]");
    static const std::regex r_fin("[^a-z](s&p|nasdaq|dow jones|nvda|nvidia|tsla|tesla|aapl|apple|msft|amzn|googl|meta|earnings|ipo|stock|treasury|yield|oil|gold)[^a-z]");
    static const std::regex r_tech("[^a-z](openai|chatgpt|claude|anthropic|gemini|gpt-|llm|spacex|starship|ai model|apple vision|tiktok|x\\.com|elon musk)[^a-z]");
    static const std::regex r_pol("[^a-z](trump|biden|harris|election|president|senate|congress|house of rep|governor|prime minister|tariff|nato|ceasefire|ukraine|israel|iran|china)[^a-z]");
    static const std::regex r_ment("[^a-z](say|mention|tweet|speech|press conference|interview)[^a-z]");
    static const std::regex r_cult("[^a-z](oscar|grammy|emmy|box office|netflix|spotify|movie|album|billboard|gta|taylor swift|mrbeast)[^a-z]");
    if (std::regex_search(sv.begin(), sv.end(), r_weather)) return 0;
    if (std::regex_search(sv.begin(), sv.end(), r_crypto)) return 3;
    if (std::regex_search(sv.begin(), sv.end(), r_sports)) return 2;
    if (std::regex_search(sv.begin(), sv.end(), r_econ)) return 4;
    if (std::regex_search(sv.begin(), sv.end(), r_fin)) return 5;
    if (std::regex_search(sv.begin(), sv.end(), r_tech)) return 6;
    if (std::regex_search(sv.begin(), sv.end(), r_pol)) return 1;
    if (std::regex_search(sv.begin(), sv.end(), r_ment)) return 8;
    if (std::regex_search(sv.begin(), sv.end(), r_cult)) return 7;
    return 9;
}

static uint64_t event_cluster_hash_dfa(std::string_view event_slug, std::string_view title, int market_id) {
    if (!event_slug.empty()) return fnv1a_sv(event_slug);
    if (title.empty()) return 0;
    char buf[512];
    const size_t n = title.size() < 510 ? title.size() : 510;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(title[i]);
        buf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : static_cast<char>(c);
    }
    std::string_view sv(buf, n);
    if (market_id == 0) {
        static const std::regex rw("in ([a-z .'-]+) on ([a-z]+ \\d{1,2})");
        std::match_results<std::string_view::const_iterator> m;
        if (std::regex_search(sv.begin(), sv.end(), m, rw)) {
            std::string key = m[1].str() + "|" + m[2].str();
            return fnv1a_sv(key);
        }
    } else if (market_id == 3) {
        static const std::regex rc("(bitcoin|btc|ethereum|eth|solana|sol|xrp|doge).*(on |by )([a-z]+ \\d{1,2})");
        std::match_results<std::string_view::const_iterator> m;
        if (std::regex_search(sv.begin(), sv.end(), m, rc)) {
            std::string key = m[1].str() + "|" + m[3].str();
            return fnv1a_sv(key);
        }
    }
    return fnv1a_sv(sv);
}
#endif

// ============================================================================
// 2. DLOPEN WRAPPERS (FTLC) OR DIRECT LINKED WRAPPERS (NATIVE WINDOWS MSVC)
// ============================================================================

struct CurlMsg {
    int msg; // CURLMSG_DONE = 1
    void* easy_handle;
    union { void* whatever; int result; } data;
};

#ifdef PM_PORTABLE_CXX
struct DynLibs {
    std::string win_proxy;

    bool init() {
        curl_global_init(CURL_GLOBAL_ALL);
        win_proxy = detect_windows_system_proxy();
        return true;
    }

    static void* curl_multi_init() { return ::curl_multi_init(); }
    static int curl_multi_cleanup(void* m) { return ::curl_multi_cleanup(static_cast<CURLM*>(m)); }
    static int curl_multi_setopt_long(void* m, int opt, long v) {
        return ::curl_multi_setopt(static_cast<CURLM*>(m), static_cast<CURLMoption>(opt), v);
    }
    static int curl_multi_add_handle(void* m, void* h) { return ::curl_multi_add_handle(static_cast<CURLM*>(m), static_cast<CURL*>(h)); }
    static int curl_multi_remove_handle(void* m, void* h) { return ::curl_multi_remove_handle(static_cast<CURLM*>(m), static_cast<CURL*>(h)); }
    static int curl_multi_perform(void* m, int* r) { return ::curl_multi_perform(static_cast<CURLM*>(m), r); }
    static int curl_multi_poll(void* m, void* fds, unsigned int nfds, int tmo, int* numfds) {
        return ::curl_multi_poll(static_cast<CURLM*>(m), static_cast<struct curl_waitfd*>(fds), nfds, tmo, numfds);
    }
    static CurlMsg* curl_multi_info_read(void* m, int* left) {
        return reinterpret_cast<CurlMsg*>(::curl_multi_info_read(static_cast<CURLM*>(m), left));
    }
    static void* curl_easy_init() { return ::curl_easy_init(); }
    static void curl_easy_cleanup(void* h) { ::curl_easy_cleanup(static_cast<CURL*>(h)); }
    static int curl_easy_setopt_ptr(void* h, int opt, const void* p) {
        return ::curl_easy_setopt(static_cast<CURL*>(h), static_cast<CURLoption>(opt), p);
    }
    static int curl_easy_setopt_long(void* h, int opt, long v) {
        return ::curl_easy_setopt(static_cast<CURL*>(h), static_cast<CURLoption>(opt), v);
    }
    static int curl_easy_getinfo_ptr(void* h, int info, void* out) {
        return ::curl_easy_getinfo(static_cast<CURL*>(h), static_cast<CURLINFO>(info), out);
    }
    static char* curl_easy_escape(void* h, const char* s, int len) { return ::curl_easy_escape(static_cast<CURL*>(h), s, len); }
    static void curl_free(void* p) { ::curl_free(p); }
    static void* curl_slist_append(void* list, const char* s) { return ::curl_slist_append(static_cast<struct curl_slist*>(list), s); }
    static void curl_slist_free_all(void* list) { ::curl_slist_free_all(static_cast<struct curl_slist*>(list)); }

    static int sqlite3_open(const char* p, void** db) { return ::sqlite3_open(p, reinterpret_cast<::sqlite3**>(db)); }
    static int sqlite3_close(void* db) { return ::sqlite3_close(static_cast<::sqlite3*>(db)); }
    static int sqlite3_exec(void* db, const char* sql, void* cb, void* arg, char** err) {
        return ::sqlite3_exec(static_cast<::sqlite3*>(db), sql, reinterpret_cast<int(*)(void*,int,char**,char**)>(cb), arg, err);
    }
    static int sqlite3_prepare_v2(void* db, const char* sql, int n, void** stmt, const char** tail) {
        return ::sqlite3_prepare_v2(static_cast<::sqlite3*>(db), sql, n, reinterpret_cast<::sqlite3_stmt**>(stmt), tail);
    }
    static int sqlite3_bind_text(void* stmt, int i, const char* t, int n, void(*d)(void*)) {
        return ::sqlite3_bind_text(static_cast<::sqlite3_stmt*>(stmt), i, t, n, d);
    }
    static int sqlite3_bind_int64(void* stmt, int i, int64_t v) { return ::sqlite3_bind_int64(static_cast<::sqlite3_stmt*>(stmt), i, v); }
    static int sqlite3_bind_blob(void* stmt, int i, const void* b, int n, void(*d)(void*)) {
        return ::sqlite3_bind_blob(static_cast<::sqlite3_stmt*>(stmt), i, b, n, d);
    }
    static int sqlite3_step(void* stmt) { return ::sqlite3_step(static_cast<::sqlite3_stmt*>(stmt)); }
    static int sqlite3_reset(void* stmt) { return ::sqlite3_reset(static_cast<::sqlite3_stmt*>(stmt)); }
    static int sqlite3_clear_bindings(void* stmt) { return ::sqlite3_clear_bindings(static_cast<::sqlite3_stmt*>(stmt)); }
    static int sqlite3_finalize(void* stmt) { return ::sqlite3_finalize(static_cast<::sqlite3_stmt*>(stmt)); }
    static int64_t sqlite3_column_int64(void* stmt, int i) { return ::sqlite3_column_int64(static_cast<::sqlite3_stmt*>(stmt), i); }
    static const void* sqlite3_column_blob(void* stmt, int i) { return ::sqlite3_column_blob(static_cast<::sqlite3_stmt*>(stmt), i); }
    static int sqlite3_column_bytes(void* stmt, int i) { return ::sqlite3_column_bytes(static_cast<::sqlite3_stmt*>(stmt), i); }

    static unsigned long compressBound(unsigned long n) { return ::compressBound(n); }
    static int compress2(unsigned char* dst, unsigned long* dst_len, const unsigned char* src, unsigned long src_len, int lvl) {
        return ::compress2(dst, dst_len, src, src_len, lvl);
    }
    static int uncompress(unsigned char* dst, unsigned long* dst_len, const unsigned char* src, unsigned long src_len) {
        return ::uncompress(dst, dst_len, src, src_len);
    }
    static size_t zlib_compress_bound(size_t n) {
#ifdef PM_USE_LIBDEFLATE
        return libdeflate_zlib_compress_bound(nullptr, n);
#else
        return static_cast<size_t>(::compressBound(static_cast<unsigned long>(n)));
#endif
    }
    static bool zlib_compress(unsigned char* dst, size_t dst_cap, const unsigned char* src, size_t src_len, int lvl, size_t* actual_out) {
#ifdef PM_USE_LIBDEFLATE
        (void)lvl;
        struct TlsComp {
            libdeflate_compressor* c = nullptr;
            TlsComp() { c = libdeflate_alloc_compressor(1); }
            ~TlsComp() { if (c) libdeflate_free_compressor(c); }
        };
        thread_local TlsComp tc;
        if (tc.c) {
            size_t sz = libdeflate_zlib_compress(tc.c, src, src_len, dst, dst_cap);
            if (sz > 0) { *actual_out = sz; return true; }
        }
#endif
        unsigned long out_len = static_cast<unsigned long>(dst_cap);
        if (::compress2(dst, &out_len, src, static_cast<unsigned long>(src_len), lvl) == 0) {
            *actual_out = static_cast<size_t>(out_len);
            return true;
        }
        return false;
    }
    static bool zlib_uncompress(unsigned char* dst, size_t dst_cap, const unsigned char* src, size_t src_len, size_t* actual_out) {
#ifdef PM_USE_LIBDEFLATE
        struct TlsDecomp {
            libdeflate_decompressor* d = nullptr;
            TlsDecomp() { d = libdeflate_alloc_decompressor(); }
            ~TlsDecomp() { if (d) libdeflate_free_decompressor(d); }
        };
        thread_local TlsDecomp td;
        if (td.d) {
            size_t actual = 0;
            if (libdeflate_zlib_decompress(td.d, src, src_len, dst, dst_cap, &actual) == LIBDEFLATE_SUCCESS) {
                *actual_out = actual;
                return true;
            }
        }
#endif
        unsigned long out_len = static_cast<unsigned long>(dst_cap);
        if (::uncompress(dst, &out_len, src, static_cast<unsigned long>(src_len)) == 0) {
            *actual_out = static_cast<size_t>(out_len);
            return true;
        }
        return false;
    }
};
#else
struct DynLibs {
    std::string win_proxy;
    void* lcurl = nullptr;
    void* lsql = nullptr;
    void* lz = nullptr;

    // libcurl
    int (*curl_global_init)(long) = nullptr;
    void* (*curl_multi_init)() = nullptr;
    int (*curl_multi_cleanup)(void*) = nullptr;
    int (*curl_multi_setopt)(void*, int, ...) = nullptr;
    int (*curl_multi_add_handle)(void*, void*) = nullptr;
    int (*curl_multi_remove_handle)(void*, void*) = nullptr;
    int (*curl_multi_perform)(void*, int*) = nullptr;
    int (*curl_multi_poll)(void*, void*, unsigned int, int, int*) = nullptr;
    CurlMsg* (*curl_multi_info_read)(void*, int*) = nullptr;
    void* (*curl_easy_init)() = nullptr;
    void (*curl_easy_cleanup)(void*) = nullptr;
    int (*curl_easy_setopt)(void*, int, ...) = nullptr;
    int (*curl_easy_getinfo)(void*, int, ...) = nullptr;
    char* (*curl_easy_escape)(void*, const char*, int) = nullptr;
    void (*curl_free)(void*) = nullptr;
    void* (*curl_slist_append)(void*, const char*) = nullptr;
    void (*curl_slist_free_all)(void*) = nullptr;

    int curl_multi_setopt_long(void* m, int opt, long v) { return curl_multi_setopt(m, opt, v); }
    int curl_easy_setopt_ptr(void* h, int opt, const void* p) { return curl_easy_setopt(h, opt, p); }
    int curl_easy_setopt_long(void* h, int opt, long v) { return curl_easy_setopt(h, opt, v); }
    int curl_easy_getinfo_ptr(void* h, int info, void* out) { return curl_easy_getinfo(h, info, out); }

    // libsqlite3
    int (*sqlite3_open)(const char*, void**) = nullptr;
    int (*sqlite3_close)(void*) = nullptr;
    int (*sqlite3_exec)(void*, const char*, void*, void*, char**) = nullptr;
    int (*sqlite3_prepare_v2)(void*, const char*, int, void**, const char**) = nullptr;
    int (*sqlite3_bind_text)(void*, int, const char*, int, void(*)(void*)) = nullptr;
    int (*sqlite3_bind_int64)(void*, int, int64_t) = nullptr;
    int (*sqlite3_bind_blob)(void*, int, const void*, int, void(*)(void*)) = nullptr;
    int (*sqlite3_step)(void*) = nullptr;
    int (*sqlite3_reset)(void*) = nullptr;
    int (*sqlite3_clear_bindings)(void*) = nullptr;
    int (*sqlite3_finalize)(void*) = nullptr;
    int64_t (*sqlite3_column_int64)(void*, int) = nullptr;
    const void* (*sqlite3_column_blob)(void*, int) = nullptr;
    int (*sqlite3_column_bytes)(void*, int) = nullptr;

    // libz + optional SIMD libdeflate (3.5-4.5x faster RFC1950 zlib inflate/deflate)
    void* ldef = nullptr;
    unsigned long (*compressBound)(unsigned long) = nullptr;
    int (*compress2)(unsigned char*, unsigned long*, const unsigned char*, unsigned long, int) = nullptr;
    int (*uncompress)(unsigned char*, unsigned long*, const unsigned char*, unsigned long) = nullptr;
    void* (*ld_alloc_decomp)() = nullptr;
    void (*ld_free_decomp)(void*) = nullptr;
    int (*ld_zlib_decomp)(void*, const void*, size_t, void*, size_t, size_t*) = nullptr;
    void* (*ld_alloc_comp)(int) = nullptr;
    void (*ld_free_comp)(void*) = nullptr;
    size_t (*ld_zlib_comp)(void*, const void*, size_t, void*, size_t) = nullptr;
    size_t (*ld_zlib_bound)(void*, size_t) = nullptr;

    size_t zlib_compress_bound(size_t n) const {
        if (ld_zlib_bound) return ld_zlib_bound(nullptr, n);
        return static_cast<size_t>(compressBound(static_cast<unsigned long>(n)));
    }
    bool zlib_compress(unsigned char* dst, size_t dst_cap, const unsigned char* src, size_t src_len, int lvl, size_t* actual_out) const {
        if (ld_alloc_comp && ld_zlib_comp && ld_free_comp) {
            struct TlsComp {
                void* c = nullptr;
                void (*free_fn)(void*) = nullptr;
                TlsComp(void* (*alloc_fn)(int), void (*ff)(void*)) : free_fn(ff) { c = alloc_fn(1); }
                ~TlsComp() { if (c && free_fn) free_fn(c); }
            };
            thread_local TlsComp tc(ld_alloc_comp, ld_free_comp);
            if (tc.c) {
                size_t sz = ld_zlib_comp(tc.c, src, src_len, dst, dst_cap);
                if (sz > 0) { *actual_out = sz; return true; }
            }
        }
        unsigned long out_len = static_cast<unsigned long>(dst_cap);
        if (compress2(dst, &out_len, src, static_cast<unsigned long>(src_len), lvl) == 0) {
            *actual_out = static_cast<size_t>(out_len);
            return true;
        }
        return false;
    }
    bool zlib_uncompress(unsigned char* dst, size_t dst_cap, const unsigned char* src, size_t src_len, size_t* actual_out) const {
        if (ld_alloc_decomp && ld_zlib_decomp && ld_free_decomp) {
            struct TlsDecomp {
                void* d = nullptr;
                void (*free_fn)(void*) = nullptr;
                TlsDecomp(void* (*alloc_fn)(), void (*ff)(void*)) : free_fn(ff) { d = alloc_fn(); }
                ~TlsDecomp() { if (d && free_fn) free_fn(d); }
            };
            thread_local TlsDecomp td(ld_alloc_decomp, ld_free_decomp);
            if (td.d) {
                size_t actual = 0;
                if (ld_zlib_decomp(td.d, src, src_len, dst, dst_cap, &actual) == 0) {
                    *actual_out = actual;
                    return true;
                }
            }
        }
        unsigned long out_len = static_cast<unsigned long>(dst_cap);
        if (uncompress(dst, &out_len, src, static_cast<unsigned long>(src_len)) == 0) {
            *actual_out = static_cast<size_t>(out_len);
            return true;
        }
        return false;
    }

    bool init() {
        lcurl = dlopen("libcurl.so.4", RTLD_NOW);
        if (!lcurl) lcurl = dlopen("libcurl-x64.dll", RTLD_NOW);
        if (!lcurl) lcurl = dlopen("libcurl.dll", RTLD_NOW);
        lsql = dlopen("libsqlite3.so.0", RTLD_NOW);
        if (!lsql) lsql = dlopen("sqlite3.dll", RTLD_NOW);
        lz = dlopen("libz.so.1", RTLD_NOW);
        if (!lz) lz = dlopen("zlib1.dll", RTLD_NOW);
        if (!lcurl || !lsql || !lz) return false;
#define LOAD(lib, sym) sym = reinterpret_cast<decltype(sym)>(dlsym(lib, #sym)); if (!sym) return false
        LOAD(lcurl, curl_global_init);
        LOAD(lcurl, curl_multi_init);
        LOAD(lcurl, curl_multi_cleanup);
        LOAD(lcurl, curl_multi_setopt);
        LOAD(lcurl, curl_multi_add_handle);
        LOAD(lcurl, curl_multi_remove_handle);
        LOAD(lcurl, curl_multi_perform);
        LOAD(lcurl, curl_multi_poll);
        LOAD(lcurl, curl_multi_info_read);
        LOAD(lcurl, curl_easy_init);
        LOAD(lcurl, curl_easy_cleanup);
        LOAD(lcurl, curl_easy_setopt);
        LOAD(lcurl, curl_easy_getinfo);
        LOAD(lcurl, curl_easy_escape);
        LOAD(lcurl, curl_free);
        LOAD(lcurl, curl_slist_append);
        LOAD(lcurl, curl_slist_free_all);

        LOAD(lsql, sqlite3_open);
        LOAD(lsql, sqlite3_close);
        LOAD(lsql, sqlite3_exec);
        LOAD(lsql, sqlite3_prepare_v2);
        LOAD(lsql, sqlite3_bind_text);
        LOAD(lsql, sqlite3_bind_int64);
        LOAD(lsql, sqlite3_bind_blob);
        LOAD(lsql, sqlite3_step);
        LOAD(lsql, sqlite3_reset);
        LOAD(lsql, sqlite3_clear_bindings);
        LOAD(lsql, sqlite3_finalize);
        LOAD(lsql, sqlite3_column_int64);
        LOAD(lsql, sqlite3_column_blob);
        LOAD(lsql, sqlite3_column_bytes);

        LOAD(lz, compressBound);
        LOAD(lz, compress2);
        LOAD(lz, uncompress);
#undef LOAD
        ldef = dlopen("libdeflate.so.0", RTLD_NOW);
        if (!ldef) ldef = dlopen("libdeflate.dll", RTLD_NOW);
        if (ldef) {
            ld_alloc_decomp = reinterpret_cast<decltype(ld_alloc_decomp)>(dlsym(ldef, "libdeflate_alloc_decompressor"));
            ld_free_decomp  = reinterpret_cast<decltype(ld_free_decomp)>(dlsym(ldef, "libdeflate_free_decompressor"));
            ld_zlib_decomp  = reinterpret_cast<decltype(ld_zlib_decomp)>(dlsym(ldef, "libdeflate_zlib_decompress"));
            ld_alloc_comp   = reinterpret_cast<decltype(ld_alloc_comp)>(dlsym(ldef, "libdeflate_alloc_compressor"));
            ld_free_comp    = reinterpret_cast<decltype(ld_free_comp)>(dlsym(ldef, "libdeflate_free_compressor"));
            ld_zlib_comp    = reinterpret_cast<decltype(ld_zlib_comp)>(dlsym(ldef, "libdeflate_zlib_compress"));
            ld_zlib_bound   = reinterpret_cast<decltype(ld_zlib_bound)>(dlsym(ldef, "libdeflate_zlib_compress_bound"));
        }
        curl_global_init(3L); // CURL_GLOBAL_ALL
        return true;
    }
};
#endif

// ============================================================================
// 3. TWO-LAYER HOT CACHE (In-Memory RAM + SQLite3 WAL/zlib via FTLC `sql` DDL)
// ============================================================================

struct TwoLayerCache {
    DynLibs* lib = nullptr;
    void* db = nullptr;
    void* stmt_get = nullptr;
    void* stmt_put = nullptr;
    int64_t ttl_sec = ENGINE_CFG.cache_ttl_sec;
    bool disable_ram = false;
    static constexpr size_t MAX_RAM_ENTRIES = 4096;
    static constexpr size_t MAX_RAM_BYTES = 384u * 1024u * 1024u;
    struct RamEntry { int64_t ts; std::shared_ptr<const std::string> raw; };
    std::unordered_map<std::string, RamEntry> ram;
    size_t ram_bytes = 0;

    // Reusable contiguous compressed-blob slab (0 per-blob heap allocs during batch SQLite reads)
    std::vector<unsigned char> comp_slab;


    bool open(DynLibs* l, const std::string& path) {
        lib = l;
        disable_ram = (std::getenv("PM_NO_RAM_CACHE") != nullptr);
        ram.reserve(1024);
        if (lib->sqlite3_open(path.c_str(), &db) != 0) {
            std::fprintf(stderr, "[cache] sqlite3_open failed for path: %s\n", path.c_str());
            db = nullptr;
            return false;
        }
        lib->sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA temp_store=MEMORY; PRAGMA mmap_size=134217728; PRAGMA cache_size=-32768;", nullptr, nullptr, nullptr);
        lib->sqlite3_exec(db, wallet_cache_v11::sql_create, nullptr, nullptr, nullptr);
        lib->sqlite3_exec(db, scan_runs_v11::sql_create, nullptr, nullptr, nullptr);
        lib->sqlite3_prepare_v2(db, "SELECT ts, data FROM wallet_cache_v11 WHERE k = ?", -1, &stmt_get, nullptr);
        lib->sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO wallet_cache_v11(k, ts, data) VALUES(?, ?, ?)", -1, &stmt_put, nullptr);
        return true;
    }
    ~TwoLayerCache() {
        if (stmt_get && lib) lib->sqlite3_finalize(stmt_get);
        if (stmt_put && lib) lib->sqlite3_finalize(stmt_put);
        if (db && lib) lib->sqlite3_close(db);
    }

    bool decompress_blob(const void* blob, size_t blen, std::string& out) const {
        if (!blob || blen <= 4) return false;
        uint32_t raw_len = 0;
        std::memcpy(&raw_len, blob, 4);
        if (raw_len >= 32u * 1024u * 1024u) return false;
        bool ok = false;
        out.resize_and_overwrite(raw_len, [&](char* dst, size_t cap) noexcept -> size_t {
            size_t actual = 0;
            if (lib->zlib_uncompress(reinterpret_cast<unsigned char*>(dst), cap,
                                     static_cast<const unsigned char*>(blob) + 4, blen - 4, &actual)) {
                ok = true;
                return actual;
            }
            return 0;
        });
        return ok;
    }

    void ram_put_shared(const std::string& key, int64_t ts, std::shared_ptr<const std::string> raw) {
        if (disable_ram || !raw) return;
        const size_t sz = raw->size();
        auto existing = ram.find(key);
        if (existing != ram.end()) {
            ram_bytes -= existing->second.raw->size();
            ram_bytes += sz;
            existing->second.ts = ts;
            existing->second.raw = std::move(raw);
            return;
        }
        while (ram.size() >= MAX_RAM_ENTRIES || (ram_bytes + sz > MAX_RAM_BYTES && !ram.empty())) {
            auto it = ram.begin();
            for (int k = 0; k < 256 && it != ram.end(); ++k) {
                ram_bytes -= it->second.raw->size();
                it = ram.erase(it);
                if (ram.size() < MAX_RAM_ENTRIES && ram_bytes + sz <= MAX_RAM_BYTES) break;
            }
        }
        ram_bytes += sz;
        ram.emplace(key, RamEntry{ts, std::move(raw)});
    }

    bool get_shared(const std::string& key, int64_t now_ts, std::shared_ptr<const std::string>& out, int64_t custom_ttl = -1) {
        const int64_t eff_ttl = (custom_ttl > 0) ? custom_ttl : ttl_sec;
        if (!disable_ram) {
            auto it = ram.find(key);
            if (it != ram.end()) {
                if (now_ts - it->second.ts <= eff_ttl) {
                    out = it->second.raw;
                    return true;
                }
                ram_bytes -= it->second.raw->size();
                ram.erase(it);
            }
        }
        if (!db || !stmt_get) return false;
        lib->sqlite3_reset(stmt_get);
        lib->sqlite3_clear_bindings(stmt_get);
        lib->sqlite3_bind_text(stmt_get, 1, key.c_str(), static_cast<int>(key.size()), nullptr);
        bool ok = false;
        if (lib->sqlite3_step(stmt_get) == 100) {
            int64_t ts = lib->sqlite3_column_int64(stmt_get, 0);
            if (now_ts - ts <= eff_ttl) {
                const void* blob = lib->sqlite3_column_blob(stmt_get, 1);
                int blen = lib->sqlite3_column_bytes(stmt_get, 1);
                if (blob && blen > 4) {
                    auto sp = std::make_shared<std::string>();
                    if (decompress_blob(blob, static_cast<size_t>(blen), *sp)) {
                        out = sp;
                        ram_put_shared(key, ts, std::move(sp));
                        ok = true;
                    }
                }
            }
        }
        lib->sqlite3_reset(stmt_get);
        return ok;
    }

    // Batch lookup: 1-pass persistent-stmt SQLite fetch of compressed blobs + 8-core parallel zlib inflate!
    void batch_get_shared(
        const std::vector<std::string>& keys,
        int64_t now_ts,
        std::vector<std::shared_ptr<const std::string>>& out,
        const std::vector<int64_t>* per_key_ttl = nullptr,
        int64_t default_ttl = -1
    ) {
        const size_t N = keys.size();
        out.assign(N, {});
        if (N == 0) return;

        struct PendingBlob {
            size_t idx;
            int64_t ts;
            size_t off;
            size_t len;
            uint32_t raw_len;
            std::shared_ptr<std::string> dec;
        };
        std::vector<PendingBlob> pending;
        pending.reserve(N);
        comp_slab.clear();

        for (size_t i = 0; i < N; ++i) {
            const auto& key = keys[i];
            if (key.empty()) continue;
            const int64_t c_ttl = (per_key_ttl && i < per_key_ttl->size()) ? (*per_key_ttl)[i] : default_ttl;
            const int64_t eff_ttl = (c_ttl > 0) ? c_ttl : ttl_sec;
            if (!disable_ram) {
                auto it = ram.find(key);
                if (it != ram.end()) {
                    if (now_ts - it->second.ts <= eff_ttl) {
                        out[i] = it->second.raw;
                        continue;
                    }
                    ram_bytes -= it->second.raw->size();
                    ram.erase(it);
                }
            }
            if (!db || !stmt_get) continue;
            lib->sqlite3_reset(stmt_get);
            lib->sqlite3_clear_bindings(stmt_get);
            lib->sqlite3_bind_text(stmt_get, 1, key.c_str(), static_cast<int>(key.size()), nullptr);
            if (lib->sqlite3_step(stmt_get) == 100) {
                int64_t ts = lib->sqlite3_column_int64(stmt_get, 0);
                if (now_ts - ts <= eff_ttl) {
                    const void* blob = lib->sqlite3_column_blob(stmt_get, 1);
                    int blen = lib->sqlite3_column_bytes(stmt_get, 1);
                    if (blob && blen > 4) {
                        size_t off = comp_slab.size();
                        comp_slab.resize(off + static_cast<size_t>(blen));
                        std::memcpy(comp_slab.data() + off, blob, static_cast<size_t>(blen));
                        uint32_t rlen = 0;
                        std::memcpy(&rlen, blob, 4);
                        pending.push_back(PendingBlob{i, ts, off, static_cast<size_t>(blen), rlen, {}});
                    }
                }
            }
            lib->sqlite3_reset(stmt_get);
        }

        if (pending.empty()) return;

        // Sort largest blobs first (LPT scheduling) so straggler 1MB pages start immediately on core 0!
        if (pending.size() > 2) {
            std::sort(pending.begin(), pending.end(), [](const PendingBlob& a, const PendingBlob& b) {
                return a.raw_len > b.raw_len;
            });
        }

        // Decompress all fetched blobs in parallel across all physical cores using recycled buffers!
        const unsigned char* slab_ptr = comp_slab.data();
        pm_pool().parallel_for(pending.size(), [&](size_t k) {
            auto& pb = pending[k];
            auto sp = std::make_shared<std::string>();
            if (decompress_blob(slab_ptr + pb.off, pb.len, *sp)) {
                pb.dec = std::move(sp);
            }
        });

        for (auto& pb : pending) {
            if (pb.dec) {
                out[pb.idx] = pb.dec;
                ram_put_shared(keys[pb.idx], pb.ts, std::move(pb.dec));
            }
        }
    }

    bool get(const std::string& key, int64_t now_ts, std::string& out, int64_t custom_ttl = -1) {
        std::shared_ptr<const std::string> sp;
        if (!get_shared(key, now_ts, sp, custom_ttl) || !sp) return false;
        out = *sp;
        return true;
    }

    void put_batch(const std::vector<std::pair<std::string, std::string>>& items, int64_t now_ts) {
        if (items.empty()) return;
        std::vector<std::vector<unsigned char>> comp_bufs(items.size());
        if (db && stmt_put) {
            pm_pool().parallel_for(items.size(), [&](size_t i) {
                const auto& v = items[i].second;
                size_t bound = lib->zlib_compress_bound(v.size());
                std::vector<unsigned char> buf(4 + bound);
                uint32_t raw_len = static_cast<uint32_t>(v.size());
                std::memcpy(buf.data(), &raw_len, 4);
                size_t comp_len = 0;
                if (lib->zlib_compress(buf.data() + 4, bound,
                                       reinterpret_cast<const unsigned char*>(v.data()), v.size(), 1, &comp_len)) {
                    buf.resize(4 + comp_len);
                    comp_bufs[i] = std::move(buf);
                }
            });
            lib->sqlite3_exec(db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);
            for (size_t i = 0; i < items.size(); ++i) {
                const auto& [k, v] = items[i];
                if (!disable_ram) ram_put_shared(k, now_ts, std::make_shared<std::string>(v));
                if (!comp_bufs[i].empty()) {
                    lib->sqlite3_reset(stmt_put);
                    lib->sqlite3_clear_bindings(stmt_put);
                    lib->sqlite3_bind_text(stmt_put, 1, k.c_str(), static_cast<int>(k.size()), nullptr);
                    lib->sqlite3_bind_int64(stmt_put, 2, now_ts);
                    lib->sqlite3_bind_blob(stmt_put, 3, comp_bufs[i].data(), static_cast<int>(comp_bufs[i].size()), nullptr);
                    lib->sqlite3_step(stmt_put);
                    lib->sqlite3_reset(stmt_put);
                }
            }
            lib->sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
        } else if (!disable_ram) {
            for (const auto& [k, v] : items) ram_put_shared(k, now_ts, std::make_shared<std::string>(v));
        }
    }

    int64_t count() {
        if (!db) return static_cast<int64_t>(ram.size());
        void* stmt = nullptr;
        int64_t c = 0;
        if (lib->sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM wallet_cache_v11", -1, &stmt, nullptr) == 0) {
            if (lib->sqlite3_step(stmt) == 100) c = lib->sqlite3_column_int64(stmt, 0);
            lib->sqlite3_finalize(stmt);
        }
        return c;
    }

    void clear() {
        ram.clear();
        ram_bytes = 0;
        if (db) lib->sqlite3_exec(db, "DELETE FROM wallet_cache_v11;", nullptr, nullptr, nullptr);
    }
};

// ============================================================================
// 4. HTTP/2 MULTIPLEXING REACTOR (curl_multi + CURLPIPE_MULTIPLEX)
// ============================================================================

static size_t curl_write_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* s = static_cast<std::string*>(ud);
    s->append(ptr, size * nmemb);
    return size * nmemb;
}

static size_t curl_header_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    const size_t total = size * nmemb;
    auto* retry_ms = static_cast<int*>(ud);
    if (total > 12) {
        std::string_view h(ptr, total);
        auto ieq = [](char a, char b) {
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + 32);
            return a == b;
        };
        const char* prefix = "retry-after:";
        bool match = true;
        for (int i = 0; i < 12; ++i) {
            if (!ieq(h[i], prefix[i])) { match = false; break; }
        }
        if (match) {
            size_t p = 12;
            while (p < h.size() && (h[p] == ' ' || h[p] == '\t')) ++p;
            int sec = 0;
            while (p < h.size() && h[p] >= '0' && h[p] <= '9') {
                sec = sec * 10 + (h[p] - '0');
                ++p;
            }
            if (sec > 0) *retry_ms = std::min(15000, std::max(500, sec * 1000));
        }
    }
    return total;
}

struct Http2Reactor {
    DynLibs* lib = nullptr;
    void* multi = nullptr;
    void* esc_handle = nullptr;
    void* hdrs = nullptr;
    int rate_429 = 0;
    int http_calls = 0;
    int cache_hits = 0;

    bool init(DynLibs* l, int max_streams, int max_host_conns) {
        lib = l;
        multi = lib->curl_multi_init();
        esc_handle = lib->curl_easy_init();
        if (!multi || !esc_handle) return false;
        hdrs = lib->curl_slist_append(nullptr, "Accept: application/json");
        // CURLMOPT_PIPELINING=3 (CURLPIPE_MULTIPLEX=2), MAX_HOST_CONNECTIONS=7, MAX_CONCURRENT_STREAMS=16
        lib->curl_multi_setopt_long(multi, 3, 2L);
        lib->curl_multi_setopt_long(multi, 7, static_cast<long>(max_host_conns));
        lib->curl_multi_setopt_long(multi, 16, static_cast<long>(max_streams));
        return true;
    }
    ~Http2Reactor() {
        if (hdrs && lib) lib->curl_slist_free_all(hdrs);
        if (esc_handle && lib) lib->curl_easy_cleanup(esc_handle);
        if (multi && lib) lib->curl_multi_cleanup(multi);
    }

    std::string url_encode(const std::string& s) {
        char* esc = lib->curl_easy_escape(esc_handle, s.c_str(), static_cast<int>(s.size()));
        if (!esc) return s;
        std::string out(esc);
        lib->curl_free(esc);
        return out;
    }

    struct ReqState {
        size_t idx = 0;
        void* easy = nullptr;
        std::string url;
        std::string body;
        long http_code = 0;
        int retry_after_ms = 0;
        int retries = 0;
        bool ok = false;
        std::chrono::steady_clock::time_point t_start;
    };

    // Execute up to `max_inflight` HTTP/2 multiplexed streams over warm persistent TLS connections
    void reset_counters() {
        rate_429 = 0;
        http_calls = 0;
        cache_hits = 0;
    }

    void batch_get(
        const std::vector<std::string>& urls,
        const std::vector<std::string>& cache_keys,
        TwoLayerCache* cache,
        int64_t now_ts,
        int max_inflight,
        std::vector<std::string>& out_bodies,
        int64_t custom_ttl = -1
    ) {
        const size_t N = urls.size();
        out_bodies.assign(N, {});
        if (N == 0) return;

        std::vector<size_t> miss_idx;
        miss_idx.reserve(N);
        for (size_t i = 0; i < N; ++i) {
            if (cache && !cache_keys.empty() && !cache_keys[i].empty() && cache->get(cache_keys[i], now_ts, out_bodies[i], custom_ttl)) {
                ++cache_hits;
            } else {
                miss_idx.push_back(i);
            }
        }
        if (miss_idx.empty()) return;

        const size_t M = miss_idx.size();
        const int conc = std::max(4, std::min(max_inflight, static_cast<int>(M)));
        std::vector<ReqState> states(M);
        std::vector<void*> handle_pool;
        handle_pool.reserve(conc);
        for (int i = 0; i < conc; ++i) handle_pool.push_back(lib->curl_easy_init());

        auto configure_easy = [&](void* h, ReqState* st) {
            st->body.clear();
            st->http_code = 0;
            st->retry_after_ms = 0;
            st->t_start = std::chrono::steady_clock::now();
            // CURLOPT_URL=10002, WRITEFUNCTION=20011, WRITEDATA=10001, PRIVATE=10103
            // HEADERFUNCTION=20079, HEADERDATA=10029, HTTPHEADER=10023, PROXY=10004
            // HTTP_VERSION=84 (2TLS=4), ACCEPT_ENCODING=10102 (""), USERAGENT=10018
            // CONNECTTIMEOUT_MS=156, TIMEOUT_MS=155, NOSIGNAL=99, PIPEWAIT=237, TCP_KEEPALIVE=213
            lib->curl_easy_setopt_ptr(h, 10002, st->url.c_str());
            lib->curl_easy_setopt_ptr(h, 20011, (void*)PM_CB(curl_write_cb));
            lib->curl_easy_setopt_ptr(h, 10001, &st->body);
            lib->curl_easy_setopt_ptr(h, 20079, (void*)PM_CB(curl_header_cb));
            lib->curl_easy_setopt_ptr(h, 10029, &st->retry_after_ms);
            lib->curl_easy_setopt_ptr(h, 10103, st);
            if (hdrs) lib->curl_easy_setopt_ptr(h, 10023, hdrs);
            if (!lib->win_proxy.empty()) lib->curl_easy_setopt_ptr(h, 10004, lib->win_proxy.c_str());
            lib->curl_easy_setopt_long(h, 84, 4L);
            lib->curl_easy_setopt_ptr(h, 10102, "");
            lib->curl_easy_setopt_ptr(h, 10018, "PolymarketFinder/11.0");
            lib->curl_easy_setopt_long(h, 156, static_cast<long>(ENGINE_CFG.connect_timeout_ms));
            lib->curl_easy_setopt_long(h, 155, static_cast<long>(ENGINE_CFG.request_timeout_ms));
            lib->curl_easy_setopt_long(h, 99, 1L);
            lib->curl_easy_setopt_long(h, 237, 0L);
            lib->curl_easy_setopt_long(h, 213, 1L);
        };

        std::vector<size_t> queue;
        queue.reserve(M);
        for (size_t k = 0; k < M; ++k) {
            states[k].idx = miss_idx[k];
            states[k].url = urls[miss_idx[k]];
            queue.push_back(k);
        }
        size_t q_head = 0;
        int active = 0;
        int cur_limit = conc;
        int ok_streak = 0;
        double ewma_lat_ms = 250.0;
        auto pause_until = std::chrono::steady_clock::now();

        auto pump = [&]() {
            auto now = std::chrono::steady_clock::now();
            if (now < pause_until) return;
            while (q_head < queue.size() && !handle_pool.empty() && active < cur_limit) {
                size_t k = queue[q_head++];
                void* h = handle_pool.back();
                handle_pool.pop_back();
                states[k].easy = h;
                configure_easy(h, &states[k]);
                lib->curl_multi_add_handle(multi, h);
                ++http_calls;
                ++active;
            }
        };

        pump();
        while (active > 0 || q_head < queue.size()) {
            if (active == 0 && q_head < queue.size()) {
                auto now = std::chrono::steady_clock::now();
                if (now < pause_until) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                pump();
                if (active == 0) break;
            }
            int running = 0;
            lib->curl_multi_perform(multi, &running);

            int msgs_left = 0;
            while (CurlMsg* msg = lib->curl_multi_info_read(multi, &msgs_left)) {
                if (msg->msg == 1) { // CURLMSG_DONE
                    void* h = msg->easy_handle;
                    ReqState* st = nullptr;
                    lib->curl_easy_getinfo_ptr(h, 1048597, &st);
                    long code = 0;
                    lib->curl_easy_getinfo_ptr(h, 2097154, &code);
                    lib->curl_multi_remove_handle(multi, h);
                    handle_pool.push_back(h);
                    --active;

                    if (st) {
                        const double lat_ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - st->t_start).count();
                        st->easy = nullptr;
                        st->http_code = code;
                        if (msg->data.result == 0 && code == 200) {
                            st->ok = true;
                            ewma_lat_ms = 0.85 * ewma_lat_ms + 0.15 * lat_ms;
                            // Polymarket Cloudflare IP-throttling queues requests before 429;
                            // smoothly trim concurrency if EWMA latency climbs > 1.8s.
                            if (ewma_lat_ms > 3500.0 && cur_limit > 16) {
                                cur_limit = std::max(16, (cur_limit * 4) / 5);
                                ok_streak = 0;
                            } else if (++ok_streak >= 16 && cur_limit < conc && ewma_lat_ms < 2200.0) {
                                cur_limit = std::min(conc, cur_limit + 6);
                                ok_streak = 0;
                            }
                        } else if ((code == 429 || code >= 500 || msg->data.result != 0) && st->retries < 4) {
                            if (code == 429) {
                                ++rate_429;
                                ok_streak = 0;
                                cur_limit = std::max(8, (cur_limit * 2) / 3);
                                int backoff_ms = st->retry_after_ms > 0
                                    ? st->retry_after_ms
                                    : (300 + st->retries * 350);
                                pause_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(backoff_ms);
                            }
                            ++st->retries;
                            queue.push_back(static_cast<size_t>(st - states.data()));
                        }
                    }
                }
            }
            pump();
            if (active > 0) {
                int numfds = 0;
                lib->curl_multi_poll(multi, nullptr, 0, 40, &numfds);
            }
        }

        for (void* h : handle_pool) lib->curl_easy_cleanup(h);

        std::vector<std::pair<std::string, std::string>> to_cache;
        to_cache.reserve(M);
        for (size_t k = 0; k < M; ++k) {
            if (states[k].ok && !states[k].body.empty()) {
                size_t orig = states[k].idx;
                out_bodies[orig] = std::move(states[k].body);
                if (cache && !cache_keys.empty() && !cache_keys[orig].empty()) {
                    to_cache.emplace_back(cache_keys[orig], out_bodies[orig]);
                }
            }
        }
        if (cache && !to_cache.empty()) cache->put_batch(to_cache, now_ts);
    }

    // Zero-barrier streaming curl_multi driver:
    // Whenever any request completes (or hits cache), `on_done` may immediately enqueue
    // follow-up cursor pages without waiting for slower wallets.
    struct StreamJob {
        std::string url;
        std::string cache_key;
        int64_t ttl = -1;
        int64_t tag = 0;
        StreamJob() = default;
        StreamJob(std::string u, std::string ck, int64_t t, int64_t tg)
            : url(std::move(u)), cache_key(std::move(ck)), ttl(t), tag(tg) {}
        int retries = 0;
        int retry_after_ms = 0;
        long http_code = 0;
        std::string body;
        void* easy = nullptr;
        std::chrono::steady_clock::time_point t_start;
    };

    void stream_run(
        const std::vector<StreamJob>& initial_jobs,
        TwoLayerCache* cache,
        int64_t now_ts,
        int max_inflight,
        const std::function<void(int64_t tag, std::string&& body, bool ok, std::function<void(StreamJob)>)>& on_done
    ) {
        if (initial_jobs.empty()) return;
        const int conc = std::max(4, max_inflight);
        std::vector<StreamJob*> owned;
        owned.reserve(initial_jobs.size() * 4);
        std::vector<StreamJob*> queue;
        queue.reserve(initial_jobs.size() * 2);
        std::vector<std::pair<std::string, std::string>> to_cache;
        to_cache.reserve(initial_jobs.size() * 2);

        auto enqueue = [&](StreamJob j) {
            if (cache && !j.cache_key.empty()) {
                std::string cached_body;
                if (cache->get(j.cache_key, now_ts, cached_body, j.ttl)) {
                    ++cache_hits;
                    // Handle cache hits synchronously in a stack-safe queue? Better: defer via hit_q
                }
            }
            StreamJob* p = new StreamJob(std::move(j));
            owned.push_back(p);
            queue.push_back(p);
        };

        std::vector<StreamJob> hit_q;
        std::function<void(StreamJob)> smart_enqueue = [&](StreamJob j) {
            if (cache && !j.cache_key.empty()) {
                std::string cached_body;
                if (cache->get(j.cache_key, now_ts, cached_body, j.ttl)) {
                    ++cache_hits;
                    j.body = std::move(cached_body);
                    hit_q.push_back(std::move(j));
                    return;
                }
            }
            StreamJob* p = new StreamJob(std::move(j));
            owned.push_back(p);
            queue.push_back(p);
        };
        (void)enqueue;

        for (const auto& j : initial_jobs) smart_enqueue(j);

        auto drain_hits = [&]() {
            while (!hit_q.empty()) {
                StreamJob h = std::move(hit_q.back());
                hit_q.pop_back();
                on_done(h.tag, std::move(h.body), true, smart_enqueue);
            }
        };
        drain_hits();

        if (queue.empty()) {
            for (StreamJob* p : owned) delete p;
            return;
        }

        std::vector<void*> handle_pool;
        handle_pool.reserve(conc);
        for (int i = 0; i < conc; ++i) handle_pool.push_back(lib->curl_easy_init());

        auto configure = [&](void* h, StreamJob* st) {
            st->body.clear();
            st->http_code = 0;
            st->retry_after_ms = 0;
            st->t_start = std::chrono::steady_clock::now();
            lib->curl_easy_setopt_ptr(h, 10002, st->url.c_str());
            lib->curl_easy_setopt_ptr(h, 20011, (void*)PM_CB(curl_write_cb));
            lib->curl_easy_setopt_ptr(h, 10001, &st->body);
            lib->curl_easy_setopt_ptr(h, 20079, (void*)PM_CB(curl_header_cb));
            lib->curl_easy_setopt_ptr(h, 10029, &st->retry_after_ms);
            lib->curl_easy_setopt_ptr(h, 10103, st);
            if (hdrs) lib->curl_easy_setopt_ptr(h, 10023, hdrs);
            if (!lib->win_proxy.empty()) lib->curl_easy_setopt_ptr(h, 10004, lib->win_proxy.c_str());
            lib->curl_easy_setopt_long(h, 84, 4L);
            lib->curl_easy_setopt_ptr(h, 10102, "");
            lib->curl_easy_setopt_ptr(h, 10018, "PolymarketFinder/12.3");
            lib->curl_easy_setopt_long(h, 156, static_cast<long>(ENGINE_CFG.connect_timeout_ms));
            lib->curl_easy_setopt_long(h, 155, static_cast<long>(ENGINE_CFG.request_timeout_ms));
            lib->curl_easy_setopt_long(h, 99, 1L);
            lib->curl_easy_setopt_long(h, 237, 0L); // PIPEWAIT=0
            lib->curl_easy_setopt_long(h, 213, 1L);
        };

        size_t q_head = 0;
        int active = 0;
        int cur_limit = conc;
        int ok_streak = 0;
        double ewma_lat_ms = 250.0;
        auto pause_until = std::chrono::steady_clock::now();

        auto pump = [&]() {
            auto now = std::chrono::steady_clock::now();
            if (now < pause_until) return;
            while (q_head < queue.size() && !handle_pool.empty() && active < cur_limit) {
                StreamJob* st = queue[q_head++];
                void* h = handle_pool.back();
                handle_pool.pop_back();
                st->easy = h;
                configure(h, st);
                lib->curl_multi_add_handle(multi, h);
                ++http_calls;
                ++active;
            }
        };

        pump();
        while (active > 0 || q_head < queue.size() || !hit_q.empty()) {
            drain_hits();
            if (active == 0 && q_head < queue.size()) {
                auto now = std::chrono::steady_clock::now();
                if (now < pause_until) std::this_thread::sleep_for(std::chrono::milliseconds(50));
                pump();
                if (active == 0) break;
            }
            int running = 0;
            lib->curl_multi_perform(multi, &running);

            int msgs_left = 0;
            while (CurlMsg* msg = lib->curl_multi_info_read(multi, &msgs_left)) {
                if (msg->msg == 1) {
                    void* h = msg->easy_handle;
                    StreamJob* st = nullptr;
                    lib->curl_easy_getinfo_ptr(h, 1048597, &st);
                    long code = 0;
                    lib->curl_easy_getinfo_ptr(h, 2097154, &code);
                    lib->curl_multi_remove_handle(multi, h);
                    handle_pool.push_back(h);
                    --active;
                    if (!st) continue;
                    const double lat_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - st->t_start).count();
                    st->easy = nullptr;
                    st->http_code = code;
                    if (msg->data.result == 0 && code == 200) {
                        ewma_lat_ms = 0.85 * ewma_lat_ms + 0.15 * lat_ms;
                        if (ewma_lat_ms > 3500.0 && cur_limit > 16) {
                            cur_limit = std::max(16, (cur_limit * 4) / 5);
                            ok_streak = 0;
                        } else if (++ok_streak >= 16 && cur_limit < conc && ewma_lat_ms < 2200.0) {
                            cur_limit = std::min(conc, cur_limit + 6);
                            ok_streak = 0;
                        }
                        if (cache && !st->cache_key.empty() && !st->body.empty()) {
                            to_cache.emplace_back(st->cache_key, st->body);
                        }
                        on_done(st->tag, std::move(st->body), true, smart_enqueue);
                    } else if ((code == 429 || code >= 500 || msg->data.result != 0) && st->retries < 4) {
                        if (code == 429) {
                            ++rate_429;
                            ok_streak = 0;
                            cur_limit = std::max(8, (cur_limit * 2) / 3);
                            int backoff_ms = st->retry_after_ms > 0
                                ? st->retry_after_ms
                                : (300 + st->retries * 350);
                            pause_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(backoff_ms);
                        }
                        ++st->retries;
                        queue.push_back(st);
                    } else {
                        on_done(st->tag, std::string{}, false, smart_enqueue);
                    }
                }
            }
            drain_hits();
            pump();
            if (active > 0) {
                int numfds = 0;
                lib->curl_multi_poll(multi, nullptr, 0, 20, &numfds);
            }
        }

        for (void* h : handle_pool) lib->curl_easy_cleanup(h);
        if (cache && !to_cache.empty()) cache->put_batch(to_cache, now_ts);
        for (StreamJob* p : owned) delete p;
    }

    // Zero-copy, parallel-inflate batch_get returning shared_ptr<const string>
    void batch_get_shared(
        const std::vector<std::string>& urls,
        const std::vector<std::string>& cache_keys,
        TwoLayerCache* cache,
        int64_t now_ts,
        int max_inflight,
        std::vector<std::shared_ptr<const std::string>>& out_bodies,
        int64_t custom_ttl = -1
    ) {
        const size_t N = urls.size();
        out_bodies.assign(N, {});
        if (N == 0) return;
        if (cache && !cache_keys.empty()) {
            cache->batch_get_shared(cache_keys, now_ts, out_bodies, nullptr, custom_ttl);
        }
        std::vector<size_t> miss_idx;
        miss_idx.reserve(N);
        for (size_t i = 0; i < N; ++i) {
            if (out_bodies[i]) ++cache_hits;
            else miss_idx.push_back(i);
        }
        if (miss_idx.empty()) return;

        std::vector<std::string> m_urls, m_keys, m_bodies;
        m_urls.reserve(miss_idx.size());
        m_keys.reserve(miss_idx.size());
        for (size_t i : miss_idx) {
            m_urls.push_back(urls[i]);
            m_keys.push_back(cache_keys.empty() ? std::string{} : cache_keys[i]);
        }
        batch_get(m_urls, m_keys, cache, now_ts, max_inflight, m_bodies, custom_ttl);
        for (size_t k = 0; k < miss_idx.size(); ++k) {
            if (!m_bodies[k].empty()) {
                out_bodies[miss_idx[k]] = std::make_shared<std::string>(std::move(m_bodies[k]));
            }
        }
    }

    struct StreamHit {
        int64_t tag = 0;
        std::shared_ptr<const std::string> body;
        bool ok = false;
    };

    // Wave-batched zero-copy streaming driver:
    // Resolves cached waves via parallel 8-core zlib inflate and delivers full hit waves
    // so callers can parse all hit pages in parallel across all cores!
    void stream_run_shared(
        const std::vector<StreamJob>& initial_jobs,
        TwoLayerCache* cache,
        int64_t now_ts,
        int max_inflight,
        const std::function<void(std::vector<StreamHit>& hits, std::function<void(StreamJob)>)>& on_wave
    ) {
        if (initial_jobs.empty()) return;
        const int conc = std::max(4, max_inflight);
        std::vector<StreamJob*> owned;
        owned.reserve(initial_jobs.size() * 4);
        std::vector<StreamJob*> net_queue;
        net_queue.reserve(initial_jobs.size() * 2);
        std::vector<std::pair<std::string, std::string>> to_cache;
        to_cache.reserve(initial_jobs.size() * 2);

        std::vector<StreamJob> pending_lookup;
        pending_lookup.reserve(initial_jobs.size() * 2);
        for (const auto& j : initial_jobs) pending_lookup.push_back(j);

        std::function<void(StreamJob)> enqueue = [&](StreamJob j) {
            pending_lookup.push_back(std::move(j));
        };

        auto drain_cached_waves = [&]() {
            while (!pending_lookup.empty()) {
                std::vector<StreamJob> batch = std::move(pending_lookup);
                pending_lookup.clear();
                std::vector<std::string> keys;
                std::vector<int64_t> ttls;
                keys.reserve(batch.size());
                ttls.reserve(batch.size());
                for (const auto& j : batch) {
                    keys.push_back(j.cache_key);
                    ttls.push_back(j.ttl);
                }
                std::vector<std::shared_ptr<const std::string>> bodies;
                if (cache) cache->batch_get_shared(keys, now_ts, bodies, &ttls, -1);
                else bodies.assign(batch.size(), {});

                std::vector<StreamHit> hits;
                hits.reserve(batch.size());
                for (size_t i = 0; i < batch.size(); ++i) {
                    if (bodies[i]) {
                        ++cache_hits;
                        hits.push_back(StreamHit{batch[i].tag, std::move(bodies[i]), true});
                    } else {
                        StreamJob* p = new StreamJob(std::move(batch[i]));
                        owned.push_back(p);
                        net_queue.push_back(p);
                    }
                }
                if (!hits.empty()) {
                    on_wave(hits, enqueue);
                }
            }
        };

        drain_cached_waves();
        if (net_queue.empty()) {
            for (StreamJob* p : owned) delete p;
            return;
        }

        std::vector<void*> handle_pool;
        handle_pool.reserve(conc);
        for (int i = 0; i < conc; ++i) handle_pool.push_back(lib->curl_easy_init());

        auto configure = [&](void* h, StreamJob* st) {
            st->body.clear();
            st->http_code = 0;
            st->retry_after_ms = 0;
            st->t_start = std::chrono::steady_clock::now();
            lib->curl_easy_setopt_ptr(h, 10002, st->url.c_str());
            lib->curl_easy_setopt_ptr(h, 20011, (void*)PM_CB(curl_write_cb));
            lib->curl_easy_setopt_ptr(h, 10001, &st->body);
            lib->curl_easy_setopt_ptr(h, 20079, (void*)PM_CB(curl_header_cb));
            lib->curl_easy_setopt_ptr(h, 10029, &st->retry_after_ms);
            lib->curl_easy_setopt_ptr(h, 10103, st);
            if (hdrs) lib->curl_easy_setopt_ptr(h, 10023, hdrs);
            if (!lib->win_proxy.empty()) lib->curl_easy_setopt_ptr(h, 10004, lib->win_proxy.c_str());
            lib->curl_easy_setopt_long(h, 84, 4L);
            lib->curl_easy_setopt_ptr(h, 10102, "");
            lib->curl_easy_setopt_ptr(h, 10018, "PolymarketFinder/12.3");
            lib->curl_easy_setopt_long(h, 156, static_cast<long>(ENGINE_CFG.connect_timeout_ms));
            lib->curl_easy_setopt_long(h, 155, static_cast<long>(ENGINE_CFG.request_timeout_ms));
            lib->curl_easy_setopt_long(h, 99, 1L);
            lib->curl_easy_setopt_long(h, 237, 0L);
            lib->curl_easy_setopt_long(h, 213, 1L);
        };

        size_t q_head = 0;
        int active = 0;
        int cur_limit = conc;
        int ok_streak = 0;
        double ewma_lat_ms = 250.0;
        auto pause_until = std::chrono::steady_clock::now();

        auto pump = [&]() {
            auto now = std::chrono::steady_clock::now();
            if (now < pause_until) return;
            while (q_head < net_queue.size() && !handle_pool.empty() && active < cur_limit) {
                StreamJob* st = net_queue[q_head++];
                void* h = handle_pool.back();
                handle_pool.pop_back();
                st->easy = h;
                configure(h, st);
                lib->curl_multi_add_handle(multi, h);
                ++http_calls;
                ++active;
            }
        };

        pump();
        while (active > 0 || q_head < net_queue.size() || !pending_lookup.empty()) {
            drain_cached_waves();
            if (active == 0 && q_head < net_queue.size()) {
                auto now = std::chrono::steady_clock::now();
                if (now < pause_until) {
                    std::this_thread::sleep_for(std::min(
                        std::chrono::duration_cast<std::chrono::milliseconds>(pause_until - now),
                        std::chrono::milliseconds(50)));
                }
                pump();
            }
            int still_running = 0;
            lib->curl_multi_perform(multi, &still_running);
            int msgs_left = 0;
            std::vector<StreamHit> net_hits;
            while (CurlMsg* msg = lib->curl_multi_info_read(multi, &msgs_left)) {
                if (msg->msg == 1) {
                    void* h = msg->easy_handle;
                    StreamJob* st = nullptr;
                    lib->curl_easy_getinfo_ptr(h, 0x100000 + 21, &st);
                    long code = 0;
                    lib->curl_easy_getinfo_ptr(h, 0x200000 + 2, &code);
                    lib->curl_multi_remove_handle(multi, h);
                    handle_pool.push_back(h);
                    --active;
                    if (!st) continue;
                    st->http_code = code;
                    double lat_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - st->t_start).count();
                    ewma_lat_ms = 0.85 * ewma_lat_ms + 0.15 * lat_ms;
                    if (msg->data.result == 0 && code == 200) {
                        ++ok_streak;
                        if (ok_streak >= 16 && cur_limit < conc && ewma_lat_ms < 800.0) {
                            cur_limit = std::min(conc, cur_limit + 2);
                            ok_streak = 0;
                        }
                        if (cache && !st->cache_key.empty() && !st->body.empty()) {
                            to_cache.emplace_back(st->cache_key, st->body);
                        }
                        auto sp = std::make_shared<std::string>(std::move(st->body));
                        net_hits.push_back(StreamHit{st->tag, std::move(sp), true});
                    } else if ((code == 429 || code == 500 || code == 502 || code == 503 || code == 504 || msg->data.result != 0) && st->retries < 4) {
                        if (code == 429) {
                            ++rate_429;
                            ok_streak = 0;
                            cur_limit = std::max(8, (cur_limit * 2) / 3);
                            int backoff_ms = st->retry_after_ms > 0
                                ? st->retry_after_ms
                                : (300 + st->retries * 350);
                            pause_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(backoff_ms);
                        }
                        ++st->retries;
                        net_queue.push_back(st);
                    } else {
                        net_hits.push_back(StreamHit{st->tag, nullptr, false});
                    }
                }
            }
            if (!net_hits.empty()) {
                on_wave(net_hits, enqueue);
            }
            drain_cached_waves();
            pump();
            if (active > 0) {
                int numfds = 0;
                lib->curl_multi_poll(multi, nullptr, 0, 20, &numfds);
            }
        }

        for (void* h : handle_pool) lib->curl_easy_cleanup(h);
        if (cache && !to_cache.empty()) cache->put_batch(to_cache, now_ts);
        for (StreamJob* p : owned) delete p;
    }
};

// ============================================================================
// 5. ZERO-COPY FLAT JSON SCANNER (Zero DOM allocations!)
// ============================================================================

namespace jscan {

static inline void skip_ws(std::string_view s, size_t& p) {
    const char* d = s.data();
    const size_t n = s.size();
    while (p < n && static_cast<unsigned char>(d[p]) <= ' ') ++p;
}

static inline std::string_view read_str(std::string_view s, size_t& p) {
    const char* d = s.data();
    const size_t n = s.size();
    if (p >= n || d[p] != '"') return {};
    ++p;
    const size_t st = p;
    // Fast inline scan for short strings (JSON keys are 4-15 bytes; avoids PLT memchr call overhead!)
    size_t fast_end = (st + 24 < n) ? (st + 24) : n;
    while (p < fast_end) {
        char c = d[p];
        if (c == '"') {
            std::string_view res(d + st, p - st);
            ++p;
            return res;
        }
        if (c == '\\') break;
        ++p;
    }
    while (p < n) {
        const void* q = std::memchr(d + p, '"', n - p);
        if (!q) { p = n; return {}; }
        size_t pos = static_cast<size_t>(static_cast<const char*>(q) - d);
        if (pos == st || d[pos - 1] != '\\') {
            p = pos + 1;
            return std::string_view(d + st, pos - st);
        }
        size_t bs = 0;
        size_t k = pos;
        while (k > st && d[k - 1] == '\\') { ++bs; --k; }
        if ((bs & 1u) == 0u) {
            p = pos + 1;
            return std::string_view(d + st, pos - st);
        }
        p = pos + 1;
    }
    return {};
}

static inline void skip_val(std::string_view s, size_t& p) {
    const char* d = s.data();
    const size_t n = s.size();
    while (p < n && static_cast<unsigned char>(d[p]) <= ' ') ++p;
    if (p >= n) return;
    char c = d[p];
    if (c == '"') { read_str(s, p); return; }
    if (c == '{' || c == '[') {
        int depth = 1;
        ++p;
        while (p < n) {
            char ch = d[p];
            if (ch == '"') {
                read_str(s, p);
                continue;
            }
            ++p;
            if (ch == '{' || ch == '[') ++depth;
            else if (ch == '}' || ch == ']') { if (--depth == 0) return; }
        }
        return;
    }
    // Fast scalar scan for numbers/true/false/null
    while (p < n) {
        unsigned char ch = static_cast<unsigned char>(d[p]);
        if (ch == ',' || ch == '}' || ch == ']' || ch <= ' ') break;
        ++p;
    }
}

static inline double parse_double_fast(const char* ptr, size_t len, double def = 0.0) {
    if (len == 0) return def;
    size_t i = 0;
    bool neg = false;
    if (ptr[i] == '-') { neg = true; ++i; }
    else if (ptr[i] == '+') { ++i; }
    if (i >= len) return def;
    uint64_t mant = 0;
    int digits = 0;
    int frac = 0;
    bool seen_dot = false;
    bool fallback = false;
    for (; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(ptr[i]);
        if (c >= '0' && c <= '9') {
            if (digits < 15) {
                mant = mant * 10u + static_cast<uint64_t>(c - '0');
                ++digits;
                if (seen_dot) ++frac;
            } else {
                fallback = true;
                break;
            }
        } else if (c == '.' && !seen_dot) {
            seen_dot = true;
        } else {
            fallback = true;
            break;
        }
    }
    if (!fallback && digits > 0) {
        static constexpr double INV_POW10[16] = {
            1.0, 1e-1, 1e-2, 1e-3, 1e-4, 1e-5, 1e-6, 1e-7,
            1e-8, 1e-9, 1e-10, 1e-11, 1e-12, 1e-13, 1e-14, 1e-15
        };
        double v = static_cast<double>(mant) * INV_POW10[frac];
        return neg ? -v : v;
    }
    char buf[64];
    size_t n = len < 63 ? len : 63;
    std::memcpy(buf, ptr, n);
    buf[n] = '\0';
    return std::strtod(buf, nullptr);
}

static inline double read_num(std::string_view s, size_t& p, double def = 0.0) {
    skip_ws(s, p);
    const char* d = s.data();
    const size_t n = s.size();
    if (p >= n) return def;
    if (d[p] == '"') {
        auto sv = read_str(s, p);
        return sv.empty() ? def : parse_double_fast(sv.data(), sv.size(), def);
    }
    char c0 = d[p];
    if (c0 == 'n' || c0 == 't' || c0 == 'f') { skip_val(s, p); return def; }
    size_t st = p;
    while (p < n) {
        char ch = d[p];
        if ((ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.' || ch == 'e' || ch == 'E') ++p;
        else break;
    }
    if (p == st) return def;
    return parse_double_fast(d + st, p - st, def);
}

static inline bool read_bool(std::string_view s, size_t& p) {
    skip_ws(s, p);
    if (p < s.size() && s[p] == 't') { skip_val(s, p); return true; }
    skip_val(s, p);
    return false;
}

// Find `"data":[` and invoke `on_obj(key, val_pos, s)` for each object in `"data"`, plus extract `next_cursor`
template <typename ObjCb>
static std::string parse_data_array(std::string_view body, ObjCb&& on_obj) {
    std::string next_cursor;
    size_t p = body.find("\"data\"");
    size_t after_data = 0;
    if (p != std::string_view::npos) {
        p = body.find('[', p);
        if (p != std::string_view::npos) {
            ++p;
            while (p < body.size()) {
                skip_ws(body, p);
                if (p >= body.size() || body[p] == ']') { ++p; break; }
                if (body[p] == ',') { ++p; continue; }
                if (body[p] != '{') { skip_val(body, p); continue; }
                ++p;
                on_obj(body, p);
            }
            after_data = p;
        }
    }
    size_t nc = body.find("\"next_cursor\"", after_data);
    if (nc == std::string_view::npos && after_data > 0) nc = body.find("\"next_cursor\"");
    if (nc != std::string_view::npos) {
        size_t col = body.find(':', nc + 13);
        if (col != std::string_view::npos) {
            size_t q = col + 1;
            skip_ws(body, q);
            if (q < body.size() && body[q] == '"') {
                next_cursor = std::string(read_str(body, q));
            }
        }
    }
    return next_cursor;
}

} // namespace jscan

// ============================================================================
// 6. MULTI-MARKET WALLET FINDER ENGINE
// ============================================================================

static std::string json_esc(std::string_view s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '"') o += "\\\"";
        else if (c == '\\') o += "\\\\";
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else if (c < 0x20) continue;
        else o.push_back(static_cast<char>(c));
    }
    return o;
}

static std::string to_lower_ascii(std::string_view s) {
    std::string o(s);
    for (char& c : o) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return o;
}

static bool is_evm_addr(std::string_view s) {
    if (s.size() != 42 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X')) return false;
    for (size_t i = 2; i < 42; ++i) if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
    return true;
}

struct LbWallet {
    std::string addr;
    std::string name;
    double pnl = 0.0;
    double vol = 0.0;
    double pv = 0.0;
    int best_rank = 999999;
    int primary_mid = 0;
    uint32_t market_bits = 0; // bitmask of markets where this wallet appeared
};

struct Tier1Info {
    bool pass = false;
    double buy_age_d = 999.0;
    double no_sell_pct = 0.0;
    std::string drop_reason;
};

struct Tier2Info {
    bool pass = false;
    int mkts_30d = 0;
    int closed_sample = 0;
    std::string first_body;
    std::string first_cursor;
    std::string drop_reason;
};

struct EvaluatedWallet {
    LbWallet lb;
    double total_cost = 0.0, total_pnl = 0.0, roi_pct = 0.0, edge_pct = 0.0, event_z = 0.0;
    double ex5_pnl = 0.0, ex5_pct = 0.0, core_pct = 0.0, no_sell_pct = 0.0, redeem_pct = 0.0;
    double pnl_30d = 0.0, roi_30d = 0.0, avg_size_30d = 0.0, hedge_pct = 0.0, open_pnl = 0.0, open_loss_pct = 0.0;
    double alpha_score = 0.0;
    int events_count = 0, events_30d = 0, markets_count = 0, markets_30d = 0;
    int streak_30d = 0, streak_total = 0;
    int gates_passed = 0, gate_mask = 0;
    std::string warnings;
    std::string drop_stage;
};

static void emit_progress(double pct, const std::string& msg) {
    std::printf("{\"type\":\"progress\",\"pct\":%.3f,\"msg\":\"%s\"}\n", pct, json_esc(msg).c_str());
    std::fflush(stdout);
}

struct ScanParams {
    std::vector<std::string> markets = {"WEATHER"};
    std::string range = "CROSS_MA";
    std::string order = "PNL";
    int top_n = 100;
    int window_days = 180;
    int streams = ENGINE_CFG.max_concurrent_streams;
    bool merge_vol = true;
};

[[maybe_unused]] static void run_scan(const ScanParams& sp, Http2Reactor& http, TwoLayerCache& cache) {
    const auto t0 = std::chrono::steady_clock::now();
    const int64_t now_ts = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const int64_t cut_win = now_ts - static_cast<int64_t>(sp.window_days) * 86400LL;
    const int64_t cut_30d = now_ts - 30LL * 86400LL;
    http.rate_429 = 0;
    http.http_calls = 0;
    http.cache_hits = 0;

    // Expand "ALL" to all 9 specialist markets
    std::vector<std::string> mkts;
    for (const auto& m : sp.markets) {
        if (m == "ALL" || m == "ALL_MARKETS") {
            mkts = {"WEATHER", "POLITICS", "SPORTS", "CRYPTO", "ECONOMICS", "FINANCE", "TECH", "CULTURE", "MENTIONS"};
            break;
        }
        mkts.push_back(m);
    }
    if (mkts.empty()) mkts.push_back("WEATHER");

    // ==================== STAGE 1: MULTI-MARKET HTTP/2 LEADERBOARD WAVE ====================
    emit_progress(0.05, "⚡ Chặng 1: Quét HTTP/2 đa thị trường (" + std::to_string(mkts.size()) + " markets × Top " + std::to_string(sp.top_n) + ")...");

    std::vector<std::string> periods = (sp.range == "CROSS_MA") ? std::vector<std::string>{"MONTH", "ALL"} : std::vector<std::string>{sp.range};
    std::string norm_ord = (sp.order == "VOL") ? "VOLUME" : sp.order;
    std::vector<std::string> orders = sp.merge_vol ? std::vector<std::string>{"PNL", "VOLUME"} : std::vector<std::string>{norm_ord};

    struct LbReq { std::string market; int mid; std::string period; std::string order; };
    std::vector<LbReq> lb_reqs;
    std::vector<std::string> lb_urls, lb_keys;
    const int per_n = std::min(500, std::max(50, sp.top_n));

    for (const auto& m : mkts) {
        int mid = pmgate::market_id_from_name(m);
        for (const auto& per : periods) {
            for (const auto& ord : orders) {
                lb_reqs.push_back({m, mid, per, ord});
                std::string url = "https://data-api.polymarket.com/v2/leaderboard?category=" + m +
                                  "&time_period=" + per + "&order_by=" + ord + "&limit=" + std::to_string(per_n);
                lb_urls.push_back(url);
                lb_keys.push_back("lb_v11:" + m + ":" + per + ":" + ord + ":" + std::to_string(per_n));
            }
        }
    }

    std::vector<std::string> lb_bodies;
    http.batch_get(lb_urls, lb_keys, &cache, now_ts, sp.streams, lb_bodies);

    std::unordered_map<std::string, LbWallet> wmap;
    wmap.reserve(lb_reqs.size() * 64);

    for (size_t i = 0; i < lb_reqs.size(); ++i) {
        if (lb_bodies[i].empty()) continue;
        const int mid = lb_reqs[i].mid;
        jscan::parse_data_array(lb_bodies[i], [&](std::string_view body, size_t& p) {
            std::string addr, name;
            double pnl = 0.0, vol = 0.0;
            int rank = 999999;
            while (p < body.size()) {
                jscan::skip_ws(body, p);
                if (p >= body.size() || body[p] == '}') { ++p; break; }
                if (body[p] == ',') { ++p; continue; }
                auto k = jscan::read_str(body, p);
                jscan::skip_ws(body, p);
                if (p < body.size() && body[p] == ':') ++p;
                jscan::skip_ws(body, p);
                if (k == "user_id" || k == "proxy_wallet" || k == "address") addr = to_lower_ascii(jscan::read_str(body, p));
                else if (k == "user_name" || k == "name") name = std::string(jscan::read_str(body, p));
                else if (k == "pnl" || k == "total_pnl") pnl = jscan::read_num(body, p);
                else if (k == "volume" || k == "vol") vol = jscan::read_num(body, p);
                else if (k == "rank") rank = static_cast<int>(jscan::read_num(body, p, 999999));
                else jscan::skip_val(body, p);
            }
            if (!is_evm_addr(addr)) return;
            auto& w = wmap[addr];
            if (w.addr.empty()) {
                w.addr = addr;
                w.name = name.empty() ? addr.substr(0, 10) : name;
                w.pnl = pnl;
                w.vol = vol;
                w.best_rank = rank;
                w.primary_mid = mid;
            } else {
                if (pnl > w.pnl) { w.pnl = pnl; w.primary_mid = mid; }
                if (vol > w.vol) w.vol = vol;
                if (rank < w.best_rank) w.best_rank = rank;
                if (w.name.size() <= 10 && !name.empty()) w.name = name;
            }
            w.market_bits |= (1u << mid);
            w.pv = (w.vol > 1e-6) ? (w.pnl / w.vol) : 0.0;
        });
    }

    const int total_lb = static_cast<int>(wmap.size());
    std::vector<LbWallet> s1_pass;
    std::vector<EvaluatedWallet> rejected;
    s1_pass.reserve(wmap.size());
    int drop_s1 = 0;

    for (auto& [addr, w] : wmap) {
        const auto& spec = pmgate::SPECS[w.primary_mid];
        if (w.pnl >= spec.min_pnl && w.pv >= spec.min_pv) {
            s1_pass.push_back(std::move(w));
        } else {
            ++drop_s1;
            EvaluatedWallet ew;
            ew.lb = std::move(w);
            ew.drop_stage = "Chặng 1 (PnL/PV)";
            rejected.push_back(std::move(ew));
        }
    }
    std::sort(s1_pass.begin(), s1_pass.end(), [](const LbWallet& a, const LbWallet& b) { return a.pnl > b.pnl; });

    // ==================== STAGE 2 (TIER 1): PARALLEL HTTP/2 ACTIVITY WAVE ====================
    emit_progress(0.28, "⚡ Chặng 2: Kiểm tra Freshness & No-Sell (" + std::to_string(s1_pass.size()) + " ví, HTTP/2 multiplex)...");

    std::vector<std::string> t1_urls, t1_keys;
    t1_urls.reserve(s1_pass.size());
    t1_keys.reserve(s1_pass.size());
    for (const auto& w : s1_pass) {
        t1_urls.push_back("https://data-api.polymarket.com/v2/activity?user=" + w.addr + "&type=TRADE&limit=100");
        t1_keys.push_back("act100_v11:" + w.addr);
    }
    std::vector<std::string> t1_bodies;
    http.batch_get(t1_urls, t1_keys, &cache, now_ts, sp.streams, t1_bodies);

    std::vector<LbWallet> t1_pass;
    std::vector<Tier1Info> t1_meta;
    int drop_t1 = 0;

    for (size_t i = 0; i < s1_pass.size(); ++i) {
        const auto& spec = pmgate::SPECS[s1_pass[i].primary_mid];
        int64_t latest_buy = 0;
        int buys = 0, sells = 0;
        if (!t1_bodies[i].empty()) {
            jscan::parse_data_array(t1_bodies[i], [&](std::string_view body, size_t& p) {
                int64_t ts = 0;
                std::string side;
                while (p < body.size()) {
                    jscan::skip_ws(body, p);
                    if (p >= body.size() || body[p] == '}') { ++p; break; }
                    if (body[p] == ',') { ++p; continue; }
                    auto k = jscan::read_str(body, p);
                    jscan::skip_ws(body, p);
                    if (p < body.size() && body[p] == ':') ++p;
                    jscan::skip_ws(body, p);
                    if (k == "timestamp") ts = static_cast<int64_t>(jscan::read_num(body, p));
                    else if (k == "side") side = std::string(jscan::read_str(body, p));
                    else jscan::skip_val(body, p);
                }
                if (side == "BUY") { ++buys; if (ts > latest_buy) latest_buy = ts; }
                else if (side == "SELL") { ++sells; }
            });
        }
        double age_d = (latest_buy > 0) ? (static_cast<double>(now_ts - latest_buy) / 86400.0) : 999.0;
        double ns_pct = (buys + sells > 0) ? (100.0 * static_cast<double>(buys) / static_cast<double>(buys + sells)) : 0.0;
        if (age_d <= spec.max_buy_age_d && ns_pct >= spec.min_nosell_pct) {
            t1_pass.push_back(s1_pass[i]);
            t1_meta.push_back({true, age_d, ns_pct, ""});
        } else {
            ++drop_t1;
            EvaluatedWallet ew;
            ew.lb = s1_pass[i];
            ew.no_sell_pct = ns_pct;
            ew.drop_stage = age_d > spec.max_buy_age_d ? "Chặng 2 (BUY cũ)" : "Chặng 2 (Bán non)";
            rejected.push_back(std::move(ew));
        }
    }

    // ==================== STAGE 3 (TIER 2): SETTLED SNAPSHOT & 30D BOT CAP ====================
    emit_progress(0.52, "⚡ Chặng 3: Snapshot kèo đóng & lọc Bot 30d (" + std::to_string(t1_pass.size()) + " ví)...");

    std::vector<std::string> t2_urls, t2_keys;
    t2_urls.reserve(t1_pass.size());
    t2_keys.reserve(t1_pass.size());
    for (const auto& w : t1_pass) {
        t2_urls.push_back("https://data-api.polymarket.com/v2/positions?user=" + w.addr + "&status=CLOSED&limit=500&sort_by=TIMESTAMP&sort_direction=DESC");
        t2_keys.push_back("cl500_p0_v11:" + w.addr);
    }
    std::vector<std::string> t2_bodies;
    http.batch_get(t2_urls, t2_keys, &cache, now_ts, sp.streams, t2_bodies);

    struct T3Wallet {
        LbWallet lb;
        Tier1Info t1;
        std::vector<std::string> closed_pages;
        std::string next_cursor;
    };
    std::vector<T3Wallet> t3_list;
    int drop_t2 = 0;

    for (size_t i = 0; i < t1_pass.size(); ++i) {
        const auto& spec = pmgate::SPECS[t1_pass[i].primary_mid];
        int cnt_total = 0, cnt_30d = 0;
        std::string next_cur;
        if (!t2_bodies[i].empty()) {
            next_cur = jscan::parse_data_array(t2_bodies[i], [&](std::string_view body, size_t& p) {
                int64_t ts = 0;
                while (p < body.size()) {
                    jscan::skip_ws(body, p);
                    if (p >= body.size() || body[p] == '}') { ++p; break; }
                    if (body[p] == ',') { ++p; continue; }
                    auto k = jscan::read_str(body, p);
                    jscan::skip_ws(body, p);
                    if (p < body.size() && body[p] == ':') ++p;
                    jscan::skip_ws(body, p);
                    if (k == "last_event_at") ts = static_cast<int64_t>(jscan::read_num(body, p));
                    else jscan::skip_val(body, p);
                }
                ++cnt_total;
                if (ts >= cut_30d) ++cnt_30d;
            });
        }
        if (cnt_total >= 15 && cnt_30d <= spec.max_30d_mkts) {
            T3Wallet tw;
            tw.lb = t1_pass[i];
            tw.t1 = t1_meta[i];
            tw.closed_pages.push_back(std::move(t2_bodies[i]));
            tw.next_cursor = std::move(next_cur);
            t3_list.push_back(std::move(tw));
        } else {
            ++drop_t2;
            EvaluatedWallet ew;
            ew.lb = t1_pass[i];
            ew.no_sell_pct = t1_meta[i].no_sell_pct;
            ew.drop_stage = cnt_total < 15 ? "Chặng 3 (Ít kèo đóng)" : "Chặng 3 (Bot > cap 30d)";
            rejected.push_back(std::move(ew));
        }
    }

    // ==================== STAGE 4 (TIER 3): PARALLEL PAGINATION + OPEN + FTLC SOA EVAL ====================
    emit_progress(0.72, "⚡ Chặng 4: Kiểm toán sâu & FTLC SoA/pmgate (" + std::to_string(t3_list.size()) + " ví)...");

    // Parallel OPEN + REDEEMABLE_LOST (Anti-Ghost-Loss!) positions wave in 1 round-trip
    std::vector<std::string> op_urls, op_keys;
    op_urls.reserve(t3_list.size() * 2);
    op_keys.reserve(t3_list.size() * 2);
    for (const auto& tw : t3_list) {
        op_urls.push_back("https://data-api.polymarket.com/v2/positions?user=" + tw.lb.addr + "&status=OPEN&limit=200");
        op_keys.push_back("op200_v11:" + tw.lb.addr);
    }
    for (const auto& tw : t3_list) {
        op_urls.push_back("https://data-api.polymarket.com/v2/positions?user=" + tw.lb.addr + "&status=REDEEMABLE_LOST&limit=200");
        op_keys.push_back("rl200_v12:" + tw.lb.addr);
    }
    std::vector<std::string> op_bodies;
    http.batch_get(op_urls, op_keys, &cache, now_ts, sp.streams, op_bodies);
    for (size_t i = 0; i < t3_list.size(); ++i) {
        size_t rl_idx = t3_list.size() + i;
        if (rl_idx < op_bodies.size() && !op_bodies[rl_idx].empty()) {
            t3_list[i].closed_pages.push_back(std::move(op_bodies[rl_idx]));
        }
    }

    // Parallel batched closed-position pagination (up to 7 extra pages = 800 closed positions per wallet)
    for (int pg = 1; pg <= 2; ++pg) {
        std::vector<size_t> need_idx;
        std::vector<std::string> pg_urls, pg_keys;
        for (size_t i = 0; i < t3_list.size(); ++i) {
            if (!t3_list[i].next_cursor.empty()) {
                need_idx.push_back(i);
                pg_urls.push_back("https://data-api.polymarket.com/v2/positions?user=" + t3_list[i].lb.addr +
                                  "&status=CLOSED&limit=500&sort_by=TIMESTAMP&sort_direction=DESC&cursor=" + http.url_encode(t3_list[i].next_cursor));
                pg_keys.push_back("cl500_p" + std::to_string(pg) + "_v11:" + t3_list[i].lb.addr + ":" + t3_list[i].next_cursor.substr(0, 16));
            }
        }
        if (need_idx.empty()) break;
        std::vector<std::string> pg_bodies;
        http.batch_get(pg_urls, pg_keys, &cache, now_ts, sp.streams, pg_bodies);
        for (size_t k = 0; k < need_idx.size(); ++k) {
            size_t idx = need_idx[k];
            if (pg_bodies[k].empty()) { t3_list[idx].next_cursor.clear(); continue; }
            int64_t min_ts = now_ts;
            int cnt = 0;
            std::string nc = jscan::parse_data_array(pg_bodies[k], [&](std::string_view body, size_t& p) {
                int64_t ts = now_ts;
                while (p < body.size()) {
                    jscan::skip_ws(body, p);
                    if (p >= body.size() || body[p] == '}') { ++p; break; }
                    if (body[p] == ',') { ++p; continue; }
                    auto key = jscan::read_str(body, p);
                    jscan::skip_ws(body, p);
                    if (p < body.size() && body[p] == ':') ++p;
                    jscan::skip_ws(body, p);
                    if (key == "last_event_at") ts = static_cast<int64_t>(jscan::read_num(body, p, static_cast<double>(now_ts)));
                    else jscan::skip_val(body, p);
                }
                if (ts < min_ts) min_ts = ts;
                ++cnt;
            });
            t3_list[idx].closed_pages.push_back(std::move(pg_bodies[k]));
            t3_list[idx].next_cursor = (cnt >= 500 && min_ts >= cut_win) ? std::move(nc) : std::string{};
        }
    }

    emit_progress(0.92, "⚡ FTLC SoA + pmgate + DFA Regex chấm điểm " + std::to_string(t3_list.size()) + " ví...");

    std::vector<EvaluatedWallet> candidates;
    candidates.reserve(t3_list.size());
    const int n_buckets = std::max(1, std::min(6, sp.window_days / 30));

    for (size_t i = 0; i < t3_list.size(); ++i) {
        auto& tw = t3_list[i];
        const int mid = tw.lb.primary_mid;
        const auto& spec = pmgate::SPECS[mid];

        // Open unrealized PnL + hedge detection
        double open_unr = 0.0;
        std::unordered_map<std::string, uint8_t> cond_sides;
        if (i < op_bodies.size() && !op_bodies[i].empty()) {
            jscan::parse_data_array(op_bodies[i], [&](std::string_view body, size_t& p) {
                double unr = 0.0;
                std::string cid;
                int oi = 0;
                while (p < body.size()) {
                    jscan::skip_ws(body, p);
                    if (p >= body.size() || body[p] == '}') { ++p; break; }
                    if (body[p] == ',') { ++p; continue; }
                    auto k = jscan::read_str(body, p);
                    jscan::skip_ws(body, p);
                    if (p < body.size() && body[p] == ':') ++p;
                    jscan::skip_ws(body, p);
                    if (k == "unrealized_pnl") unr = jscan::read_num(body, p);
                    else if (k == "condition_id") cid = std::string(jscan::read_str(body, p));
                    else if (k == "outcome_index") oi = static_cast<int>(jscan::read_num(body, p));
                    else jscan::skip_val(body, p);
                }
                open_unr += unr;
                if (!cid.empty()) cond_sides[cid] |= static_cast<uint8_t>(1u << (oi & 1));
            });
        }

        // Parse closed pages straight into FTLC `soa::Vector<PosSoA>`!
        soa::Vector<PosSoA> vec;
        vec.reserve(256);
        int hedged_conds = 0, total_conds = 0;
        std::unordered_map<std::string, uint8_t> cl_sides;

        struct EvAgg { double pnl = 0.0, cost = 0.0, weighted_p = 0.0, max_size = 0.0, sum_p = 0.0; int legs = 0; bool in_30d = false; };
        std::unordered_map<uint64_t, EvAgg> evmap;
        evmap.reserve(256);
        double bucket_pnl[6] = {0, 0, 0, 0, 0, 0};
        bool bucket_act[6] = {false, false, false, false, false, false};

        std::unordered_set<std::string> seen_pos_toks;
        seen_pos_toks.reserve(512);
        for (const auto& pg : tw.closed_pages) {
            jscan::parse_data_array(pg, [&](std::string_view body, size_t& p) {
                double total_size = 0.0, avg_price = 0.5, total_cost = 0.0, rpnl = 0.0, tpnl = 0.0, cur_price = 0.0;
                bool has_tpnl = false;
                int64_t ts = 0;
                bool redeemable = false;
                int oi = 0;
                std::string_view title, ev_slug, cid, tok_id;
                while (p < body.size()) {
                    jscan::skip_ws(body, p);
                    if (p >= body.size() || body[p] == '}') { ++p; break; }
                    if (body[p] == ',') { ++p; continue; }
                    auto k = jscan::read_str(body, p);
                    jscan::skip_ws(body, p);
                    if (p < body.size() && body[p] == ':') ++p;
                    jscan::skip_ws(body, p);
                    if (k == "total_size") total_size = jscan::read_num(body, p);
                    else if (k == "avg_price") avg_price = jscan::read_num(body, p, 0.5);
                    else if (k == "total_cost_usdc") total_cost = jscan::read_num(body, p);
                    else if (k == "realized_pnl") rpnl = jscan::read_num(body, p);
                    else if (k == "total_pnl") { tpnl = jscan::read_num(body, p); has_tpnl = true; }
                    else if (k == "current_price") cur_price = jscan::read_num(body, p);
                    else if (k == "last_event_at") ts = static_cast<int64_t>(jscan::read_num(body, p));
                    else if (k == "redeemable") redeemable = jscan::read_bool(body, p);
                    else if (k == "outcome_index") oi = static_cast<int>(jscan::read_num(body, p));
                    else if (k == "title") title = jscan::read_str(body, p);
                    else if (k == "event_slug") ev_slug = jscan::read_str(body, p);
                    else if (k == "condition_id") cid = jscan::read_str(body, p);
                    else if (k == "token_id") tok_id = jscan::read_str(body, p);
                    else jscan::skip_val(body, p);
                }
                if (ts < cut_win) return;
                if (!tok_id.empty() && !seen_pos_toks.insert(std::string(tok_id)).second) return;
                // Anti-Ghost-Loss: REDEEMABLE_LOST keeps realized_pnl=0 while total_pnl holds the true -100% loss
                if (redeemable && cur_price <= 0.01 && has_tpnl && tpnl < rpnl) rpnl = tpnl;
                double cost = std::max(total_cost, total_size * avg_price);
                if (cost < 0.5) return;

                // FTLC compile-time DFA regex auto-tags secondary markets!
                int cls = classify_title_dfa(title);
                if (cls < 9) tw.lb.market_bits |= (1u << cls);
                uint64_t eh = event_cluster_hash_dfa(ev_slug, title, mid);

                uint32_t fl = 0;
                if (rpnl > 0.0) fl |= 1u;
                if (avg_price >= 0.20 && avg_price <= 0.80) fl |= 2u;
                if (ts >= cut_30d) fl |= 4u;
                if (redeemable || cur_price >= 0.98 || cur_price <= 0.02) fl |= 8u;

                vec.push_back(PosSoA{cost, rpnl, avg_price, eh, ts, fl});

                auto& e = evmap[eh];
                double ep = (avg_price > 0.01 && avg_price < 0.99) ? avg_price : 0.5;
                e.pnl += rpnl;
                e.cost += cost;
                e.weighted_p += cost * ep;
                if (total_size > e.max_size) e.max_size = total_size;
                e.sum_p += ep;
                e.legs++;
                if (ts >= cut_30d) e.in_30d = true;

                int64_t age_s = now_ts - ts;
                if (age_s >= 0) {
                    int b = static_cast<int>(age_s / (30LL * 86400LL));
                    if (b >= 0 && b < n_buckets) { bucket_pnl[b] += rpnl; bucket_act[b] = true; }
                }
                if (!cid.empty()) cl_sides[std::string(cid)] |= static_cast<uint8_t>(1u << (oi & 1));
            });
        }

        for (const auto& [c, mask] : cl_sides) { ++total_conds; if (mask == 3) ++hedged_conds; }
        double hedge_pct = (total_conds > 0) ? (100.0 * static_cast<double>(hedged_conds) / static_cast<double>(total_conds)) : 0.0;

        // FTLC SoA columnar vectorized hot reduction!
        const HotSoAAccum acc = reduce_pos_soa_hot(
            vec.cost().data(), vec.pnl().data(), vec.avg_price().data(), vec.flags().data(), vec.size()
        );

        std::vector<double> ev_pnls;
        ev_pnls.reserve(evmap.size());
        double ev_exp = 0.0, ev_var = 0.0, ev_act = 0.0, ev_edge_num = 0.0;
        int ev_30d = 0;
        for (const auto& [h, e] : evmap) {
            ev_pnls.push_back(e.pnl);
            if (e.in_30d) ++ev_30d;
            double p_ev = (spec.mutually_exclusive && e.max_size > 1e-6)
                ? std::fmin(0.95, std::fmax(0.05, e.cost / e.max_size))
                : std::fmin(0.95, std::fmax(0.05, e.cost > 1e-6 ? (e.weighted_p / e.cost) : (e.sum_p / std::max(1, e.legs))));
            double won = (e.pnl > 0.0) ? 1.0 : 0.0;
            ev_exp += p_ev;
            ev_var += p_ev * (1.0 - p_ev);
            ev_act += won;
            ev_edge_num += (won - p_ev);
        }

        const int n_ev = static_cast<int>(evmap.size());
        const double ev_z = (ev_var > 1e-6) ? ((ev_act - ev_exp) / std::sqrt(ev_var)) : 0.0;
        const double edge_pct = (n_ev > 0) ? (100.0 * ev_edge_num / static_cast<double>(n_ev)) : 0.0;
        const double roi_pct = (acc.total_cost > 1e-6) ? (100.0 * acc.total_pnl / acc.total_cost) : 0.0;
        const double core_pct = (acc.total_cost > 1e-6) ? (100.0 * acc.core_cost / acc.total_cost) : 0.0;
        const double redeem_pct = (acc.count_total > 0) ? (100.0 * static_cast<double>(acc.redeem_cnt) / static_cast<double>(acc.count_total)) : 0.0;

        std::sort(ev_pnls.begin(), ev_pnls.end(), std::greater<double>());
        double top5 = 0.0;
        for (size_t k = 0; k < std::min<size_t>(5, ev_pnls.size()); ++k) if (ev_pnls[k] > 0.0) top5 += ev_pnls[k];
        const double ex5_pnl = acc.total_pnl - top5;
        const double ex5_pct = (acc.total_pnl > 1e-6) ? (100.0 * ex5_pnl / acc.total_pnl) : 0.0;

        int st_pos = 0, st_act = 0;
        for (int b = 0; b < n_buckets; ++b) if (bucket_act[b]) { ++st_act; if (bucket_pnl[b] > 0.0) ++st_pos; }
        const double open_loss_pct = (open_unr < 0.0 && acc.total_pnl > 1e-6) ? (100.0 * (-open_unr) / acc.total_pnl) : 0.0;

        // 4-Gate check using FTLC `pmgate` compiled market spec
        const bool g1 = (n_ev >= spec.min_events) && (acc.total_cost >= 1500.0) && (acc.count_total >= 35);
        const bool g2 = (tw.t1.no_sell_pct >= spec.min_nosell_pct) && (redeem_pct >= 50.0);
        const bool g3 = (roi_pct >= spec.min_roi) && (edge_pct >= spec.min_edge) && (ev_z >= spec.min_z);
        const bool g4 = (core_pct >= spec.min_core_pct) && (hedge_pct <= spec.max_hedge_pct) &&
                        (ex5_pct >= 10.0) && (open_loss_pct <= spec.max_open_loss_pct);

        EvaluatedWallet ew;
        ew.lb = tw.lb;
        ew.total_cost = acc.total_cost;
        ew.total_pnl = acc.total_pnl;
        ew.roi_pct = roi_pct;
        ew.edge_pct = edge_pct;
        ew.event_z = ev_z;
        ew.ex5_pnl = ex5_pnl;
        ew.ex5_pct = ex5_pct;
        ew.core_pct = core_pct;
        ew.no_sell_pct = tw.t1.no_sell_pct;
        ew.redeem_pct = redeem_pct;
        ew.pnl_30d = acc.pnl_30d;
        ew.roi_30d = (acc.cost_30d > 1e-6) ? (100.0 * acc.pnl_30d / acc.cost_30d) : 0.0;
        ew.avg_size_30d = (acc.count_30d > 0) ? (acc.cost_30d / acc.count_30d) : 0.0;
        ew.hedge_pct = hedge_pct;
        ew.open_pnl = open_unr;
        ew.open_loss_pct = open_loss_pct;
        ew.events_count = n_ev;
        ew.events_30d = ev_30d;
        ew.markets_count = acc.count_total;
        ew.markets_30d = acc.count_30d;
        ew.streak_30d = st_pos;
        ew.streak_total = st_act;
        ew.gate_mask = (g1 ? 1 : 0) | (g2 ? 2 : 0) | (g3 ? 4 : 0) | (g4 ? 8 : 0);
        ew.gates_passed = (g1 ? 1 : 0) + (g2 ? 1 : 0) + (g3 ? 1 : 0) + (g4 ? 1 : 0);
        ew.alpha_score = pmgate::eval_alpha_score(
            mid, ev_z, edge_pct, roi_pct, ex5_pct, core_pct,
            hedge_pct, open_loss_pct, static_cast<double>(st_pos),
            static_cast<double>(n_ev), tw.t1.no_sell_pct, acc.total_pnl
        );

        std::string wtxt;
        if (!g1) wtxt += "L1(Ev=" + std::to_string(n_ev) + ") ";
        if (!g2) wtxt += "L2(NoSell=" + std::to_string(static_cast<int>(tw.t1.no_sell_pct)) + "%) ";
        if (!g3) wtxt += "L3(Z=" + std::to_string(ev_z).substr(0, 4) + ") ";
        if (!g4) wtxt += "L4(Core=" + std::to_string(static_cast<int>(core_pct)) + "%/Hdg=" + std::to_string(static_cast<int>(hedge_pct)) + "%) ";
        ew.warnings = wtxt;

        if (ew.gates_passed >= 3) candidates.push_back(std::move(ew));
        else {
            ew.drop_stage = "Chặng 4 (" + std::to_string(ew.gates_passed) + "/4 lưới)";
            rejected.push_back(std::move(ew));
        }
    }

    // Sort candidates by (gates_passed desc, alpha_score desc, event_z desc)
    std::sort(candidates.begin(), candidates.end(), [](const EvaluatedWallet& a, const EvaluatedWallet& b) {
        if (a.gates_passed != b.gates_passed) return a.gates_passed > b.gates_passed;
        if (std::fabs(a.alpha_score - b.alpha_score) > 0.01) return a.alpha_score > b.alpha_score;
        return a.event_z > b.event_z;
    });

    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const double emax_z = calc_emax_z(std::max(2, total_lb));
    const double fwer_z = calc_fwer_z(std::max(2, total_lb), 0.05);

    int pass4 = 0, pass3 = 0;
    for (const auto& c : candidates) { if (c.gates_passed == 4) ++pass4; else ++pass3; }

    auto format_markets = [](uint32_t bits) -> std::string {
        std::string out = "[";
        bool first = true;
        for (int m = 0; m < pmgate::MARKET_COUNT; ++m) {
            if (bits & (1u << m)) {
                if (!first) out += ",";
                first = false;
                out += "\""; out += pmgate::SPECS[m].name; out += "\"";
            }
        }
        out += "]";
        return out;
    };

    // Emit final JSON result line
    std::ostringstream oss;
    oss << "{\"type\":\"result\",\"engine\":\"FTLC-0.6.1 (soa·re·pmgate·sql·toml·layout) + HTTP/2 Multiplex\","
        << "\"elapsed\":" << elapsed << ",\"total_lb\":" << total_lb
        << ",\"drop_s1\":" << drop_s1 << ",\"drop_t1\":" << drop_t1 << ",\"drop_t2\":" << drop_t2
        << ",\"t3_audited\":" << t3_list.size() << ",\"pass4\":" << pass4 << ",\"pass3\":" << pass3
        << ",\"emax_z\":" << emax_z << ",\"fwer_z\":" << fwer_z
        << ",\"rate_429\":" << http.rate_429 << ",\"http_calls\":" << http.http_calls
        << ",\"cache_hits\":" << http.cache_hits << ",\"cached\":" << cache.count()
        << ",\"markets_scanned\":[";
    for (size_t i = 0; i < mkts.size(); ++i) {
        if (i) oss << ",";
        oss << "\"" << json_esc(mkts[i]) << "\"";
    }
    oss << "],\"candidates\":[";
    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        if (i) oss << ",";
        oss << "{\"addr\":\"" << c.lb.addr << "\",\"name\":\"" << json_esc(c.lb.name)
            << "\",\"primary_market\":\"" << pmgate::SPECS[c.lb.primary_mid].name
            << "\",\"markets\":" << format_markets(c.lb.market_bits)
            << ",\"gates\":" << c.gates_passed << ",\"gate_mask\":" << c.gate_mask
            << ",\"alpha_score\":" << c.alpha_score
            << ",\"pnl\":" << c.total_pnl << ",\"lb_pnl\":" << c.lb.pnl
            << ",\"roi\":" << c.roi_pct << ",\"edge\":" << c.edge_pct
            << ",\"z\":" << c.event_z << ",\"z_delta\":" << (c.event_z - emax_z)
            << ",\"ex5_pnl\":" << c.ex5_pnl << ",\"ex5_pct\":" << c.ex5_pct
            << ",\"pnl_30d\":" << c.pnl_30d << ",\"roi_30d\":" << c.roi_30d
            << ",\"size_30d\":" << c.avg_size_30d
            << ",\"streak\":\"" << c.streak_30d << "/" << c.streak_total << "\""
            << ",\"events\":" << c.events_count << ",\"events_30d\":" << c.events_30d
            << ",\"markets_cnt\":" << c.markets_count << ",\"markets_30d\":" << c.markets_30d
            << ",\"no_sell\":" << c.no_sell_pct << ",\"redeem\":" << c.redeem_pct
            << ",\"core_pct\":" << c.core_pct << ",\"hedge_pct\":" << c.hedge_pct
            << ",\"open_pnl\":" << c.open_pnl << ",\"open_loss_pct\":" << c.open_loss_pct
            << ",\"warnings\":\"" << json_esc(c.warnings) << "\"}";
    }
    oss << "],\"rejected_count\":" << rejected.size() << ",\"rejected\":[";
    size_t rmax = std::min<size_t>(250, rejected.size());
    for (size_t i = 0; i < rmax; ++i) {
        const auto& r = rejected[i];
        if (i) oss << ",";
        oss << "{\"addr\":\"" << r.lb.addr << "\",\"name\":\"" << json_esc(r.lb.name)
            << "\",\"primary_market\":\"" << pmgate::SPECS[r.lb.primary_mid].name
            << "\",\"lb_pnl\":" << r.lb.pnl << ",\"z\":" << r.event_z
            << ",\"alpha_score\":" << r.alpha_score
            << ",\"stage\":\"" << json_esc(r.drop_stage) << "\"}";
    }
    oss << "]}\n";
    std::string out_line = oss.str();
    std::fwrite(out_line.data(), 1, out_line.size(), stdout);
    std::fflush(stdout);
}

static std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    size_t p = 0;
    while (p <= s.size()) {
        size_t c = s.find(',', p);
        std::string tok = (c == std::string::npos) ? s.substr(p) : s.substr(p, c - p);
        if (!tok.empty()) out.push_back(tok);
        if (c == std::string::npos) break;
        p = c + 1;
    }
    return out;
}

struct GeoInfo {
    std::string ip;
    std::string country;
    std::string region;
    bool blocked = false;
    bool ok = false;
};

static GeoInfo fetch_geoblock(Http2Reactor& http) {
    GeoInfo g;
    std::vector<std::string> urls = {"https://polymarket.com/api/geoblock"};
    std::vector<std::string> bodies;
    http.batch_get(urls, {}, nullptr, 0, 1, bodies);
    if (bodies.empty() || bodies[0].empty()) return g;
    std::string_view b = bodies[0];
    size_t p = b.find('{');
    if (p == std::string_view::npos) return g;
    ++p;
    while (p < b.size()) {
        jscan::skip_ws(b, p);
        if (p >= b.size() || b[p] == '}') break;
        if (b[p] == ',') { ++p; continue; }
        auto k = jscan::read_str(b, p);
        jscan::skip_ws(b, p);
        if (p < b.size() && b[p] == ':') ++p;
        jscan::skip_ws(b, p);
        if (k == "ip") g.ip = std::string(jscan::read_str(b, p));
        else if (k == "country") g.country = std::string(jscan::read_str(b, p));
        else if (k == "region") g.region = std::string(jscan::read_str(b, p));
        else if (k == "blocked") g.blocked = jscan::read_bool(b, p);
        else jscan::skip_val(b, p);
    }
    g.ok = !g.ip.empty() || !g.country.empty();
    return g;
}

static void run_clob_scan(int limit, Http2Reactor& http) {
    auto t0 = std::chrono::steady_clock::now();
    limit = std::max(5, std::min(30, limit));
    std::vector<std::string> gurls = {
        "https://gamma-api.polymarket.com/markets?closed=false&active=true&order=volume24hr&ascending=false&limit=" + std::to_string(limit)
    };
    std::vector<std::string> gbodies;
    http.batch_get(gurls, {}, nullptr, 0, 1, gbodies);

    struct ClobMkt {
        std::string question;
        std::string slug;
        std::string yes_token;
        double vol24 = 0.0;
        double liq = 0.0;
    };
    std::vector<ClobMkt> mkts;

    if (!gbodies.empty() && !gbodies[0].empty()) {
        std::string_view b = gbodies[0];
        size_t p = b.find('[');
        if (p != std::string_view::npos) {
            ++p;
            while (p < b.size()) {
                jscan::skip_ws(b, p);
                if (p >= b.size() || b[p] == ']') break;
                if (b[p] == ',') { ++p; continue; }
                if (b[p] != '{') { jscan::skip_val(b, p); continue; }
                ++p;
                ClobMkt m;
                std::string raw_tokens;
                while (p < b.size()) {
                    jscan::skip_ws(b, p);
                    if (p >= b.size() || b[p] == '}') { ++p; break; }
                    if (b[p] == ',') { ++p; continue; }
                    auto k = jscan::read_str(b, p);
                    jscan::skip_ws(b, p);
                    if (p < b.size() && b[p] == ':') ++p;
                    jscan::skip_ws(b, p);
                    if (k == "question") m.question = std::string(jscan::read_str(b, p));
                    else if (k == "slug") m.slug = std::string(jscan::read_str(b, p));
                    else if (k == "volume24hr") m.vol24 = jscan::read_num(b, p);
                    else if (k == "liquidityNum" || k == "liquidity") m.liq = jscan::read_num(b, p);
                    else if (k == "clobTokenIds") raw_tokens = std::string(jscan::read_str(b, p));
                    else jscan::skip_val(b, p);
                }
                // Extract first token ID from JSON-escaped array string like "[\"12345\",\"67890\"]"
                size_t q1 = raw_tokens.find("\\\"");
                if (q1 != std::string::npos) {
                    size_t q2 = raw_tokens.find("\\\"", q1 + 2);
                    if (q2 != std::string::npos) m.yes_token = raw_tokens.substr(q1 + 2, q2 - q1 - 2);
                }
                if (!m.question.empty() && !m.yes_token.empty()) mkts.push_back(std::move(m));
            }
        }
    }

    std::vector<std::string> burls;
    burls.reserve(mkts.size());
    for (const auto& m : mkts) {
        burls.push_back("https://clob.polymarket.com/book?token_id=" + http.url_encode(m.yes_token));
    }
    std::vector<std::string> bbodies;
    http.batch_get(burls, {}, nullptr, 0, 16, bbodies);

    auto parse_side_top = [](std::string_view b, std::string_view side_key, bool is_bid, double& best_px, double& depth_usd) {
        best_px = is_bid ? 0.0 : 1.0;
        depth_usd = 0.0;
        std::string needle = "\"" + std::string(side_key) + "\":[";
        size_t pos = b.find(needle);
        if (pos == std::string_view::npos) return;
        size_t p = pos + needle.size();
        int levels = 0;
        while (p < b.size() && levels < 5) {
            jscan::skip_ws(b, p);
            if (p >= b.size() || b[p] == ']') break;
            if (b[p] == ',') { ++p; continue; }
            if (b[p] != '{') { jscan::skip_val(b, p); continue; }
            ++p;
            double px = 0.0, sz = 0.0;
            while (p < b.size()) {
                jscan::skip_ws(b, p);
                if (p >= b.size() || b[p] == '}') { ++p; break; }
                if (b[p] == ',') { ++p; continue; }
                auto k = jscan::read_str(b, p);
                jscan::skip_ws(b, p);
                if (p < b.size() && b[p] == ':') ++p;
                jscan::skip_ws(b, p);
                if (k == "price") {
                    if (p < b.size() && b[p] == '"') px = std::atof(std::string(jscan::read_str(b, p)).c_str());
                    else px = jscan::read_num(b, p);
                } else if (k == "size") {
                    if (p < b.size() && b[p] == '"') sz = std::atof(std::string(jscan::read_str(b, p)).c_str());
                    else sz = jscan::read_num(b, p);
                } else jscan::skip_val(b, p);
            }
            if (px > 0.0) {
                if (is_bid) { if (px > best_px) best_px = px; }
                else { if (px < best_px) best_px = px; }
                depth_usd += px * sz;
                ++levels;
            }
        }
    };

    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::ostringstream oss;
    oss << "{\"type\":\"clob_result\",\"elapsed\":" << elapsed << ",\"count\":" << mkts.size() << ",\"books\":[";
    for (size_t i = 0; i < mkts.size(); ++i) {
        double bid = 0.0, bid_d = 0.0, ask = 1.0, ask_d = 0.0;
        if (i < bbodies.size() && !bbodies[i].empty()) {
            parse_side_top(bbodies[i], "bids", true, bid, bid_d);
            parse_side_top(bbodies[i], "asks", false, ask, ask_d);
        }
        double spread_bps = (ask > bid && ask < 1.0 && bid > 0.0) ? ((ask - bid) * 10000.0) : 0.0;
        if (i) oss << ",";
        oss << "{\"question\":\"" << json_esc(mkts[i].question)
            << "\",\"slug\":\"" << json_esc(mkts[i].slug)
            << "\",\"vol24\":" << mkts[i].vol24
            << ",\"bid\":" << bid << ",\"ask\":" << ask
            << ",\"spread_bps\":" << spread_bps
            << ",\"bid_depth\":" << bid_d << ",\"ask_depth\":" << ask_d << "}";
    }
    oss << "]}\n";
    std::string out = oss.str();
    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fflush(stdout);
}

#include "pm_deep_backtest.hpp"
#include "pm_v932_parity.hpp"

int main(int argc, char** argv) {
    DynLibs lib;
    if (!lib.init()) {
        std::fprintf(stderr, "FTLC -fdlopen failed to load libcurl/libsqlite3/libz\n");
        return 1;
    }

    ScanParams sp;
    std::string db_path = "data/wallet_finder_v11.sqlite";
    bool daemon = false;
    bool only_geoblock = false;
    bool only_clob = false;
    bool dump_all_t3 = false;
    std::string analyze_addr;
    int analyze_lag = 300;
    double analyze_slip = 50.0;
    double analyze_stake = 100.0;

    std::vector<std::string> args_utf8;
#ifdef _WIN32
    {
        int wargc = 0;
        LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        if (wargv && wargc > 0) {
            args_utf8.reserve(wargc);
            for (int i = 0; i < wargc; ++i) {
                int len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
                if (len > 1) {
                    std::string u8(static_cast<size_t>(len - 1), '\0');
                    WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, u8.data(), len, nullptr, nullptr);
                    args_utf8.push_back(std::move(u8));
                } else {
                    args_utf8.emplace_back();
                }
            }
            LocalFree(wargv);
        }
    }
#else
    args_utf8.reserve(argc);
    for (int i = 0; i < argc; ++i) args_utf8.emplace_back(argv[i]);
#endif
    const int narg = static_cast<int>(args_utf8.size());
    for (int i = 1; i < narg; ++i) {
        const std::string& a = args_utf8[i];
        if (a == "--daemon") daemon = true;
        else if (a == "--geoblock") only_geoblock = true;
        else if (a == "--clob-scan") only_clob = true;
        else if (a == "--dump-all-t3") dump_all_t3 = true;
        else if (a == "--analyze" && i + 1 < narg) analyze_addr = args_utf8[++i];
        else if (a == "--lag" && i + 1 < narg) analyze_lag = std::atoi(args_utf8[++i].c_str());
        else if (a == "--slip" && i + 1 < narg) analyze_slip = std::atof(args_utf8[++i].c_str());
        else if (a == "--stake" && i + 1 < narg) analyze_stake = std::atof(args_utf8[++i].c_str());
        else if ((a == "--markets" || a == "--category") && i + 1 < narg) sp.markets = split_csv(args_utf8[++i]);
        else if (a == "--range" && i + 1 < narg) sp.range = args_utf8[++i];
        else if (a == "--order" && i + 1 < narg) sp.order = args_utf8[++i];
        else if (a == "--top" && i + 1 < narg) sp.top_n = std::atoi(args_utf8[++i].c_str());
        else if (a == "--window" && i + 1 < narg) sp.window_days = std::atoi(args_utf8[++i].c_str());
        else if ((a == "--streams" || a == "--workers") && i + 1 < narg) sp.streams = std::atoi(args_utf8[++i].c_str());
        else if (a == "--merge-vol" && i + 1 < narg) sp.merge_vol = (std::atoi(args_utf8[++i].c_str()) != 0);
        else if (a == "--db" && i + 1 < narg) db_path = args_utf8[++i];
    }

    TwoLayerCache cache;
    cache.open(&lib, db_path);
    Http2Reactor http;
    if (!http.init(&lib, std::max(16, sp.streams), ENGINE_CFG.max_host_connections)) {
        std::fprintf(stderr, "Http2Reactor init failed\n");
        return 2;
    }

    if (only_geoblock) {
        auto g = fetch_geoblock(http);
        std::printf("{\"type\":\"geoblock\",\"ok\":%s,\"ip\":\"%s\",\"country\":\"%s\",\"region\":\"%s\",\"blocked\":%s,\"proxy\":\"%s\"}\n",
                    g.ok ? "true" : "false", g.ip.c_str(), g.country.c_str(), g.region.c_str(),
                    g.blocked ? "true" : "false", lib.win_proxy.c_str());
        std::fflush(stdout);
        return 0;
    }
    if (only_clob) {
        run_clob_scan(20, http);
        return 0;
    }
    if (!analyze_addr.empty()) {
        run_deep_analyze(analyze_addr, analyze_lag, analyze_slip, analyze_stake, http, cache);
        return 0;
    }

    if (!daemon) {
        v932::run_scan_v932(sp, http, cache, dump_all_t3);
        return 0;
    }

    // Persistent Warm Daemon Mode: keeps HTTP/2 TLS pool + RAM cache hot across scans!
    auto geo = fetch_geoblock(http);
    std::printf("{\"type\":\"ready\",\"cached\":%lld,\"streams\":%d,\"markets\":%d,\"ip\":\"%s\",\"country\":\"%s\",\"region\":\"%s\",\"blocked\":%s,\"proxy\":\"%s\"}\n",
                static_cast<long long>(cache.count()), ENGINE_CFG.max_concurrent_streams, pmgate::MARKET_COUNT,
                geo.ip.c_str(), geo.country.c_str(), geo.region.c_str(),
                geo.blocked ? "true" : "false", lib.win_proxy.c_str());
    std::fflush(stdout);

    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        if (line.contains("\"cache_stats\"")) {
            std::printf("{\"type\":\"cache_stats\",\"cached\":%lld,\"ram\":%zu}\n",
                        static_cast<long long>(cache.count()), cache.ram.size());
            std::fflush(stdout);
            continue;
        }
        if (line.contains("\"cache_clear\"")) {
            cache.clear();
            std::printf("{\"type\":\"cache_clear\",\"ok\":true,\"cached\":0}\n");
            std::fflush(stdout);
            continue;
        }
        if (line.contains("\"geoblock\"")) {
            auto g = fetch_geoblock(http);
            std::printf("{\"type\":\"geoblock\",\"ok\":%s,\"ip\":\"%s\",\"country\":\"%s\",\"region\":\"%s\",\"blocked\":%s,\"proxy\":\"%s\"}\n",
                        g.ok ? "true" : "false", g.ip.c_str(), g.country.c_str(), g.region.c_str(),
                        g.blocked ? "true" : "false", lib.win_proxy.c_str());
            std::fflush(stdout);
            continue;
        }
        if (line.rfind("CLOB_SCAN|", 0) == 0) {
            int lim = std::atoi(line.c_str() + 10);
            run_clob_scan(lim > 0 ? lim : 20, http);
            continue;
        }
        // DEEP_ANALYZE|<addr>|<lag_sec>|<slip_bps>|<copy_stake>
        if (line.rfind("DEEP_ANALYZE|", 0) == 0) {
            std::vector<std::string> parts;
            size_t p = 0;
            while (p <= line.size()) {
                size_t b = line.find('|', p);
                parts.push_back(b == std::string::npos ? line.substr(p) : line.substr(p, b - p));
                if (b == std::string::npos) break;
                p = b + 1;
            }
            if (parts.size() >= 2 && !parts[1].empty()) {
                int lag_s = (parts.size() >= 3) ? std::atoi(parts[2].c_str()) : 300;
                double slip_b = (parts.size() >= 4) ? std::atof(parts[3].c_str()) : 50.0;
                double stake_u = (parts.size() >= 5) ? std::atof(parts[4].c_str()) : 100.0;
                run_deep_analyze(parts[1], lag_s, slip_b, stake_u, http, cache);
            }
            continue;
        }
        // Parse lightweight scan command: SCAN|MARKETS|RANGE|ORDER|TOP|WINDOW|STREAMS|MERGE_VOL
        if (line.rfind("SCAN|", 0) == 0) {
            std::vector<std::string> parts;
            size_t p = 0;
            while (p <= line.size()) {
                size_t b = line.find('|', p);
                parts.push_back(b == std::string::npos ? line.substr(p) : line.substr(p, b - p));
                if (b == std::string::npos) break;
                p = b + 1;
            }
            if (parts.size() >= 8) {
                ScanParams csp;
                csp.markets = split_csv(parts[1]);
                csp.range = parts[2];
                csp.order = parts[3];
                csp.top_n = std::atoi(parts[4].c_str());
                csp.window_days = std::atoi(parts[5].c_str());
                csp.streams = std::atoi(parts[6].c_str());
                csp.merge_vol = (std::atoi(parts[7].c_str()) != 0);
                v932::run_scan_v932(csp, http, cache, false);
            }
        }
    }
    return 0;
}
