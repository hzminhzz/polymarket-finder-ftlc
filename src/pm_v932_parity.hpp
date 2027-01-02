// Polymarket Pro Wallet Finder v9.3.2 — 100% Exact Mathematical Parity Engine (C++23 / HTTP/2 Multiplex)
// Matches Python v9.3.2 Unified Preset:
//   - All 4 settled statuses (CLOSED, REDEEMABLE, REDEEMABLE_LOST, MERGEABLE) + OPEN with STATUS_PRIORITY dedup
//   - Stage 2: BUY <= 7d (with TRADE/BUY fallback) & condition-level Quick No-Sell >= 60%
//   - Stage 3: >= 100 settled markets, Net PnL > 0, Bot 30d cap <= 600 unique markets
//   - Stage 4: Full pagination + BUY/SELL/SPLIT/MERGE activity join + Hold > 3.0h + Live(<1.5h) <= 20%
//   - Exact 4 Gates: Zero-Sell > 80% & REDEEM > 80%, ROI >= 5%, Cap-Edge >= +2.5%, Dollar-weighted Event-Z > 2.0
//     (with exact Weather mutually-exclusive discrete payout variance), Core 20-80c > 80%, >=85c <= 15%,
//     Hedge ($10 floor + SPLIT/MERGE) < 10%, exTop5 > 0, OPEN loss <= 35%.
#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace v932 {

static constexpr double MIN_NET_PNL = 1000.0;
static constexpr double MIN_PV_PCT = 3.0;
static constexpr double MAX_INACTIVE_DAYS = 7.0;
static constexpr double QUICK_NO_SELL_PCT = 60.0;
static constexpr int    MIN_MARKETS = 100;
static constexpr int    MAX_MARKETS_30D = 600;
static constexpr int    MAX_MARKETS_WINDOW = 5000;
static constexpr int    MAX_ACT_PAGES = 8;
static constexpr int    MIN_EVENTS = 25;
static constexpr int    MIN_ACT_MATCHED = 25;
static constexpr double MIN_HOLD_HOURS = 3.0;
static constexpr double LIVE_CUTOFF_HOURS = 1.5;
static constexpr double MAX_LIVE_CAP_PCT = 20.0;
static constexpr double MIN_ZERO_SELL_PCT = 80.0;
static constexpr double MIN_HOLD_REDEEM = 80.0;
static constexpr double MIN_TRUE_ROI = 5.0;
static constexpr double MIN_CAP_EDGE = 2.5;
static constexpr double MIN_EVENT_Z = 2.0;
static constexpr double MIN_CORE_BAND = 80.0;
static constexpr double MAX_HIGH_FAV = 15.0;
static constexpr double MAX_HEDGED_PCT = 10.0;
static constexpr double MAX_OPEN_LOSS_RATIO = 0.35;
static constexpr double HEDGE_MIN_USDC = 10.0;

static constexpr const char* SETTLED_STATUSES[4] = {
    "CLOSED", "REDEEMABLE", "REDEEMABLE_LOST", "MERGEABLE"
};

static inline std::string to_upper_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

static inline std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

static inline std::string_view trim_view(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && static_cast<unsigned char>(s[a]) <= ' ') ++a;
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= ' ') --b;
    return s.substr(a, b - a);
}

static inline std::string trim_sv(std::string_view s) {
    return std::string(trim_view(s));
}

enum PosStatus : uint8_t {
    PS_OTHER = 0,
    PS_OPEN = 1,
    PS_MERGEABLE = 2,
    PS_REDEEMABLE = 3,
    PS_REDEEMABLE_LOST = 4,
    PS_CLOSED = 5
};
static constexpr PosStatus SETTLED_STATUS_ENUM[4] = {
    PS_CLOSED, PS_REDEEMABLE, PS_REDEEMABLE_LOST, PS_MERGEABLE
};
enum ActType : uint8_t { AT_OTHER = 0, AT_TRADE = 1, AT_SPLIT = 2, AT_MERGE = 3 };
enum ActSide : uint8_t { AS_OTHER = 0, AS_BUY = 1, AS_SELL = 2 };

static inline bool ascii_ieq(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return false;
    }
    return true;
}

static inline PosStatus parse_pos_status(std::string_view s) {
    switch (s.size()) {
        case 4: return ascii_ieq(s, "OPEN") ? PS_OPEN : PS_OTHER;
        case 6: return ascii_ieq(s, "CLOSED") ? PS_CLOSED : PS_OTHER;
        case 9: return ascii_ieq(s, "MERGEABLE") ? PS_MERGEABLE : PS_OTHER;
        case 10: return ascii_ieq(s, "REDEEMABLE") ? PS_REDEEMABLE : PS_OTHER;
        case 15: return ascii_ieq(s, "REDEEMABLE_LOST") ? PS_REDEEMABLE_LOST : PS_OTHER;
        default: return PS_OTHER;
    }
}

static inline ActType parse_act_type(std::string_view s) {
    if (s.size() == 5) {
        unsigned char c0 = static_cast<unsigned char>(s[0]) & ~0x20u;
        if (c0 == 'T' && ascii_ieq(s, "TRADE")) return AT_TRADE;
        if (c0 == 'S' && ascii_ieq(s, "SPLIT")) return AT_SPLIT;
        if (c0 == 'M' && ascii_ieq(s, "MERGE")) return AT_MERGE;
    }
    return AT_OTHER;
}

static inline ActSide parse_act_side(std::string_view s) {
    if (s.size() == 3 && ascii_ieq(s, "BUY")) return AS_BUY;
    if (s.size() == 4 && ascii_ieq(s, "SELL")) return AS_SELL;
    return AS_OTHER;
}

struct SmallLower {
    char buf[24];
    uint8_t len = 0;
    void assign(std::string_view v) {
        const size_t n = v.size() < 24 ? v.size() : 24;
        len = static_cast<uint8_t>(n);
        for (size_t i = 0; i < n; ++i) {
            unsigned char c = static_cast<unsigned char>(v[i]);
            buf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : static_cast<char>(c);
        }
    }
    bool empty() const { return len == 0; }
    std::string_view sv() const { return std::string_view(buf, len); }
};

struct DedupKey {
    bool is_tk;
    std::string_view k1;
    std::string_view k2;
    bool operator==(const DedupKey& o) const noexcept {
        return is_tk == o.is_tk && k1 == o.k1 && k2 == o.k2;
    }
};
struct DedupKeyHash {
    size_t operator()(const DedupKey& d) const noexcept {
        size_t h = std::hash<std::string_view>{}(d.k1) ^ (d.is_tk ? 0x9e3779b97f4a7c15ULL : 0ULL);
        if (!d.is_tk) h ^= std::hash<std::string_view>{}(d.k2) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

static inline bool parse_uint_digits(const char* p, size_t n, int& out) {
    int v = 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned c = static_cast<unsigned>(static_cast<unsigned char>(p[i]) - '0');
        if (c > 9u) return false;
        v = v * 10 + static_cast<int>(c);
    }
    out = v;
    return true;
}

// Zero-alloc portable UTC mktime (matches Python datetime.fromisoformat(..., UTC).timestamp())
static inline double parse_iso_utc(std::string_view s) {
    if (s.size() < 10) return -1.0;
    const char* d = s.data();
    int Y = 0, M = 0, D = 0, h = 0, m = 0, sec = 0;
    if (d[4] != '-' || d[7] != '-' ||
        !parse_uint_digits(d, 4, Y) || !parse_uint_digits(d + 5, 2, M) || !parse_uint_digits(d + 8, 2, D)) {
        return -1.0;
    }
    if (s.size() >= 19 && (d[10] == 'T' || d[10] == ' ') && d[13] == ':' && d[16] == ':') {
        parse_uint_digits(d + 11, 2, h);
        parse_uint_digits(d + 14, 2, m);
        parse_uint_digits(d + 17, 2, sec);
    }
    if (Y < 1970 || M < 1 || M > 12 || D < 1 || D > 31) return -1.0;
    int y = Y - (M <= 2 ? 1 : 0);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = static_cast<unsigned>(y - era * 400);
    unsigned doy = (153u * static_cast<unsigned>(M + (M > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(D) - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    int64_t days = static_cast<int64_t>(era) * 146097LL + static_cast<int64_t>(doe) - 719468LL;
    return static_cast<double>(days * 86400LL + h * 3600LL + m * 60LL + sec);
}

static inline double parse_epoch_val(std::string_view body, size_t& p) {
    jscan::skip_ws(body, p);
    if (p >= body.size()) return -1.0;
    if (body[p] == '"') {
        auto s = jscan::read_str(body, p);
        if (s.empty()) return -1.0;
        // Fast zero-alloc ISO vs numeric check: ISO timestamps always have '-' at index 4
        if (s.size() >= 10 && s[4] == '-') return parse_iso_utc(s);
        bool all_num = true;
        uint64_t int_v = 0;
        bool seen_dot = false;
        double frac_div = 1.0;
        for (char ch : s) {
            if (ch >= '0' && ch <= '9') {
                int_v = int_v * 10u + static_cast<uint64_t>(ch - '0');
                if (seen_dot) frac_div *= 10.0;
            } else if (ch == '.' && !seen_dot) {
                seen_dot = true;
            } else {
                all_num = false;
                break;
            }
        }
        if (all_num && int_v > 0) {
            double v = static_cast<double>(int_v) / frac_div;
            return v > 1e11 ? v / 1000.0 : v;
        }
        return parse_iso_utc(s);
    }
    if (body[p] == 'n' || body[p] == 't' || body[p] == 'f') {
        jscan::skip_val(body, p);
        return -1.0;
    }
    double v = jscan::read_num(body, p, -1.0);
    if (v <= 0.0) return -1.0;
    return v > 1e11 ? v / 1000.0 : v;
}

// Exact port of Python EVENT_SLUG_DATE_RE:
// ^(.+-on-(?:january|...|december)-\d{1,2}(?:-\d{4})?)(?:-.*)?$
static inline std::string normalize_event_slug(std::string_view raw) {
    std::string s = to_lower_ascii(trim_view(raw));
    if (s.empty()) return s;
    static constexpr std::string_view MONTHS[12] = {
        "january-", "february-", "march-", "april-",
        "may-", "june-", "july-", "august-",
        "september-", "october-", "november-", "december-"
    };
    size_t search = 1;
    while (search < s.size()) {
        size_t pos = s.find("-on-", search);
        if (pos == std::string::npos) break;
        size_t mstart = pos + 4;
        for (std::string_view mon : MONTHS) {
            if (s.size() >= mstart + mon.size() && std::memcmp(s.data() + mstart, mon.data(), mon.size()) == 0) {
                size_t d = mstart + mon.size();
                size_t d0 = d;
                while (d < s.size() && s[d] >= '0' && s[d] <= '9' && (d - d0) < 2) ++d;
                if (d > d0) {
                    size_t end_pos = d;
                    if (end_pos + 5 <= s.size() && s[end_pos] == '-' &&
                        s[end_pos + 1] >= '0' && s[end_pos + 1] <= '9' &&
                        s[end_pos + 2] >= '0' && s[end_pos + 2] <= '9' &&
                        s[end_pos + 3] >= '0' && s[end_pos + 3] <= '9' &&
                        s[end_pos + 4] >= '0' && s[end_pos + 4] <= '9') {
                        end_pos += 5;
                    }
                    if (end_pos == s.size() || s[end_pos] == '-') {
                        return s.substr(0, end_pos);
                    }
                }
            }
        }
        search = pos + 4;
    }
    return s;
}

static inline std::string ym_from_epoch(double ts) {
    std::time_t tt = static_cast<std::time_t>(ts);
    std::tm tm_utc{};
#ifdef _WIN32
    gmtime_s(&tm_utc, &tt);
#else
#ifdef _WIN32
    gmtime_s(&tm_utc, &tt);
#else
    gmtime_r(&tt, &tm_utc);
#endif
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d", tm_utc.tm_year + 1900, tm_utc.tm_mon + 1);
    return std::string(buf);
}

static inline double calc_median(std::vector<double> v) {
    if (v.empty()) return 0.0;
    size_t n = v.size();
    size_t mid = n / 2;
    std::nth_element(v.begin(), v.begin() + mid, v.end());
    double hi = v[mid];
    if (n % 2 == 1) return hi;
    double lo = *std::max_element(v.begin(), v.begin() + mid);
    return 0.5 * (lo + hi);
}

struct SlimPos {
    std::string_view condition_id;
    std::string_view token_id;
    std::string_view event_id;
    std::string_view event_slug;
    SmallLower outcome_norm;
    PosStatus status = PS_OTHER;
    bool has_unrealized = false;
    double avg_price = 0.0;
    double total_size = 0.0;
    double entry_cost = 0.0;
    double total_cost = 0.0;
    double realized_pnl = 0.0;
    double unrealized_pnl = 0.0;
    double current_value = 0.0;
    double first_entry_at = -1.0;
    double last_event_at = -1.0;
};

struct SlimAct {
    std::string_view token_id;
    std::string_view condition_id;
    ActType type = AT_TRADE;
    ActSide side = AS_OTHER;
    double usdc_size = 0.0;
    double price = 0.0;
    double size = 0.0;
    double timestamp = -1.0;
};

struct PageMeta {
    std::string next_cursor;
    bool has_more = false;
    bool stopped = false;
    int raw_count = 0;
};

static inline PageMeta parse_positions_page(
    std::string_view json_body,
    PosStatus status_hint,
    double stop_ts, // < 0 means no stop
    std::vector<SlimPos>& out
) {
    PageMeta meta;
    if (json_body.empty()) return meta;
    std::string_view sv(json_body);
    size_t tail_off = sv.size() > 512 ? sv.size() - 512 : 0;
    size_t hm = sv.find("\"has_more\"", tail_off);
    if (hm == std::string_view::npos && tail_off > 0) hm = sv.find("\"has_more\"");
    if (hm != std::string_view::npos) {
        size_t c = sv.find(':', hm + 10);
        if (c != std::string_view::npos) {
            ++c; jscan::skip_ws(sv, c);
            meta.has_more = (c < sv.size() && sv[c] == 't');
        }
    }
    out.reserve(out.size() + 512);
    meta.next_cursor = jscan::parse_data_array(sv, [&](std::string_view b, size_t& p) {
        SlimPos sp;
        sp.status = status_hint;
        int ap_prio = 0, ts_prio = 0, ec_prio = 0, slug_prio = 0, tok_prio = 0;
        double ts_upd = -1.0, ts_ts = -1.0, ts_cr = -1.0;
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
                    if (k == "size") {
                        if (p < b.size() && b[p] != 'n' && 2 >= ts_prio) { sp.total_size = jscan::read_num(b, p, 0.0); ts_prio = 2; }
                        else jscan::skip_val(b, p);
                    } else if (k == "slug") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty() && 1 >= slug_prio) { sp.event_slug = v; slug_prio = 1; }
                    } else if (k == "side") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty() && sp.outcome_norm.empty()) sp.outcome_norm.assign(v);
                    } else jscan::skip_val(b, p);
                    break;
                case 5:
                    if (k == "asset") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty() && 2 >= tok_prio) { sp.token_id = v; tok_prio = 2; }
                    } else jscan::skip_val(b, p);
                    break;
                case 6:
                    if (k == "status") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty()) sp.status = parse_pos_status(v);
                    } else jscan::skip_val(b, p);
                    break;
                case 7:
                    if (k == "outcome") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty()) sp.outcome_norm.assign(v);
                    } else if (k == "eventId") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty() && sp.event_id.empty()) sp.event_id = v;
                    } else jscan::skip_val(b, p);
                    break;
                case 8:
                    if (k == "token_id") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty() && 3 >= tok_prio) { sp.token_id = v; tok_prio = 3; }
                    } else if (k == "asset_id") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty() && 1 >= tok_prio) { sp.token_id = v; tok_prio = 1; }
                    } else if (k == "event_id") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty()) sp.event_id = v;
                    } else if (k == "avgPrice") {
                        if (p < b.size() && b[p] != 'n' && 1 >= ap_prio) { sp.avg_price = jscan::read_num(b, p, 0.0); ap_prio = 1; }
                        else jscan::skip_val(b, p);
                    } else jscan::skip_val(b, p);
                    break;
                case 9:
                    if (k == "avg_price") {
                        if (p < b.size() && b[p] != 'n' && 2 >= ap_prio) { sp.avg_price = jscan::read_num(b, p, 0.0); ap_prio = 2; }
                        else jscan::skip_val(b, p);
                    } else if (k == "eventSlug") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty() && 2 >= slug_prio) { sp.event_slug = v; slug_prio = 2; }
                    } else if (k == "timestamp") {
                        ts_ts = parse_epoch_val(b, p);
                    } else jscan::skip_val(b, p);
                    break;
                case 10:
                    if (k == "event_slug") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty() && 3 >= slug_prio) { sp.event_slug = v; slug_prio = 3; }
                    } else if (k == "total_size") {
                        if (p < b.size() && b[p] != 'n' && 3 >= ts_prio) { sp.total_size = jscan::read_num(b, p, 0.0); ts_prio = 3; }
                        else jscan::skip_val(b, p);
                    } else if (k == "created_at") {
                        ts_cr = parse_epoch_val(b, p);
                    } else if (k == "updated_at") {
                        ts_upd = parse_epoch_val(b, p);
                    } else jscan::skip_val(b, p);
                    break;
                case 11:
                    if (k == "conditionId") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty() && sp.condition_id.empty()) sp.condition_id = v;
                    } else jscan::skip_val(b, p);
                    break;
                case 12:
                    if (k == "condition_id") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty()) sp.condition_id = v;
                    } else if (k == "realized_pnl") {
                        sp.realized_pnl = jscan::read_num(b, p, 0.0);
                    } else if (k == "current_size") {
                        if (p < b.size() && b[p] != 'n' && 1 >= ts_prio) { sp.total_size = jscan::read_num(b, p, 0.0); ts_prio = 1; }
                        else jscan::skip_val(b, p);
                    } else jscan::skip_val(b, p);
                    break;
                case 13:
                    if (k == "current_value") {
                        sp.current_value = jscan::read_num(b, p, 0.0);
                    } else if (k == "last_event_at") {
                        sp.last_event_at = parse_epoch_val(b, p);
                    } else if (k == "initial_value") {
                        if (p < b.size() && b[p] != 'n' && 1 >= ec_prio) { sp.entry_cost = jscan::read_num(b, p, 0.0); ec_prio = 1; }
                        else jscan::skip_val(b, p);
                    } else jscan::skip_val(b, p);
                    break;
                case 14:
                    if (k == "unrealized_pnl") {
                        if (p < b.size() && b[p] != 'n') { sp.unrealized_pnl = jscan::read_num(b, p, 0.0); sp.has_unrealized = true; }
                        else jscan::skip_val(b, p);
                    } else if (k == "first_entry_at") {
                        sp.first_entry_at = parse_epoch_val(b, p);
                    } else jscan::skip_val(b, p);
                    break;
                case 15:
                    if (k == "entry_cost_usdc") {
                        if (p < b.size() && b[p] != 'n' && 2 >= ec_prio) { sp.entry_cost = jscan::read_num(b, p, 0.0); ec_prio = 2; }
                        else jscan::skip_val(b, p);
                    } else if (k == "total_cost_usdc") {
                        sp.total_cost = jscan::read_num(b, p, 0.0);
                    } else jscan::skip_val(b, p);
                    break;
                default:
                    jscan::skip_val(b, p);
                    break;
            }
        }
        if (sp.first_entry_at < 0.0 && ts_cr > 0.0) sp.first_entry_at = ts_cr;
        if (sp.last_event_at < 0.0) sp.last_event_at = (ts_upd > 0.0 ? ts_upd : ts_ts);
        ++meta.raw_count;
        if (stop_ts > 0.0 && sp.last_event_at > 0.0 && sp.last_event_at < stop_ts) {
            meta.stopped = true;
            return;
        }
        out.push_back(sp);
    });
    if (!meta.has_more && !meta.next_cursor.empty()) meta.has_more = true;
    if (meta.raw_count == 0) meta.has_more = false;
    return meta;
}

static inline PageMeta parse_activity_page(
    std::string_view json_body,
    double stop_ts,
    std::vector<SlimAct>& out
) {
    PageMeta meta;
    if (json_body.empty()) return meta;
    std::string_view sv(json_body);
    size_t tail_off = sv.size() > 512 ? sv.size() - 512 : 0;
    size_t hm = sv.find("\"has_more\"", tail_off);
    if (hm == std::string_view::npos && tail_off > 0) hm = sv.find("\"has_more\"");
    if (hm != std::string_view::npos) {
        size_t c = sv.find(':', hm + 10);
        if (c != std::string_view::npos) {
            ++c; jscan::skip_ws(sv, c);
            meta.has_more = (c < sv.size() && sv[c] == 't');
        }
    }
    out.reserve(out.size() + 512);
    meta.next_cursor = jscan::parse_data_array(sv, [&](std::string_view b, size_t& p) {
        SlimAct sa;
        sa.type = AT_TRADE;
        bool has_u = false;
        double ts_cr = -1.0;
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
                    if (k == "type") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty()) sa.type = parse_act_type(v);
                    } else if (k == "side") {
                        auto v = trim_view(jscan::read_str(b, p));
                        sa.side = parse_act_side(v);
                    } else if (k == "size") {
                        sa.size = jscan::read_num(b, p, 0.0);
                    } else jscan::skip_val(b, p);
                    break;
                case 5:
                    if (k == "price") {
                        sa.price = jscan::read_num(b, p, 0.0);
                    } else if (k == "asset") {
                        if (sa.token_id.empty()) sa.token_id = trim_view(jscan::read_str(b, p));
                        else jscan::skip_val(b, p);
                    } else jscan::skip_val(b, p);
                    break;
                case 6:
                    if (k == "amount" && !has_u) { sa.usdc_size = jscan::read_num(b, p, 0.0); has_u = true; }
                    else jscan::skip_val(b, p);
                    break;
                case 8:
                    if (k == "token_id" || k == "asset_id") {
                        if (sa.token_id.empty()) sa.token_id = trim_view(jscan::read_str(b, p));
                        else jscan::skip_val(b, p);
                    } else jscan::skip_val(b, p);
                    break;
                case 9:
                    if (k == "timestamp") {
                        sa.timestamp = parse_epoch_val(b, p);
                    } else if (k == "usdc_size" && !has_u) {
                        sa.usdc_size = jscan::read_num(b, p, 0.0); has_u = true;
                    } else jscan::skip_val(b, p);
                    break;
                case 10:
                    if (k == "created_at") ts_cr = parse_epoch_val(b, p);
                    else jscan::skip_val(b, p);
                    break;
                case 11:
                    if (k == "conditionId") {
                        if (sa.condition_id.empty()) sa.condition_id = trim_view(jscan::read_str(b, p));
                        else jscan::skip_val(b, p);
                    } else if (k == "amount_usdc" && !has_u) {
                        sa.usdc_size = jscan::read_num(b, p, 0.0); has_u = true;
                    } else jscan::skip_val(b, p);
                    break;
                case 12:
                    if (k == "condition_id") {
                        if (sa.condition_id.empty()) sa.condition_id = trim_view(jscan::read_str(b, p));
                        else jscan::skip_val(b, p);
                    } else jscan::skip_val(b, p);
                    break;
                case 13:
                    if (k == "activity_type") {
                        auto v = trim_view(jscan::read_str(b, p));
                        if (!v.empty()) sa.type = parse_act_type(v);
                    } else jscan::skip_val(b, p);
                    break;
                default:
                    jscan::skip_val(b, p);
                    break;
            }
        }
        if (sa.timestamp < 0.0 && ts_cr > 0.0) sa.timestamp = ts_cr;
        ++meta.raw_count;
        if (stop_ts > 0.0 && sa.timestamp > 0.0 && sa.timestamp < stop_ts) {
            meta.stopped = true;
            return;
        }
        out.push_back(sa);
    });
    if (!meta.has_more && !meta.next_cursor.empty()) meta.has_more = true;
    if (meta.raw_count == 0) meta.has_more = false;
    return meta;
}

static inline int count_unique_markets_30d(const std::vector<SlimPos>& rows, double now_ts) {
    const double cut_30d = now_ts - 30.0 * 86400.0;
    std::unordered_set<std::string_view> seen;
    seen.reserve(rows.size());
    for (const auto& p : rows) {
        if (p.status == PS_OPEN) continue;
        if (p.last_event_at > 0.0 && p.last_event_at >= cut_30d) {
            if (!p.condition_id.empty()) seen.insert(p.condition_id);
            else if (!p.token_id.empty()) seen.insert(p.token_id);
        }
    }
    return static_cast<int>(seen.size());
}

// Compact zero-node open-addressing hash tables (eliminates MSVC STL per-key heap _List_node allocs!)
static inline uint64_t flat_mix64(uint64_t x) noexcept {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    x ^= (x >> 31);
    return x ? x : 1ULL;
}

struct FastSVHash {
    size_t operator()(std::string_view sv) const noexcept {
        uint64_t h = 0xcbf29ce484222325ULL ^ (sv.size() * 0x9e3779b97f4a7c15ULL);
        const unsigned char* d = reinterpret_cast<const unsigned char*>(sv.data());
        size_t n = sv.size();
        while (n >= 8) {
            uint64_t w;
            std::memcpy(&w, d, 8);
            h = (h ^ w) * 0x100000001b3ULL;
            d += 8; n -= 8;
        }
        while (n--) h = (h ^ *d++) * 0x100000001b3ULL;
        return static_cast<size_t>(flat_mix64(h));
    }
};

template <typename K, typename V, typename Hash = FastSVHash>
struct FlatMap {
    struct Slot {
        uint64_t h = 0;
        K key{};
        V val{};
    };
    std::vector<Slot> slots;
    size_t mask = 0;
    size_t sz = 0;

    void reserve(size_t n) {
        size_t need = (n * 8) / 5 + 8;
        size_t cap = 16;
        while (cap < need) cap <<= 1;
        if (cap > slots.size()) rehash(cap);
    }
    void rehash(size_t new_cap) {
        std::vector<Slot> old = std::move(slots);
        slots.assign(new_cap, Slot{});
        mask = new_cap - 1;
        for (auto& sl : old) {
            if (!sl.h) continue;
            size_t idx = static_cast<size_t>(sl.h) & mask;
            while (slots[idx].h) idx = (idx + 1) & mask;
            slots[idx] = std::move(sl);
        }
    }
    size_t size() const noexcept { return sz; }
    bool empty() const noexcept { return sz == 0; }
    V* find_ptr(const K& k) noexcept {
        if (slots.empty()) return nullptr;
        uint64_t h = flat_mix64(static_cast<uint64_t>(Hash{}(k)));
        size_t idx = static_cast<size_t>(h) & mask;
        for (;;) {
            auto& sl = slots[idx];
            if (!sl.h) return nullptr;
            if (sl.h == h && sl.key == k) return &sl.val;
            idx = (idx + 1) & mask;
        }
    }
    const V* find_ptr(const K& k) const noexcept {
        if (slots.empty()) return nullptr;
        uint64_t h = flat_mix64(static_cast<uint64_t>(Hash{}(k)));
        size_t idx = static_cast<size_t>(h) & mask;
        for (;;) {
            const auto& sl = slots[idx];
            if (!sl.h) return nullptr;
            if (sl.h == h && sl.key == k) return &sl.val;
            idx = (idx + 1) & mask;
        }
    }
    std::pair<V*, bool> emplace_or_get(const K& k, const V& v = V{}) {
        if (slots.empty() || (sz + 1) * 8 >= slots.size() * 5) {
            rehash(slots.empty() ? 32 : slots.size() * 2);
        }
        uint64_t h = flat_mix64(static_cast<uint64_t>(Hash{}(k)));
        size_t idx = static_cast<size_t>(h) & mask;
        for (;;) {
            auto& sl = slots[idx];
            if (!sl.h) {
                sl.h = h; sl.key = k; sl.val = v;
                ++sz;
                return {&sl.val, true};
            }
            if (sl.h == h && sl.key == k) return {&sl.val, false};
            idx = (idx + 1) & mask;
        }
    }
    V& operator[](const K& k) { return *emplace_or_get(k).first; }
};

template <typename K, typename Hash = FastSVHash>
struct FlatSet {
    struct Slot {
        uint64_t h = 0;
        K key{};
    };
    std::vector<Slot> slots;
    size_t mask = 0;
    size_t sz = 0;

    void reserve(size_t n) {
        size_t need = (n * 8) / 5 + 8;
        size_t cap = 16;
        while (cap < need) cap <<= 1;
        if (cap > slots.size()) rehash(cap);
    }
    void rehash(size_t new_cap) {
        std::vector<Slot> old = std::move(slots);
        slots.assign(new_cap, Slot{});
        mask = new_cap - 1;
        for (auto& sl : old) {
            if (!sl.h) continue;
            size_t idx = static_cast<size_t>(sl.h) & mask;
            while (slots[idx].h) idx = (idx + 1) & mask;
            slots[idx] = std::move(sl);
        }
    }
    size_t size() const noexcept { return sz; }
    bool insert(const K& k) {
        if (slots.empty() || (sz + 1) * 8 >= slots.size() * 5) {
            rehash(slots.empty() ? 32 : slots.size() * 2);
        }
        uint64_t h = flat_mix64(static_cast<uint64_t>(Hash{}(k)));
        size_t idx = static_cast<size_t>(h) & mask;
        for (;;) {
            auto& sl = slots[idx];
            if (!sl.h) {
                sl.h = h; sl.key = k;
                ++sz;
                return true;
            }
            if (sl.h == h && sl.key == k) return false;
            idx = (idx + 1) & mask;
        }
    }
};

struct LedgerRow {
    std::string_view condition_id;
    std::string_view token_id;
    std::string event_cluster_id;
    double avg_price = 0.0;
    double total_pnl = 0.0;
    double true_cost = 0.0;
    double first_ts = -1.0;
    double last_ts = -1.0;
    double hold_hours = -1.0; // <0 means NaN
    int buy_cnt = 0;
    int sell_cnt = 0;
    int split_merge_cnt = 0;
    PosStatus status = PS_OTHER;
    SmallLower outcome_norm;
    bool has_act_match = false;
    bool is_hold_expiry = false;
    bool is_hedged = false;
};

static inline std::vector<LedgerRow> build_ledger(
    const std::vector<SlimPos>& raw_pos,
    const std::vector<SlimAct>& raw_act,
    bool sells_complete,
    int window_days,
    double now_ts
) {
    if (raw_pos.empty()) return {};

    // 1. Zero-alloc dedup by PosStatus priority on token_id else (condition_id, outcome_norm)
    struct DedupEntry { size_t idx; uint8_t prio; };
    FlatMap<DedupKey, DedupEntry, DedupKeyHash> dmap;
    dmap.reserve(raw_pos.size());
    for (size_t i = 0; i < raw_pos.size(); ++i) {
        const auto& p = raw_pos[i];
        DedupKey dk = !p.token_id.empty()
            ? DedupKey{true, p.token_id, {}}
            : DedupKey{false, p.condition_id, p.outcome_norm.sv()};
        uint8_t pr = static_cast<uint8_t>(p.status);
        auto [val, ins] = dmap.emplace_or_get(dk, DedupEntry{i, pr});
        if (!ins && pr > val->prio) *val = {i, pr};
    }

    // 2. Zero-alloc Activity aggregation (FlatMap, 0 per-entry heap nodes!)
    struct BuyAgg { double usdc = 0.0; double min_ts = -1.0; int cnt = 0; };
    struct SellAgg { double max_ts = -1.0; int cnt = 0; };
    FlatMap<std::string_view, BuyAgg> buy_map;
    FlatMap<std::string_view, SellAgg> sell_map;
    FlatMap<std::string_view, int> sm_map;
    buy_map.reserve(raw_act.size() / 2 + 16);
    sell_map.reserve(raw_act.size() / 4 + 16);
    for (const auto& a : raw_act) {
        double u = (a.usdc_size > 0.0) ? a.usdc_size : (a.price * a.size);
        if (a.type == AT_TRADE && a.side == AS_BUY && !a.token_id.empty()) {
            auto& b = buy_map[a.token_id];
            b.usdc += u;
            b.cnt += 1;
            if (a.timestamp > 0.0 && (b.min_ts < 0.0 || a.timestamp < b.min_ts)) b.min_ts = a.timestamp;
        } else if (a.type == AT_TRADE && a.side == AS_SELL && !a.token_id.empty()) {
            auto& s = sell_map[a.token_id];
            s.cnt += 1;
            if (a.timestamp > 0.0 && (s.max_ts < 0.0 || a.timestamp > s.max_ts)) s.max_ts = a.timestamp;
        } else if ((a.type == AT_SPLIT || a.type == AT_MERGE) && !a.condition_id.empty()) {
            sm_map[a.condition_id] += 1;
        }
    }

    const double cut_win = (window_days > 0) ? (now_ts - static_cast<double>(window_days) * 86400.0) : -1.0;
    std::vector<LedgerRow> rows;
    rows.reserve(dmap.size());

    for (const auto& sl : dmap.slots) {
        if (!sl.h) continue;
        const auto& p = raw_pos[sl.val.idx];
        LedgerRow r;
        r.status = p.status;
        r.condition_id = p.condition_id;
        r.token_id = p.token_id;
        r.outcome_norm = p.outcome_norm;
        r.avg_price = p.avg_price;

        double upnl = p.has_unrealized ? p.unrealized_pnl : ((p.status == PS_OPEN) ? (p.current_value - p.entry_cost) : 0.0);
        r.total_pnl = p.realized_pnl + upnl;

        double act_buy = 0.0;
        double first_buy_ts = -1.0, last_exit_ts = -1.0;
        if (!p.token_id.empty()) {
            if (auto* bi = buy_map.find_ptr(p.token_id)) { act_buy = bi->usdc; r.buy_cnt = bi->cnt; first_buy_ts = bi->min_ts; }
            if (auto* si = sell_map.find_ptr(p.token_id)) { r.sell_cnt = si->cnt; last_exit_ts = si->max_ts; }
        }
        if (!p.condition_id.empty()) {
            if (auto* smi = sm_map.find_ptr(p.condition_id)) r.split_merge_cnt = *smi;
        }

        double pos_c = std::max(p.entry_cost, p.total_cost);
        double ts_c = (act_buy <= 0.05 && pos_c <= 0.05 && p.total_size > 0.0 && p.avg_price > 0.001 && p.avg_price <= 1.0)
            ? (p.total_size * p.avg_price) : 0.0;
        double imp_c = (p.avg_price > 0.001 && p.avg_price < 0.999 && p.realized_pnl > 0.0)
            ? (p.realized_pnl * p.avg_price / (1.0 - p.avg_price))
            : (p.realized_pnl < 0.0 ? std::fabs(p.realized_pnl) : 0.0);
        double max_ab = std::max(act_buy, pos_c);
        r.true_cost = (max_ab > 0.05) ? max_ab : ((ts_c > 0.05) ? ts_c : imp_c);

        if (!(r.status == PS_OPEN || std::fabs(r.total_pnl) > 1e-6 || r.true_cost > 0.01)) continue;

        r.first_ts = (first_buy_ts > 0.0) ? first_buy_ts : ((p.first_entry_at > 0.0) ? p.first_entry_at : p.last_event_at);
        r.last_ts = (p.last_event_at > 0.0) ? p.last_event_at : ((last_exit_ts > 0.0) ? last_exit_ts : r.first_ts);
        double exit_t = (last_exit_ts > 0.0) ? last_exit_ts : p.last_event_at;
        if (r.first_ts > 0.0 && exit_t > 0.0 && exit_t >= r.first_ts) {
            r.hold_hours = (exit_t - r.first_ts) / 3600.0;
        }

        if (cut_win > 0.0) {
            bool keep = (r.status == PS_OPEN) || (r.last_ts > 0.0 && r.last_ts >= cut_win) || (r.first_ts > 0.0 && r.first_ts >= cut_win);
            if (!keep) continue;
        }

        r.has_act_match = (r.buy_cnt + r.sell_cnt) > 0;
        r.is_hold_expiry = (r.status != PS_OPEN) && (r.sell_cnt == 0) && (sells_complete || r.has_act_match);

        if (!p.event_id.empty()) {
            r.event_cluster_id.reserve(3 + p.event_id.size());
            r.event_cluster_id.append("ev:").append(p.event_id);
        } else {
            std::string nslug = normalize_event_slug(p.event_slug);
            if (!nslug.empty()) {
                r.event_cluster_id.reserve(5 + nslug.size());
                r.event_cluster_id.append("slug:").append(nslug);
            } else {
                r.event_cluster_id.reserve(4 + p.condition_id.size());
                r.event_cluster_id.append("cid:").append(p.condition_id);
            }
        }

        rows.push_back(std::move(r));
    }

    // 3. Zero-alloc Hedged condition_id detection (first outcome + two_sided flag; no nested unordered_set!)
    struct CidOut { std::string_view first; bool two_sided = false; };
    FlatMap<std::string_view, CidOut> cid_outcomes;
    cid_outcomes.reserve(rows.size());
    for (const auto& r : rows) {
        if (!r.condition_id.empty() && r.true_cost >= HEDGE_MIN_USDC) {
            auto [co, ins] = cid_outcomes.emplace_or_get(r.condition_id, CidOut{r.outcome_norm.sv(), false});
            if (!ins && co->first != r.outcome_norm.sv()) co->two_sided = true;
        }
    }
    for (auto& r : rows) {
        bool two_sided = false;
        if (!r.condition_id.empty()) {
            if (auto* co = cid_outcomes.find_ptr(r.condition_id); co && co->two_sided) two_sided = true;
        }
        r.is_hedged = two_sided || (r.split_merge_cnt > 0);
    }
    return rows;
}

struct EvalResult {
    int gates = 0;
    int n_events = 0;
    int n_matched = 0;
    int markets_30d = 0;
    double med_hold = -1.0;
    double live_cap_pct = 100.0;
    double zero_sell_pct = 0.0;
    double redeem_pnl_pct = 0.0;
    double tot_pnl = 0.0;
    double tot_cost = 0.0;
    double roi_pct = 0.0;
    double cap_edge_pct = 0.0;
    double z_score = 0.0;
    double deflated_z = 0.0;
    double core_pct = 0.0;
    double high_fav_pct = 0.0;
    double hedged_pct = 0.0;
    double ex_top5 = 0.0;
    double ex_top5_pct = 0.0;
    double open_pnl = 0.0;
    double med_pos = 0.0;
    double pnl_30d = 0.0;
    double roi_30d = 0.0;
    int n_30d = 0;
    int streak_pos = 0;
    int streak_tot = 0;
    int wf_pos = 0;
    int wf_tot = 0;
    std::string flags;
};

static inline std::pair<double, int> calc_event_z_v932(const std::vector<const LedgerRow*>& settled, bool is_weather) {
    if (settled.empty()) return {0.0, 0};
    double cost_sum = 0.0, tot_pnl = 0.0;
    std::vector<double> cost_safe(settled.size()), p_clip(settled.size()), std_rows(settled.size());
    std::unordered_map<std::string, std::vector<size_t>> idx_by_ev;
    idx_by_ev.reserve(settled.size());

    for (size_t i = 0; i < settled.size(); ++i) {
        double c = std::max(0.0, settled[i]->true_cost);
        double p = std::min(0.98, std::max(0.02, settled[i]->avg_price));
        cost_safe[i] = c;
        p_clip[i] = p;
        std_rows[i] = c * std::sqrt((1.0 - p) / p);
        cost_sum += c;
        tot_pnl += settled[i]->total_pnl;
        if (c > 0.0) idx_by_ev[settled[i]->event_cluster_id].push_back(i);
    }
    if (cost_sum <= 0.0) return {0.0, 0};

    double var_sum = 0.0;
    for (const auto& [ev_id, idxs] : idx_by_ev) {
        if (idxs.size() == 1) {
            double s = std_rows[idxs[0]];
            var_sum += s * s;
            continue;
        }
        bool all_yn = true;
        if (is_weather) {
            for (size_t i : idxs) {
                if (settled[i]->outcome_norm.sv() != "yes" && settled[i]->outcome_norm.sv() != "no") { all_yn = false; break; }
            }
        }
        if (is_weather && all_yn) {
            struct CidD { double s_yes = 0.0, s_no = 0.0, q_num = 0.0, q_den = 0.0; };
            std::unordered_map<std::string_view, CidD> cid_data;
            bool valid_cids = true;
            for (size_t i : idxs) {
                if (settled[i]->condition_id.empty()) { valid_cids = false; break; }
                double c = cost_safe[i], p = p_clip[i], sh = c / p;
                auto& d = cid_data[settled[i]->condition_id];
                if (settled[i]->outcome_norm.sv() == "yes") { d.s_yes += sh; d.q_num += c * p; }
                else { d.s_no += sh; d.q_num += c * (1.0 - p); }
                d.q_den += c;
            }
            if (valid_cids && cid_data.size() >= 2) {
                std::vector<double> qs;
                qs.reserve(cid_data.size());
                double sum_q = 0.0, b0 = 0.0;
                for (const auto& [cid, d] : cid_data) {
                    double q = d.q_num / d.q_den;
                    qs.push_back(q);
                    sum_q += q;
                    b0 += d.s_no;
                }
                if (sum_q > 0.0 && sum_q <= 1.20) {
                    double scale = (sum_q > 1.0) ? (1.0 / sum_q) : 1.0;
                    double sum_qn = 0.0;
                    std::vector<double> q_norm; q_norm.reserve(qs.size());
                    for (double q : qs) { double qn = q * scale; q_norm.push_back(qn); sum_qn += qn; }
                    double q0 = std::max(0.0, 1.0 - sum_qn);
                    std::vector<double> payouts; payouts.reserve(cid_data.size());
                    for (const auto& [cid, d] : cid_data) payouts.push_back(b0 + d.s_yes - d.s_no);
                    double mu = q0 * b0;
                    for (size_t k = 0; k < q_norm.size(); ++k) mu += q_norm[k] * payouts[k];
                    double var_ev = q0 * (b0 - mu) * (b0 - mu);
                    for (size_t k = 0; k < q_norm.size(); ++k) var_ev += q_norm[k] * (payouts[k] - mu) * (payouts[k] - mu);
                    var_sum += std::max(0.0, var_ev);
                    continue;
                }
            }
        }
        double s_ev = 0.0;
        for (size_t i : idxs) s_ev += std_rows[i];
        var_sum += s_ev * s_ev;
    }
    double denom = std::sqrt(var_sum);
    return {denom > 0.0 ? (tot_pnl / denom) : 0.0, static_cast<int>(idx_by_ev.size())};
}

static inline EvalResult evaluate_v932(
    const std::vector<LedgerRow>& ledger,
    bool is_weather,
    double evt_max_z,
    bool sells_complete,
    double now_ts
) {
    EvalResult er;
    std::vector<const LedgerRow*> settled, open_rows;
    settled.reserve(ledger.size());
    for (const auto& r : ledger) {
        if (r.status == PS_OPEN) open_rows.push_back(&r);
        else settled.push_back(&r);
    }
    if (settled.empty()) { er.flags = "Chưa có vị thế đã đóng"; return er; }

    // 30d recent stats & median size
    const double cut_30d = now_ts - 30.0 * 86400.0;
    std::vector<double> costs_30d, costs_all;
    std::unordered_set<std::string_view> m30_keys;
    double pnl_30d = 0.0, cost_30d = 0.0;
    int n_30d = 0;
    for (const auto* r : settled) {
        costs_all.push_back(r->true_cost);
        if (r->last_ts > 0.0 && r->last_ts >= cut_30d) {
            costs_30d.push_back(r->true_cost);
            pnl_30d += r->total_pnl;
            cost_30d += r->true_cost;
            ++n_30d;
            if (!r->condition_id.empty()) m30_keys.insert(r->condition_id);
            else if (!r->token_id.empty()) m30_keys.insert(r->token_id);
        }
    }
    er.med_pos = (costs_30d.size() >= 10) ? calc_median(costs_30d) : calc_median(costs_all);
    er.markets_30d = static_cast<int>(m30_keys.size());
    er.pnl_30d = pnl_30d;
    er.roi_30d = (cost_30d > 0.0) ? (pnl_30d / cost_30d * 100.0) : 0.0;
    er.n_30d = n_30d;

    auto [z_score, n_events] = calc_event_z_v932(settled, is_weather);
    er.z_score = z_score;
    er.n_events = n_events;
    er.deflated_z = z_score - evt_max_z;

    // Gate 1: Sample size & hold hours
    std::vector<const LedgerRow*> matched;
    std::vector<double> hold_m, hold_all;
    double live_cost = 0.0, hp_cost = 0.0;
    for (const auto* r : settled) {
        if (r->has_act_match) {
            matched.push_back(r);
            if (r->hold_hours >= 0.0) hold_m.push_back(r->hold_hours);
        }
        if (r->hold_hours >= 0.0) {
            hold_all.push_back(r->hold_hours);
            hp_cost += r->true_cost;
            if (r->hold_hours < LIVE_CUTOFF_HOURS) live_cost += r->true_cost;
        }
    }
    er.n_matched = static_cast<int>(matched.size());
    const auto& vh = (hold_m.size() >= 5) ? hold_m : hold_all;
    bool has_hold = (vh.size() >= 5);
    er.med_hold = has_hold ? calc_median(vh) : -1.0;
    er.live_cap_pct = has_hold ? (live_cost / std::max(hp_cost, 1.0) * 100.0) : 100.0;

    std::vector<std::string> f1, f2, f3, f4, notes;
    if (n_events < MIN_EVENTS) f1.push_back("Events " + std::to_string(n_events) + "<25");
    if (er.n_matched < MIN_ACT_MATCHED) f1.push_back("ActMatch " + std::to_string(er.n_matched) + "<25");
    if (!has_hold) f1.push_back("Hold N/A (<5 mẫu)");
    else if (er.med_hold <= MIN_HOLD_HOURS) {
        char b[48]; std::snprintf(b, sizeof(b), "Hold %.1fh<=3.0h", er.med_hold); f1.push_back(b);
    }
    if (has_hold && er.live_cap_pct > MAX_LIVE_CAP_PCT) {
        char b[48]; std::snprintf(b, sizeof(b), "Live %.0f%%>20%%", er.live_cap_pct); f1.push_back(b);
    }

    // Gate 2: Zero-Sell > 80% AND REDEEM PnL > 80%
    int zs_cnt = 0;
    double matched_pos_pnl = 0.0, hold_pos_pnl = 0.0;
    for (const auto* r : matched) {
        if (r->sell_cnt == 0) ++zs_cnt;
        if (r->total_pnl > 0.0) {
            matched_pos_pnl += r->total_pnl;
            if (r->is_hold_expiry) hold_pos_pnl += r->total_pnl;
        }
    }
    er.zero_sell_pct = matched.empty() ? 0.0 : (100.0 * static_cast<double>(zs_cnt) / static_cast<double>(matched.size()));
    er.redeem_pnl_pct = (matched_pos_pnl > 0.0) ? (100.0 * hold_pos_pnl / matched_pos_pnl) : 0.0;
    if (er.zero_sell_pct <= MIN_ZERO_SELL_PCT) { char b[48]; std::snprintf(b, sizeof(b), "ZeroSell %.0f%%<=80%%", er.zero_sell_pct); f2.push_back(b); }
    if (er.redeem_pnl_pct <= MIN_HOLD_REDEEM) { char b[48]; std::snprintf(b, sizeof(b), "REDEEM %.0f%%<=80%%", er.redeem_pnl_pct); f2.push_back(b); }

    // Gate 3: ROI >= 5%, Cap-Weighted Realized Edge >= +2.5%, Event-Z > 2.0
    double tot_cost = 0.0, tot_pnl = 0.0, edge_num = 0.0;
    double core_cost = 0.0, hf_cost = 0.0, hdg_cost = 0.0;
    std::vector<double> pnls; pnls.reserve(settled.size());
    for (const auto* r : settled) {
        tot_cost += r->true_cost;
        tot_pnl += r->total_pnl;
        pnls.push_back(r->total_pnl);
        double cs = std::max(0.0, r->true_cost);
        double pc = std::min(0.98, std::max(0.02, r->avg_price));
        double rr = (cs > 0.05) ? (r->total_pnl / cs) : 0.0;
        double rp = std::min(1.0, std::max(0.0, pc * (1.0 + rr)));
        edge_num += (rp - pc) * cs;
        if (r->avg_price >= 0.20 && r->avg_price <= 0.80) core_cost += r->true_cost;
        if (r->avg_price >= 0.85) hf_cost += r->true_cost;
        if (r->is_hedged) hdg_cost += r->true_cost;
    }
    er.tot_cost = tot_cost;
    er.tot_pnl = tot_pnl;
    er.roi_pct = (tot_cost > 0.0) ? (tot_pnl / tot_cost * 100.0) : 0.0;
    er.cap_edge_pct = edge_num / std::max(tot_cost, 1.0) * 100.0;
    if (er.roi_pct < MIN_TRUE_ROI) { char b[48]; std::snprintf(b, sizeof(b), "ROI %+.1f%%<5.0%%", er.roi_pct); f3.push_back(b); }
    if (er.cap_edge_pct < MIN_CAP_EDGE) { char b[48]; std::snprintf(b, sizeof(b), "Edge %+.1f%%<+2.5%%", er.cap_edge_pct); f3.push_back(b); }
    if (er.z_score <= MIN_EVENT_Z) { char b[48]; std::snprintf(b, sizeof(b), "EvZ %.2f<=2.0", er.z_score); f3.push_back(b); }

    // Gate 4: Core 20-80c > 80%, >=85c <= 15%, Hedge < 10%, exTop5 > 0, OPEN loss <= 35%
    er.core_pct = core_cost / std::max(tot_cost, 1.0) * 100.0;
    er.high_fav_pct = hf_cost / std::max(tot_cost, 1.0) * 100.0;
    er.hedged_pct = hdg_cost / std::max(tot_cost, 1.0) * 100.0;
    std::sort(pnls.begin(), pnls.end(), std::greater<double>());
    double top5 = 0.0;
    for (size_t k = 0; k < std::min<size_t>(5, pnls.size()); ++k) top5 += pnls[k];
    er.ex_top5 = tot_pnl - top5;
    er.ex_top5_pct = (tot_pnl > 0.0) ? (er.ex_top5 / tot_pnl * 100.0) : 0.0;

    double open_pnl = 0.0;
    for (const auto* r : open_rows) open_pnl += r->total_pnl;
    er.open_pnl = open_pnl;
    bool open_baghold = (open_pnl < -MAX_OPEN_LOSS_RATIO * std::max(tot_pnl, 1.0));

    if (er.core_pct <= MIN_CORE_BAND) { char b[48]; std::snprintf(b, sizeof(b), "Core20-80 %.0f%%<=80%%", er.core_pct); f4.push_back(b); }
    if (er.high_fav_pct > MAX_HIGH_FAV) { char b[48]; std::snprintf(b, sizeof(b), ">=85c %.0f%%>15%%", er.high_fav_pct); f4.push_back(b); }
    if (er.hedged_pct >= MAX_HEDGED_PCT) { char b[48]; std::snprintf(b, sizeof(b), "Hedge %.0f%%>=10%%", er.hedged_pct); f4.push_back(b); }
    if (er.ex_top5 <= 0.0) f4.push_back("exTop5<=0");
    if (open_baghold) f4.push_back("Gồng lỗ OPEN");

    // Monthly consistency + Walk-Forward 30d (3 buckets: 90-60, 60-30, 30-0)
    std::map<std::string, double> m_pnl;
    int ts_valid_cnt = 0;
    int wf_cnt[3] = {0, 0, 0};
    double wf_sum[3] = {0.0, 0.0, 0.0};
    for (const auto* r : settled) {
        if (r->last_ts > 0.0) {
            ++ts_valid_cnt;
            m_pnl[ym_from_epoch(r->last_ts)] += r->total_pnl;
            double age_d = (now_ts - r->last_ts) / 86400.0;
            if (age_d <= 90.0 && age_d > 60.0) { wf_cnt[0]++; wf_sum[0] += r->total_pnl; }
            else if (age_d <= 60.0 && age_d > 30.0) { wf_cnt[1]++; wf_sum[1] += r->total_pnl; }
            else if (age_d <= 30.0 && age_d >= -1.0) { wf_cnt[2]++; wf_sum[2] += r->total_pnl; }
        }
    }
    if (ts_valid_cnt >= 10) {
        er.streak_tot = static_cast<int>(m_pnl.size());
        for (const auto& [ym, pv] : m_pnl) if (pv > 0.0) ++er.streak_pos;
        for (int k = 0; k < 3; ++k) if (wf_cnt[k] >= 5) { ++er.wf_tot; if (wf_sum[k] > 0.0) ++er.wf_pos; }
    }

    er.gates = (f1.empty() ? 1 : 0) + (f2.empty() ? 1 : 0) + (f3.empty() ? 1 : 0) + (f4.empty() ? 1 : 0);

    // Display-only warning notes (exact match to v9.3.2)
    if (!sells_complete) notes.push_back("⚠️ Thiếu SELL cũ (>4.000)");
    if (er.deflated_z < 0.0) notes.push_back("⚠️ Z dưới E[max Z]");
    if (n_30d >= 5 && pnl_30d < -0.5) notes.push_back("⚠️ Âm 30d");
    if (tot_pnl > 0.0 && er.ex_top5 > 0.0 && er.ex_top5_pct < 10.0) notes.push_back("⚠️ exTop5 <10%");
    if (er.hedged_pct >= 7.0 && er.hedged_pct < MAX_HEDGED_PCT) notes.push_back("⚠️ Hedge sát trần (7-10%)");
    if (!open_baghold && tot_pnl > 0.0 && open_pnl < -0.20 * tot_pnl) notes.push_back("⚠️ Lỗ OPEN sát trần (20-35%)");

    std::string fl;
    auto app = [&](const std::vector<std::string>& v) {
        for (const auto& s : v) { if (!fl.empty()) fl += " • "; fl += s; }
    };
    app(f1); app(f2); app(f3); app(f4); app(notes);
    er.flags = fl.empty() ? "Pass 4/4 sạch" : fl;
    return er;
}

// ==================== FULL 4-STAGE HTTP/2 MULTIPLEXED v9.3.2 SCANNER ====================
static inline std::string fnv1a64_hex(std::string_view sv) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : sv) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return std::string(buf, 16);
}

static inline void run_scan_v932(const ScanParams& sp, Http2Reactor& http, TwoLayerCache& cache, bool dump_all_t3 = false) {
    http.reset_counters();
    const auto t0 = std::chrono::steady_clock::now();
    const double now_ts = static_cast<double>(std::time(nullptr));
    const double stop_ts = (sp.window_days > 0) ? (now_ts - static_cast<double>(sp.window_days) * 86400.0) : -1.0;

    std::vector<std::string> cats = sp.markets.empty() ? std::vector<std::string>{"WEATHER"} : sp.markets;
    const bool is_weather = (cats.size() == 1 && to_upper_ascii(cats[0]) == "WEATHER");

    // -------- STAGE 1: LEADERBOARD --------
    emit_progress(0.05, "⏳ Chặng 1: Kéo Leaderboard chuẩn v9.3.2 (HTTP/2 Multiplex)...");
    std::vector<std::string> periods = (sp.range == "CROSS_MA") ? std::vector<std::string>{"MONTH", "ALL"} : std::vector<std::string>{to_upper_ascii(sp.range)};
    std::vector<std::string> orders = sp.merge_vol ? std::vector<std::string>{"PNL", "VOL"} : std::vector<std::string>{to_upper_ascii(sp.order)};
    const int n_slices = static_cast<int>(periods.size() * orders.size());
    const int per_n = std::min(1000, static_cast<int>(std::ceil(static_cast<double>(sp.top_n) * (n_slices == 1 ? 1.5 : 0.85))));
    const int lim_req = std::min(500, std::max(50, per_n));
    const int max_lb_pages = (per_n + 499) / 500;

    struct LbSlice { std::string cat, per, ord, cursor; int collected = 0; bool done = false; };
    std::vector<LbSlice> slices;
    for (const auto& c : cats) {
        std::string cu = to_upper_ascii(c);
        if (cu == "ALL") cu = "OVERALL";
        for (const auto& p : periods)
            for (const auto& o : orders)
                slices.push_back({cu, p, o, "", 0, false});
    }

    struct LbRec {
        int rank = 999999;
        std::string name;
        std::string addr;
        std::string primary_market;
        double pnl = 0.0;
        double vol = 0.0;
        double pv = 0.0;
    };
    std::unordered_map<std::string, LbRec> wmap;

    for (int pg = 0; pg < max_lb_pages; ++pg) {
        std::vector<size_t> active;
        std::vector<std::string> urls, keys;
        for (size_t i = 0; i < slices.size(); ++i) {
            if (slices[i].done) continue;
            active.push_back(i);
            std::string u = "https://data-api.polymarket.com/v2/leaderboard?category=" + slices[i].cat +
                            "&time_period=" + slices[i].per + "&order_by=" + slices[i].ord;
            if (pg == 0) u += "&limit=" + std::to_string(lim_req);
            else u += "&cursor=" + http.url_encode(slices[i].cursor);
            urls.push_back(u);
            keys.push_back(""); // always fresh leaderboard
        }
        if (active.empty()) break;
        std::vector<std::string> bodies;
        http.batch_get(urls, keys, nullptr, static_cast<int64_t>(now_ts), sp.streams, bodies);

        for (size_t k = 0; k < active.size(); ++k) {
            auto& sl = slices[active[k]];
            if (bodies[k].empty()) { sl.done = true; continue; }
            int idx_in_pg = 0;
            double last_pnl = 1e9;
            std::string nc = jscan::parse_data_array(bodies[k], [&](std::string_view b, size_t& p) {
                std::string addr, name;
                double pnl = 0.0, vol = 0.0;
                int rank = sl.collected + 1;
                while (p < b.size()) {
                    jscan::skip_ws(b, p);
                    if (p >= b.size() || b[p] == '}') { ++p; break; }
                    if (b[p] == ',') { ++p; continue; }
                    auto key = jscan::read_str(b, p);
                    jscan::skip_ws(b, p);
                    if (p < b.size() && b[p] == ':') ++p;
                    jscan::skip_ws(b, p);
                    if (key == "user_id" || key == "proxy_wallet" || key == "proxyWallet" || key == "user_address" || key == "user" || key == "wallet" || key == "address") {
                        auto v = to_lower_ascii(trim_sv(jscan::read_str(b, p)));
                        if (v.size() == 42 && v[0] == '0' && v[1] == 'x') addr = v;
                    }
                    else if (key == "user_name" || key == "userName" || key == "name" || key == "pseudonym") {
                        auto v = trim_sv(jscan::read_str(b, p));
                        if (!v.empty() && name.empty()) name = v;
                    }
                    else if (key == "pnl" || key == "total_pnl") pnl = jscan::read_num(b, p, 0.0);
                    else if (key == "vol" || key == "volume" || key == "total_volume") vol = jscan::read_num(b, p, 0.0);
                    else if (key == "rank") rank = static_cast<int>(jscan::read_num(b, p, static_cast<double>(rank)));
                    else jscan::skip_val(b, p);
                }
                ++idx_in_pg;
                last_pnl = pnl;
                if (sl.collected >= per_n) return;
                ++sl.collected;
                if (addr.empty()) return;
                if (name.empty()) name = addr.substr(0, 6) + "..." + addr.substr(addr.size() - 4);
                double pv = (vol > 0.0) ? (std::round(pnl / vol * 10000.0) / 100.0) : 0.0;
                auto it = wmap.find(addr);
                if (it == wmap.end() || pnl > it->second.pnl) {
                    int best_r = (it == wmap.end()) ? rank : std::min(rank, it->second.rank);
                    wmap[addr] = {best_r, name, addr, sl.cat, pnl, vol, pv};
                } else {
                    it->second.rank = std::min(rank, it->second.rank);
                }
            });
            if (nc.empty() || idx_in_pg == 0 || sl.collected >= per_n || (sl.ord == "PNL" && last_pnl < MIN_NET_PNL)) {
                sl.done = true;
            } else {
                sl.cursor = nc;
            }
        }
    }

    std::vector<LbRec> lb_all;
    lb_all.reserve(wmap.size());
    for (auto& [a, rec] : wmap) lb_all.push_back(std::move(rec));
    std::sort(lb_all.begin(), lb_all.end(), [](const LbRec& a, const LbRec& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        return a.pnl > b.pnl;
    });

    const int total_lb = static_cast<int>(lb_all.size());
    const double emax_z = std::round(calc_emax_z(std::max(2, total_lb)) * 100.0) / 100.0;
    const double fwer_z = std::round(calc_fwer_z(std::max(2, total_lb), 0.05) * 100.0) / 100.0;

    std::vector<LbRec> s1_pass;
    for (const auto& r : lb_all) {
        if (r.pnl >= MIN_NET_PNL && r.pv >= MIN_PV_PCT) {
            s1_pass.push_back(r);
            if (static_cast<int>(s1_pass.size()) >= sp.top_n) break;
        }
    }
    const int drop_s1 = total_lb - static_cast<int>(s1_pass.size());

    // -------- STAGE 2 (TIER 1): BUY <= 7d (WITH FALLBACK) & QUICK NO-SELL >= 60% --------
    emit_progress(0.18, "⚡ Chặng 2: Kiểm tra BUY ≤ 7d & Quick No-Sell (" + std::to_string(s1_pass.size()) + " ví)...");
    std::vector<std::string> t1_urls, t1_keys;
    t1_urls.reserve(s1_pass.size());
    t1_keys.reserve(s1_pass.size());
    for (const auto& r : s1_pass) {
        t1_urls.push_back("https://data-api.polymarket.com/v2/activity?user=" + r.addr + "&limit=100");
        t1_keys.push_back("v932_t1a:" + r.addr);
    }
    std::vector<std::shared_ptr<const std::string>> t1_bodies;
    http.batch_get_shared(t1_urls, t1_keys, &cache, static_cast<int64_t>(now_ts), sp.streams, t1_bodies, 180);

    struct T1Parsed { std::vector<SlimAct> acts; double last_buy_ts = -1.0; };
    std::vector<T1Parsed> t1_parsed(s1_pass.size());
    pm_pool().parallel_for(s1_pass.size(), [&](size_t i) {
        if (!t1_bodies[i]) return;
        parse_activity_page(*t1_bodies[i], -1.0, t1_parsed[i].acts);
        double lb_ts = -1.0;
        for (const auto& a : t1_parsed[i].acts) {
            if (a.type == AT_TRADE && a.side == AS_BUY && a.timestamp > lb_ts) lb_ts = a.timestamp;
        }
        t1_parsed[i].last_buy_ts = lb_ts;
    });

    std::vector<size_t> fb_idx;
    std::vector<std::string> fb_urls, fb_keys;
    for (size_t i = 0; i < s1_pass.size(); ++i) {
        bool need_fb = (t1_parsed[i].acts.size() >= 100) &&
            (t1_parsed[i].last_buy_ts < 0.0 || (now_ts - t1_parsed[i].last_buy_ts) / 86400.0 > MAX_INACTIVE_DAYS);
        if (need_fb) {
            fb_idx.push_back(i);
            fb_urls.push_back("https://data-api.polymarket.com/v2/activity?user=" + s1_pass[i].addr + "&type=TRADE&side=BUY&limit=20");
            fb_keys.push_back("v932_t1fb:" + s1_pass[i].addr);
        }
    }
    if (!fb_idx.empty()) {
        std::vector<std::shared_ptr<const std::string>> fb_bodies;
        http.batch_get_shared(fb_urls, fb_keys, &cache, static_cast<int64_t>(now_ts), sp.streams, fb_bodies, 180);
        pm_pool().parallel_for(fb_idx.size(), [&](size_t k) {
            if (!fb_bodies[k]) return;
            std::vector<SlimAct> eb;
            parse_activity_page(*fb_bodies[k], -1.0, eb);
            double lb_ts = t1_parsed[fb_idx[k]].last_buy_ts;
            for (const auto& a : eb) {
                if (a.type == AT_TRADE && a.side == AS_BUY && a.timestamp > lb_ts) lb_ts = a.timestamp;
            }
            t1_parsed[fb_idx[k]].last_buy_ts = lb_ts;
        });
    }

    std::vector<LbRec> t1_pass;
    t1_pass.reserve(s1_pass.size());
    for (size_t i = 0; i < s1_pass.size(); ++i) {
        double lb = t1_parsed[i].last_buy_ts;
        if (lb < 0.0 || (now_ts - lb) / 86400.0 > MAX_INACTIVE_DAYS) continue;
        std::unordered_map<std::string_view, int> cid_sells;
        cid_sells.reserve(64);
        for (const auto& a : t1_parsed[i].acts) {
            if (a.type != AT_TRADE || a.condition_id.empty()) continue;
            auto& cnt = cid_sells[a.condition_id];
            if (a.side == AS_SELL) ++cnt;
        }
        if (cid_sells.size() >= 10) {
            int zs = 0;
            for (const auto& [c, cnt] : cid_sells) if (cnt == 0) ++zs;
            if (100.0 * static_cast<double>(zs) / static_cast<double>(cid_sells.size()) < QUICK_NO_SELL_PCT) continue;
        }
        t1_pass.push_back(s1_pass[i]);
    }
    const int drop_t1 = static_cast<int>(s1_pass.size()) - static_cast<int>(t1_pass.size());

    // -------- STAGE 3 (TIER 2): ALL 4 SETTLED STATUSES IN 1 PARALLEL HTTP/2 WAVE --------
    emit_progress(0.38, "⚡ Chặng 3: Soi 4 trạng thái kèo đóng & chặn Bot 30d (" + std::to_string(t1_pass.size()) + " ví)...");
    const std::string win_tag = "w" + std::to_string(sp.window_days);
    std::vector<std::string> t2_urls, t2_keys;
    t2_urls.reserve(t1_pass.size() * 4);
    t2_keys.reserve(t1_pass.size() * 4);
    for (const auto& r : t1_pass) {
        for (int s = 0; s < 4; ++s) {
            std::string u = "https://data-api.polymarket.com/v2/positions?user=" + r.addr +
                            "&status=" + std::string(SETTLED_STATUSES[s]) + "&limit=500";
            if (s == 0) u += "&sort_by=TIMESTAMP&sort_direction=DESC";
            t2_urls.push_back(u);
            t2_keys.push_back("v932_t2_" + win_tag + "_" + std::to_string(s) + ":" + r.addr);
        }
    }
    std::vector<std::shared_ptr<const std::string>> t2_bodies;
    http.batch_get_shared(t2_urls, t2_keys, &cache, static_cast<int64_t>(now_ts), sp.streams, t2_bodies);

    struct T2State {
        LbRec lb;
        PageMeta st_meta[4];
        bool passed = false;
        bool rejected = false;
        std::string rej_code;
        std::vector<SlimPos> settled_all;
        std::vector<SlimPos> open_all;
        std::vector<SlimAct> act_all;
        FlatSet<std::string_view> seen_m30;
        bool sells_complete = true;
    };
    std::vector<T2State> t2_states(t1_pass.size());
    const double cut_30d = now_ts - 30.0 * 86400.0;

    // Parse all 4 statuses per wallet + dedup + 30d bot cap in parallel across all cores!
    pm_pool().parallel_for(t1_pass.size(), [&](size_t i) {
        auto& st = t2_states[i];
        st.lb = t1_pass[i];
        std::vector<SlimPos> st_rows[4];
        bool any_more = false;
        for (int s = 0; s < 4; ++s) {
            double st_stop = (s == 0) ? stop_ts : -1.0;
            const auto& bp = t2_bodies[i * 4 + s];
            if (bp && !bp->empty()) {
                st.st_meta[s] = parse_positions_page(*bp, SETTLED_STATUS_ENUM[s], st_stop, st_rows[s]);
                if (st.st_meta[s].has_more && !st.st_meta[s].stopped && !st.st_meta[s].next_cursor.empty()) any_more = true;
            }
        }
        size_t tot_st = 0;
        for (int s = 0; s < 4; ++s) tot_st += st_rows[s].size();

        struct S3Dedup { const SlimPos* ptr; uint8_t prio; };
        FlatMap<DedupKey, S3Dedup, DedupKeyHash> dmap;
        dmap.reserve(tot_st + 16);
        for (int s = 0; s < 4; ++s) {
            uint8_t pr = static_cast<uint8_t>(SETTLED_STATUS_ENUM[s]);
            for (const auto& p : st_rows[s]) {
                DedupKey dk = !p.token_id.empty()
                    ? DedupKey{true, p.token_id, {}}
                    : DedupKey{false, p.condition_id, p.outcome_norm.sv()};
                auto [val, ins] = dmap.emplace_or_get(dk, S3Dedup{&p, pr});
                if (!ins && pr > val->prio) *val = {&p, pr};
            }
        }
        FlatSet<std::string_view> m30_u;
        m30_u.reserve(dmap.size());
        double net_pnl = 0.0;
        for (const auto& sl : dmap.slots) {
            if (!sl.h) continue;
            const SlimPos* p = sl.val.ptr;
            net_pnl += p->realized_pnl + (p->has_unrealized ? p->unrealized_pnl : 0.0);
            if (p->status != PS_OPEN && p->last_event_at > 0.0 && p->last_event_at >= cut_30d) {
                if (!p->condition_id.empty()) m30_u.insert(p->condition_id);
                else if (!p->token_id.empty()) m30_u.insert(p->token_id);
            }
        }
        if (static_cast<int>(m30_u.size()) > MAX_MARKETS_30D) return;
        if (!any_more && static_cast<int>(dmap.size()) < MIN_MARKETS) return;
        if (!any_more && net_pnl <= 0.0) return;

        st.passed = true;
        st.settled_all.reserve(tot_st);
        st.seen_m30 = std::move(m30_u);
        for (int s = 0; s < 4; ++s) {
            for (auto& r : st_rows[s]) st.settled_all.push_back(r);
        }
    });

    std::vector<T2State> t3_list;
    t3_list.reserve(t1_pass.size());
    for (auto& st : t2_states) {
        if (st.passed) t3_list.push_back(std::move(st));
    }
    const int drop_t2 = static_cast<int>(t1_pass.size()) - static_cast<int>(t3_list.size());

    // -------- STAGE 4 (TIER 3): ZERO-BARRIER STREAMING PIPELINE (SETTLED + OPEN + ACTIVITY) --------
    emit_progress(0.58, "🔬 Chặng 4: Streaming HTTP/2 Zero-Barrier (" + std::to_string(t3_list.size()) + " ví)...");
    const std::string start_q = (stop_ts > 0.0) ? ("&start=" + std::to_string(static_cast<int64_t>(stop_ts))) : "";

    enum StreamKind { SK_SETTLED_BASE = 0, SK_OPEN = 4, SK_SELL = 5, SK_BUY = 6, SK_SPLIT = 7, SK_MERGE = 8 };
    struct PerWalletStream {
        bool act_started = false;
        int settled_pending = 0;
        std::array<int, 4> settled_pg = {0, 0, 0, 0};
        std::array<int, 5> act_pg = {0, 0, 0, 0, 0};
        std::array<int, 5> act_max = {3, MAX_ACT_PAGES, MAX_ACT_PAGES, 2, 2};
        std::array<std::string, 5> act_cur;
    };
    std::vector<PerWalletStream> pw(t3_list.size());
    std::vector<Http2Reactor::StreamJob> init_jobs;
    init_jobs.reserve(t3_list.size() * 6);

    auto make_act_job = [&](size_t wi, int sk_off) -> Http2Reactor::StreamJob {
        const std::string& addr = t3_list[wi].lb.addr;
        const int pg = pw[wi].act_pg[sk_off];
        const std::string& cur = pw[wi].act_cur[sk_off];
        std::string u;
        if (sk_off == 0) {
            u = "https://data-api.polymarket.com/v2/positions?user=" + addr + "&status=OPEN";
        } else {
            u = "https://data-api.polymarket.com/v2/activity?user=" + addr;
            if (sk_off == 1) u += "&type=TRADE&side=SELL" + start_q;
            else if (sk_off == 2) u += "&type=TRADE&side=BUY" + start_q;
            else if (sk_off == 3) u += "&type=SPLIT" + start_q;
            else u += "&type=MERGE" + start_q;
        }
        if (pg == 0) u += "&limit=500";
        else u += "&cursor=" + http.url_encode(cur);
        std::string key = "v932_s" + std::to_string(sk_off) + "_" + win_tag + "_p" + std::to_string(pg) + ":" + addr + ":" + fnv1a64_hex(cur);
        int64_t tag = static_cast<int64_t>((wi << 4) | (SK_OPEN + sk_off));
        return Http2Reactor::StreamJob{u, key, -1, tag};
    };

    auto start_act_streams = [&](size_t wi, const std::function<void(Http2Reactor::StreamJob)>& enqueue) {
        if (t3_list[wi].rejected || pw[wi].act_started) return;
        pw[wi].act_started = true;
        for (int sk_off = 0; sk_off < 5; ++sk_off) {
            enqueue(make_act_job(wi, sk_off));
        }
    };

    for (size_t i = 0; i < t3_list.size(); ++i) {
        auto& w = t3_list[i];
        if (w.rejected) continue;
        for (int st = 0; st < 4; ++st) {
            auto& m = w.st_meta[st];
            if (m.has_more && !m.stopped && !m.next_cursor.empty()) {
                pw[i].settled_pending++;
                pw[i].settled_pg[st] = 1;
                std::string u = "https://data-api.polymarket.com/v2/positions?user=" + w.lb.addr +
                                "&status=" + std::string(SETTLED_STATUSES[st]);
                if (st == 0) u += "&sort_by=TIMESTAMP&sort_direction=DESC";
                u += "&cursor=" + http.url_encode(m.next_cursor);
                std::string key = "v932_t3p_" + win_tag + "_" + std::to_string(st) + "_1:" + w.lb.addr + ":" + fnv1a64_hex(m.next_cursor);
                int64_t tag = static_cast<int64_t>((i << 4) | st);
                init_jobs.push_back(Http2Reactor::StreamJob{u, key, -1, tag});
            }
        }
        if (pw[i].settled_pending == 0) {
            pw[i].act_started = true;
            for (int sk_off = 0; sk_off < 5; ++sk_off) {
                init_jobs.push_back(make_act_job(i, sk_off));
            }
        }
    }

    std::vector<std::shared_ptr<const std::string>> stage4_keep_alive;
    stage4_keep_alive.reserve(t3_list.size() * 12);
    struct ParsedHit {
        PageMeta pm;
        std::vector<SlimPos> pos;
        std::vector<SlimAct> act;
    };

    http.stream_run_shared(init_jobs, &cache, static_cast<int64_t>(now_ts), sp.streams,
        [&](std::vector<Http2Reactor::StreamHit>& hits, std::function<void(Http2Reactor::StreamJob)> enqueue) {
            std::vector<ParsedHit> parsed(hits.size());
            // Parse the entire wave of pages in parallel across all physical cores!
            pm_pool().parallel_for(hits.size(), [&](size_t idx) {
                const auto& h = hits[idx];
                const size_t wi = static_cast<size_t>(h.tag >> 4);
                const int kind = static_cast<int>(h.tag & 0xF);
                if (t3_list[wi].rejected || !h.ok || !h.body || h.body->empty()) return;
                if (kind < 4) {
                    double st_stop = (kind == 0) ? stop_ts : -1.0;
                    parsed[idx].pm = parse_positions_page(*h.body, SETTLED_STATUS_ENUM[kind], st_stop, parsed[idx].pos);
                } else if (kind == SK_OPEN) {
                    parsed[idx].pm = parse_positions_page(*h.body, PS_OPEN, -1.0, parsed[idx].pos);
                } else {
                    parsed[idx].pm = parse_activity_page(*h.body, stop_ts, parsed[idx].act);
                }
            });

            // Pin JSON buffers so zero-copy string_views remain valid through Stage 5
            for (auto& h : hits) if (h.body) stage4_keep_alive.push_back(h.body);
            for (size_t idx = 0; idx < hits.size(); ++idx) {
                const auto& h = hits[idx];
                const size_t wi = static_cast<size_t>(h.tag >> 4);
                const int kind = static_cast<int>(h.tag & 0xF);
                auto& w = t3_list[wi];
                if (w.rejected) continue;

                if (kind < 4) {
                    pw[wi].settled_pending--;
                    if (h.ok && h.body && !h.body->empty()) {
                        w.st_meta[kind] = std::move(parsed[idx].pm);
                        auto& more = parsed[idx].pos;
                        w.settled_all.reserve(w.settled_all.size() + more.size());
                        for (const auto& r : more) {
                            if (r.status != PS_OPEN && r.last_event_at > 0.0 && r.last_event_at >= cut_30d) {
                                if (!r.condition_id.empty()) w.seen_m30.insert(r.condition_id);
                                else if (!r.token_id.empty()) w.seen_m30.insert(r.token_id);
                            }
                            w.settled_all.push_back(r);
                        }
                        if (static_cast<int>(w.seen_m30.size()) > MAX_MARKETS_30D) {
                            w.rejected = true; w.rej_code = "BOT_30D"; continue;
                        }
                        if (static_cast<int>(w.settled_all.size()) > MAX_MARKETS_WINDOW) {
                            w.rejected = true; w.rej_code = "WINDOW_CAP"; continue;
                        }
                        auto& m = w.st_meta[kind];
                        if (m.has_more && !m.stopped && !m.next_cursor.empty()) {
                            if (pw[wi].settled_pg[kind] >= 9) {
                                w.rejected = true; w.rej_code = "WINDOW_CAP"; continue;
                            }
                            pw[wi].settled_pg[kind]++;
                            pw[wi].settled_pending++;
                            std::string u = "https://data-api.polymarket.com/v2/positions?user=" + w.lb.addr +
                                            "&status=" + std::string(SETTLED_STATUSES[kind]);
                            if (kind == 0) u += "&sort_by=TIMESTAMP&sort_direction=DESC";
                            u += "&cursor=" + http.url_encode(m.next_cursor);
                            std::string key = "v932_t3p_" + win_tag + "_" + std::to_string(kind) + "_" +
                                              std::to_string(pw[wi].settled_pg[kind]) + ":" + w.lb.addr + ":" + fnv1a64_hex(m.next_cursor);
                            enqueue(Http2Reactor::StreamJob{u, key, -1, h.tag});
                            continue;
                        }
                    }
                    if (pw[wi].settled_pending == 0) {
                        if (static_cast<int>(w.seen_m30.size()) > MAX_MARKETS_30D) {
                            w.rejected = true; w.rej_code = "BOT_30D"; continue;
                        }
                        start_act_streams(wi, enqueue);
                    }
                } else {
                    const int sk_off = kind - SK_OPEN;
                    pw[wi].act_pg[sk_off]++;
                    if (!h.ok || !h.body || h.body->empty()) continue;
                    const auto& pm = parsed[idx].pm;
                    if (sk_off == 0) {
                        auto& more = parsed[idx].pos;
                        w.open_all.reserve(w.open_all.size() + more.size());
                        for (auto& r : more) w.open_all.push_back(std::move(r));
                    } else {
                        auto& more = parsed[idx].act;
                        w.act_all.reserve(w.act_all.size() + more.size());
                        for (auto& r : more) w.act_all.push_back(std::move(r));
                    }
                    bool cont = pm.has_more && !pm.stopped && !pm.next_cursor.empty() && pm.next_cursor != pw[wi].act_cur[sk_off];
                    if (cont && pw[wi].act_pg[sk_off] < pw[wi].act_max[sk_off]) {
                        pw[wi].act_cur[sk_off] = pm.next_cursor;
                        enqueue(make_act_job(wi, sk_off));
                    } else if (sk_off == 1 && cont) {
                        w.sells_complete = false;
                    }
                }
            }
        });

    emit_progress(0.93, "⚡ Chấm 4 Lưới chuẩn v9.3.2 (Event-Z Weather + Hold + ZeroSell)...");
    struct CandOut {
        LbRec lb;
        EvalResult ev;
        bool rejected = false;
        std::string rej_code;
        bool valid = false;
    };
    std::vector<CandOut> eval_slots(t3_list.size());
    // Evaluate all T3 wallets in parallel across all cores!
    pm_pool().parallel_for(t3_list.size(), [&](size_t i) {
        auto& w = t3_list[i];
        if (w.rejected) {
            eval_slots[i] = {w.lb, EvalResult{}, true, w.rej_code, true};
            return;
        }
        std::vector<SlimPos> full_pos = std::move(w.settled_all);
        full_pos.reserve(full_pos.size() + w.open_all.size());
        for (auto& op : w.open_all) full_pos.push_back(std::move(op));
        if (count_unique_markets_30d(full_pos, now_ts) > MAX_MARKETS_30D) {
            eval_slots[i] = {w.lb, EvalResult{}, true, "BOT_30D", true};
            return;
        }
        auto ledger = build_ledger(full_pos, w.act_all, w.sells_complete, sp.window_days, now_ts);
        bool w_weather = is_weather || (w.lb.primary_market == "WEATHER");
        EvalResult ev = evaluate_v932(ledger, w_weather, emax_z, w.sells_complete, now_ts);
        eval_slots[i] = {w.lb, std::move(ev), false, "", true};
    });

    std::vector<CandOut> cands, all_t3;
    cands.reserve(t3_list.size());
    for (auto& slot : eval_slots) {
        if (!slot.valid) continue;
        if (dump_all_t3) all_t3.push_back(slot);
        if (!slot.rejected && slot.ev.gates >= 3) cands.push_back(std::move(slot));
    }

    std::sort(cands.begin(), cands.end(), [](const CandOut& a, const CandOut& b) {
        if (a.ev.gates != b.ev.gates) return a.ev.gates > b.ev.gates;
        if (std::fabs(a.ev.deflated_z - b.ev.deflated_z) > 1e-6) return a.ev.deflated_z > b.ev.deflated_z;
        return a.ev.roi_pct > b.ev.roi_pct;
    });

    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    int pass4 = 0, pass3 = 0;
    for (const auto& c : cands) { if (c.ev.gates == 4) ++pass4; else ++pass3; }

    auto jesc = [](std::string_view s) {
        std::string o; o.reserve(s.size() + 8);
        for (char c : s) {
            if (c == '"') o += "\\\"";
            else if (c == '\\') o += "\\\\";
            else if (c == '\n' || c == '\r' || c == '\t') o += ' ';
            else o += c;
        }
        return o;
    };

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3);
    oss << "{\"type\":\"result\",\"engine\":\"Polymarket Pro v9.3.2 Exact Parity (C++23 HTTP/2 Multiplex)\","
        << "\"elapsed\":" << elapsed << ",\"total_lb\":" << total_lb
        << ",\"drop_s1\":" << drop_s1 << ",\"drop_t1\":" << drop_t1 << ",\"drop_t2\":" << drop_t2
        << ",\"t3_audited\":" << t3_list.size() << ",\"pass4\":" << pass4 << ",\"pass3\":" << pass3
        << ",\"emax_z\":" << emax_z << ",\"fwer_z\":" << fwer_z
        << ",\"rate_429\":" << http.rate_429 << ",\"http_calls\":" << http.http_calls
        << ",\"cache_hits\":" << http.cache_hits << ",\"cached\":" << cache.count()
        << ",\"candidates\":[";

    const auto& emit_list = dump_all_t3 ? all_t3 : cands;
    for (size_t i = 0; i < emit_list.size(); ++i) {
        const auto& c = emit_list[i];
        if (i) oss << ",";
        oss << "{\"addr\":\"" << c.lb.addr << "\",\"name\":\"" << jesc(c.lb.name)
            << "\",\"primary_market\":\"" << c.lb.primary_market
            << "\",\"reject\":\"" << c.rej_code
            << "\",\"gates\":" << c.ev.gates
            << ",\"alpha\":" << std::max(0.0, 50.0 + c.ev.deflated_z * 15.0)
            << ",\"pnl\":" << c.ev.tot_pnl << ",\"cost\":" << c.ev.tot_cost
            << ",\"roi\":" << c.ev.roi_pct << ",\"edge\":" << c.ev.cap_edge_pct
            << ",\"z\":" << c.ev.z_score << ",\"deflated_z\":" << c.ev.deflated_z
            << ",\"ex5\":" << c.ev.ex_top5 << ",\"ex5_pct\":" << c.ev.ex_top5_pct
            << ",\"core\":" << c.ev.core_pct << ",\"high_fav\":" << c.ev.high_fav_pct
            << ",\"nosell\":" << c.ev.zero_sell_pct << ",\"redeem\":" << c.ev.redeem_pnl_pct
            << ",\"med_hold\":" << c.ev.med_hold << ",\"live_cap\":" << c.ev.live_cap_pct
            << ",\"pnl30\":" << c.ev.pnl_30d << ",\"roi30\":" << c.ev.roi_30d << ",\"n30\":" << c.ev.n_30d
            << ",\"med_pos\":" << c.ev.med_pos << ",\"hedge\":" << c.ev.hedged_pct
            << ",\"open_pnl\":" << c.ev.open_pnl
            << ",\"events\":" << c.ev.n_events << ",\"n_matched\":" << c.ev.n_matched
            << ",\"m30\":" << c.ev.markets_30d
            << ",\"st_pos\":" << c.ev.streak_pos << ",\"st_tot\":" << c.ev.streak_tot
            << ",\"wf_pos\":" << c.ev.wf_pos << ",\"wf_tot\":" << c.ev.wf_tot
            << ",\"warnings\":\"" << jesc(c.ev.flags) << "\"}";
    }
    oss << "]}\n";
    std::string out = oss.str();
    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fflush(stdout);
}

} // namespace v932
