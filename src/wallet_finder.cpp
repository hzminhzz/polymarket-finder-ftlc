#include "wallet_types.hpp"

#include "simdjson.h"

#include <curl/curl.h>
#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

constexpr const char* VERSION = "10.0-cpp";
constexpr const char* BASE_V2 = "https://data-api.polymarket.com/v2";
constexpr int64_t CACHE_TTL_SEC = 12 * 3600;
constexpr double HEDGE_MIN_USDC = 10.0;

std::string json_escape(std::string_view sv) {
    std::string out;
    out.reserve(sv.size() + 8);
    for (unsigned char c : sv) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string to_upper_ascii(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

bool is_evm_addr(std::string_view sv) noexcept {
    if (sv.size() != 42 || sv[0] != '0' || (sv[1] != 'x' && sv[1] != 'X')) return false;
    for (size_t i = 2; i < 42; ++i) {
        const char c = sv[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

// Fast ISO-8601 / Unix epoch parser -> unix seconds (0 = invalid)
int64_t parse_epoch_sec(simdjson::dom::element el) noexcept {
    double dv = 0.0;
    if (el.get_double().get(dv) == simdjson::SUCCESS && std::isfinite(dv) && dv > 0.0) {
        if (dv > 1e11) dv /= 1000.0;
        return static_cast<int64_t>(dv);
    }
    int64_t iv = 0;
    if (el.get_int64().get(iv) == simdjson::SUCCESS && iv > 0) {
        return iv > 100'000'000'000LL ? (iv / 1000LL) : iv;
    }
    std::string_view sv;
    if (el.get_string().get(sv) == simdjson::SUCCESS && !sv.empty()) {
        // Numeric string?
        bool all_num = true;
        for (char c : sv) {
            if ((c < '0' || c > '9') && c != '.') { all_num = false; break; }
        }
        if (all_num) {
            double v = std::strtod(std::string(sv).c_str(), nullptr);
            if (std::isfinite(v) && v > 0.0) {
                if (v > 1e11) v /= 1000.0;
                return static_cast<int64_t>(v);
            }
        }
        // ISO-8601 YYYY-MM-DDTHH:MM:SS
        if (sv.size() >= 19 && sv[4] == '-' && sv[7] == '-') {
            struct tm tmv{};
            tmv.tm_year = std::atoi(std::string(sv.substr(0, 4)).c_str()) - 1900;
            tmv.tm_mon  = std::atoi(std::string(sv.substr(5, 2)).c_str()) - 1;
            tmv.tm_mday = std::atoi(std::string(sv.substr(8, 2)).c_str());
            tmv.tm_hour = std::atoi(std::string(sv.substr(11, 2)).c_str());
            tmv.tm_min  = std::atoi(std::string(sv.substr(14, 2)).c_str());
            tmv.tm_sec  = std::atoi(std::string(sv.substr(17, 2)).c_str());
            time_t tt = ::timegm(&tmv);
            if (tt > 0) return static_cast<int64_t>(tt);
        }
    }
    return 0;
}

double parse_double_any(simdjson::dom::element el, double def = 0.0) noexcept {
    double dv = 0.0;
    if (el.get_double().get(dv) == simdjson::SUCCESS) {
        return std::isfinite(dv) ? dv : def;
    }
    int64_t iv = 0;
    if (el.get_int64().get(iv) == simdjson::SUCCESS) {
        return static_cast<double>(iv);
    }
    std::string_view sv;
    if (el.get_string().get(sv) == simdjson::SUCCESS && !sv.empty()) {
        char* end = nullptr;
        double v = std::strtod(std::string(sv).c_str(), &end);
        if (end && end != sv.data() && std::isfinite(v)) return v;
    }
    return def;
}

std::string get_str_any(simdjson::dom::object obj, std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
        std::string_view sv;
        if (obj[k].get_string().get(sv) == simdjson::SUCCESS && !sv.empty()) {
            return std::string(sv);
        }
    }
    return {};
}

double get_dbl_any(simdjson::dom::object obj, std::initializer_list<const char*> keys, double def = 0.0) {
    for (const char* k : keys) {
        simdjson::dom::element el;
        if (obj[k].get(el) == simdjson::SUCCESS && !el.is_null()) {
            return parse_double_any(el, def);
        }
    }
    return def;
}

int64_t get_ts_any(simdjson::dom::object obj, std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
        simdjson::dom::element el;
        if (obj[k].get(el) == simdjson::SUCCESS && !el.is_null()) {
            int64_t ts = parse_epoch_sec(el);
            if (ts > 0) return ts;
        }
    }
    return 0;
}

std::string normalize_event_slug(std::string_view slug) {
    std::string s = to_lower_ascii(slug);
    const size_t pos = s.find("-on-");
    if (pos == std::string::npos) return s;
    // Keep prefix + "-on-<month>-<day>[-<year>]"
    size_t p = pos + 4;
    size_t dash1 = s.find('-', p);
    if (dash1 == std::string::npos) return s;
    size_t dash2 = s.find('-', dash1 + 1);
    if (dash2 == std::string::npos) return s;
    // Check if next segment is 4-digit year
    if (dash2 + 5 <= s.size() &&
        std::isdigit(static_cast<unsigned char>(s[dash2 + 1])) &&
        std::isdigit(static_cast<unsigned char>(s[dash2 + 2])) &&
        std::isdigit(static_cast<unsigned char>(s[dash2 + 3])) &&
        std::isdigit(static_cast<unsigned char>(s[dash2 + 4])) &&
        (dash2 + 5 == s.size() || s[dash2 + 5] == '-')) {
        return s.substr(0, dash2 + 5);
    }
    return s.substr(0, dash2);
}

int status_priority(std::string_view st) noexcept {
    if (st == "CLOSED") return 5;
    if (st == "REDEEMABLE_LOST") return 4;
    if (st == "REDEEMABLE") return 3;
    if (st == "MERGEABLE") return 2;
    if (st == "OPEN") return 1;
    return 0;
}

// ======================== SQLite3 WAL + Zlib Disk Cache ========================
class SqliteCache {
    sqlite3* db_ = nullptr;
    std::mutex mu_;

public:
    explicit SqliteCache(const std::string& path) {
        if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
            db_ = nullptr;
            return;
        }
        sqlite3_busy_timeout(db_, 20000);
        sqlite3_exec(db_, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;", nullptr, nullptr, nullptr);
        sqlite3_exec(
            db_,
            "CREATE TABLE IF NOT EXISTS api_cache ("
            "cache_key TEXT PRIMARY KEY, updated_at INTEGER NOT NULL, payload BLOB NOT NULL);"
            "CREATE INDEX IF NOT EXISTS idx_api_cache_ts ON api_cache(updated_at);",
            nullptr, nullptr, nullptr);
    }

    ~SqliteCache() {
        if (db_) sqlite3_close(db_);
    }

    bool get(const std::string& key, int64_t now_ts, std::string& out_json) {
        if (!db_) return false;
        std::lock_guard<std::mutex> lk(mu_);
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT updated_at, payload FROM api_cache WHERE cache_key = ?", -1, &st, nullptr) != SQLITE_OK) {
            return false;
        }
        sqlite3_bind_text(st, 1, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
        bool ok = false;
        if (sqlite3_step(st) == SQLITE_ROW) {
            const int64_t ts = sqlite3_column_int64(st, 0);
            if (now_ts - ts <= CACHE_TTL_SEC) {
                const void* blob = sqlite3_column_blob(st, 1);
                const int blen = sqlite3_column_bytes(st, 1);
                if (blob && blen > 4) {
                    uint32_t orig_len = 0;
                    std::memcpy(&orig_len, blob, 4);
                    if (orig_len > 0 && orig_len < 64u * 1024u * 1024u) {
                        out_json.resize(orig_len);
                        uLongf dlen = orig_len;
                        if (::uncompress(reinterpret_cast<Bytef*>(out_json.data()), &dlen,
                                         static_cast<const Bytef*>(blob) + 4, static_cast<uLong>(blen - 4)) == Z_OK) {
                            out_json.resize(dlen);
                            ok = true;
                        }
                    }
                }
            }
        }
        sqlite3_finalize(st);
        return ok;
    }

    void put(const std::string& key, int64_t now_ts, const std::string& json_data) {
        if (!db_ || json_data.empty()) return;
        uLongf bound = ::compressBound(static_cast<uLong>(json_data.size()));
        std::vector<uint8_t> buf(4 + bound);
        uint32_t orig_len = static_cast<uint32_t>(json_data.size());
        std::memcpy(buf.data(), &orig_len, 4);
        uLongf clen = bound;
        if (::compress2(buf.data() + 4, &clen,
                        reinterpret_cast<const Bytef*>(json_data.data()),
                        static_cast<uLong>(json_data.size()), 3) != Z_OK) {
            return;
        }
        std::lock_guard<std::mutex> lk(mu_);
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, "INSERT OR REPLACE INTO api_cache (cache_key, updated_at, payload) VALUES (?, ?, ?)", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 2, now_ts);
            sqlite3_bind_blob(st, 3, buf.data(), static_cast<int>(4 + clen), SQLITE_TRANSIENT);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
    }

    int64_t count_valid(int64_t now_ts) {
        if (!db_) return 0;
        std::lock_guard<std::mutex> lk(mu_);
        sqlite3_stmt* st = nullptr;
        int64_t cnt = 0;
        if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM api_cache WHERE updated_at >= ?", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, now_ts - CACHE_TTL_SEC);
            if (sqlite3_step(st) == SQLITE_ROW) cnt = sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
        return cnt;
    }

    void clear() {
        if (!db_) return;
        std::lock_guard<std::mutex> lk(mu_);
        sqlite3_exec(db_, "DELETE FROM api_cache; VACUUM;", nullptr, nullptr, nullptr);
    }
};

// ======================== HTTP/2 Thread-Local libcurl Client ========================
class HttpClient {
    std::atomic<int64_t> cooldown_until_ms_{0};
    std::atomic<int64_t> rate_429_{0};

    static size_t write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
        auto* s = static_cast<std::string*>(userdata);
        s->append(ptr, size * nmemb);
        return size * nmemb;
    }

    static int64_t mono_ms() noexcept {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    static CURL* tls_handle() {
        thread_local struct HandleWrap {
            CURL* h = nullptr;
            HandleWrap() { h = curl_easy_init(); }
            ~HandleWrap() { if (h) curl_easy_cleanup(h); }
        } wrap;
        return wrap.h;
    }

public:
    int64_t rate_429() const noexcept { return rate_429_.load(std::memory_order_relaxed); }

    bool get_json(const std::string& url, std::string& out_body, int attempts = 3) {
        CURL* curl = tls_handle();
        if (!curl) return false;
        for (int i = 0; i < attempts; ++i) {
            const int64_t wait_ms = cooldown_until_ms_.load(std::memory_order_relaxed) - mono_ms();
            if (wait_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(wait_ms, 3000)));
            }
            out_body.clear();
            curl_easy_reset(curl);
            curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
            curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
            curl_easy_setopt(curl, CURLOPT_USERAGENT, "Polymarket-Wallet-Finder/10.0-cpp");
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 18L);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out_body);

            CURLcode rc = curl_easy_perform(curl);
            if (rc != CURLE_OK) {
                std::this_thread::sleep_for(std::chrono::milliseconds(300 * (i + 1)));
                continue;
            }
            long code = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
            if (code == 200) return true;
            if (code == 429) {
                rate_429_.fetch_add(1, std::memory_order_relaxed);
                const int64_t backoff = 1000LL * (i + 1);
                const int64_t target = mono_ms() + std::min<int64_t>(2000, backoff);
                int64_t prev = cooldown_until_ms_.load(std::memory_order_relaxed);
                while (target > prev && !cooldown_until_ms_.compare_exchange_weak(prev, target)) {}
                std::this_thread::sleep_for(std::chrono::milliseconds(backoff));
                continue;
            }
            if (code >= 500) {
                std::this_thread::sleep_for(std::chrono::milliseconds(400 * (i + 1)));
                continue;
            }
            return false;
        }
        return false;
    }

    static std::string url_encode(const std::string& s) {
        CURL* curl = tls_handle();
        if (!curl) return s;
        char* esc = curl_easy_escape(curl, s.c_str(), static_cast<int>(s.size()));
        if (!esc) return s;
        std::string out(esc);
        curl_free(esc);
        return out;
    }
};

// ======================== Data Models ========================
struct LbWallet {
    int32_t     rank = 0;
    std::string user_name;
    std::string wallet;
    double      pnl_usdc = 0.0;
    double      vol_usdc = 0.0;
    double      pv_pct = 0.0;
};

struct RawPos {
    std::string status;
    std::string cid;
    std::string token_id;
    std::string event_id;
    std::string event_slug;
    std::string outcome;
    double avg_price = 0.0;
    double total_size = 0.0;
    double entry_cost = 0.0;
    double total_cost = 0.0;
    double realized_pnl = 0.0;
    double unrealized_pnl = 0.0;
    double current_value = 0.0;
    bool   has_unrealized = false;
    int64_t first_ts = 0;
    int64_t last_ts = 0;
};

struct RawAct {
    std::string type;
    std::string side;
    std::string token_id;
    std::string cid;
    double usdc_size = 0.0;
    int64_t ts = 0;
};

struct SkippedItem {
    int32_t     rank = 0;
    std::string gate;
    std::string user_name;
    std::string wallet;
    std::string reason;
};

struct CandidateItem {
    LbWallet        lb;
    wf::EvalMetrics m;
    bool            sells_complete = true;
};

void emit_progress(double pct, const std::string& msg) {
    static std::mutex out_mu;
    std::lock_guard<std::mutex> lk(out_mu);
    std::printf("{\"type\":\"progress\",\"pct\":%.3f,\"msg\":\"%s\"}\n", pct, json_escape(msg).c_str());
    std::fflush(stdout);
}

// Parse positions batch from a Data API v2 JSON response
void parse_positions_json(
    const std::string& body,
    const std::string& status_hint,
    int64_t stop_ts,
    std::vector<RawPos>& out,
    bool& out_has_more,
    std::string& out_next_cursor,
    bool& out_stopped) {
    out_has_more = false;
    out_next_cursor.clear();
    out_stopped = false;
    thread_local simdjson::dom::parser parser;
    simdjson::dom::element doc;
    if (parser.parse(body).get(doc) != simdjson::SUCCESS) return;

    simdjson::dom::array arr;
    if (doc.is_array()) {
        if (doc.get_array().get(arr) != simdjson::SUCCESS) return;
    } else if (doc.is_object()) {
        simdjson::dom::object root;
        if (doc.get_object().get(root) != simdjson::SUCCESS) return;
        if (root["data"].get_array().get(arr) != simdjson::SUCCESS &&
            root["results"].get_array().get(arr) != simdjson::SUCCESS) return;
        simdjson::dom::object pag;
        if (root["pagination"].get_object().get(pag) == simdjson::SUCCESS) {
            std::string_view nc;
            if (pag["next_cursor"].get_string().get(nc) == simdjson::SUCCESS) out_next_cursor = std::string(nc);
            bool hm = false;
            if (pag["has_more"].get_bool().get(hm) == simdjson::SUCCESS) out_has_more = hm;
            else out_has_more = !out_next_cursor.empty();
        }
    } else {
        return;
    }

    for (simdjson::dom::element el : arr) {
        simdjson::dom::object o;
        if (el.get_object().get(o) != simdjson::SUCCESS) continue;
        RawPos p;
        p.status = to_upper_ascii(get_str_any(o, {"status"}));
        if (p.status.empty()) p.status = status_hint;
        p.cid        = get_str_any(o, {"condition_id", "conditionId"});
        p.token_id   = get_str_any(o, {"token_id", "asset", "asset_id"});
        p.event_id   = get_str_any(o, {"event_id", "eventId"});
        p.event_slug = get_str_any(o, {"event_slug", "eventSlug", "slug"});
        p.outcome    = to_lower_ascii(get_str_any(o, {"outcome", "side"}));
        p.avg_price  = get_dbl_any(o, {"avg_price", "avgPrice"}, 0.0);
        p.total_size = get_dbl_any(o, {"total_size", "size", "current_size"}, 0.0);
        p.entry_cost = get_dbl_any(o, {"entry_cost_usdc", "initial_value"}, 0.0);
        p.total_cost = get_dbl_any(o, {"total_cost_usdc"}, 0.0);
        p.realized_pnl  = get_dbl_any(o, {"realized_pnl"}, 0.0);
        p.current_value = get_dbl_any(o, {"current_value"}, 0.0);
        simdjson::dom::element uel;
        if (o["unrealized_pnl"].get(uel) == simdjson::SUCCESS && !uel.is_null()) {
            p.unrealized_pnl = parse_double_any(uel, 0.0);
            p.has_unrealized = true;
        }
        p.first_ts = get_ts_any(o, {"first_entry_at", "created_at"});
        p.last_ts  = get_ts_any(o, {"last_event_at", "updated_at", "timestamp"});

        if (stop_ts > 0 && p.last_ts > 0 && p.last_ts < stop_ts) {
            out_stopped = true;
            continue;
        }
        out.push_back(std::move(p));
    }
}

void parse_activity_json(
    const std::string& body,
    int64_t stop_ts,
    std::vector<RawAct>& out,
    bool& out_has_more,
    std::string& out_next_cursor,
    bool& out_stopped) {
    out_has_more = false;
    out_next_cursor.clear();
    out_stopped = false;
    thread_local simdjson::dom::parser parser;
    simdjson::dom::element doc;
    if (parser.parse(body).get(doc) != simdjson::SUCCESS) return;

    simdjson::dom::array arr;
    if (doc.is_array()) {
        if (doc.get_array().get(arr) != simdjson::SUCCESS) return;
    } else if (doc.is_object()) {
        simdjson::dom::object root;
        if (doc.get_object().get(root) != simdjson::SUCCESS) return;
        if (root["data"].get_array().get(arr) != simdjson::SUCCESS &&
            root["results"].get_array().get(arr) != simdjson::SUCCESS) return;
        simdjson::dom::object pag;
        if (root["pagination"].get_object().get(pag) == simdjson::SUCCESS) {
            std::string_view nc;
            if (pag["next_cursor"].get_string().get(nc) == simdjson::SUCCESS) out_next_cursor = std::string(nc);
            bool hm = false;
            if (pag["has_more"].get_bool().get(hm) == simdjson::SUCCESS) out_has_more = hm;
            else out_has_more = !out_next_cursor.empty();
        }
    } else {
        return;
    }

    for (simdjson::dom::element el : arr) {
        simdjson::dom::object o;
        if (el.get_object().get(o) != simdjson::SUCCESS) continue;
        RawAct a;
        a.type     = to_upper_ascii(get_str_any(o, {"type", "activity_type"}));
        if (a.type.empty()) a.type = "TRADE";
        a.side     = to_upper_ascii(get_str_any(o, {"side"}));
        a.token_id = get_str_any(o, {"token_id", "asset", "asset_id"});
        a.cid      = get_str_any(o, {"condition_id", "conditionId"});
        a.usdc_size = get_dbl_any(o, {"usdc_size", "amount_usdc", "amount"}, 0.0);
        if (a.usdc_size <= 0.0) {
            a.usdc_size = get_dbl_any(o, {"price"}, 0.0) * get_dbl_any(o, {"size"}, 0.0);
        }
        a.ts = get_ts_any(o, {"timestamp", "created_at"});
        if (stop_ts > 0 && a.ts > 0 && a.ts < stop_ts) {
            out_stopped = true;
            continue;
        }
        out.push_back(std::move(a));
    }
}

int32_t count_unique_markets_30d(const std::vector<RawPos>& rows, int64_t now_ts) {
    const int64_t cut = now_ts - 30LL * 86400LL;
    std::unordered_set<uint64_t> seen;
    for (const auto& p : rows) {
        if (p.status == "OPEN") continue;
        if (p.last_ts >= cut) {
            if (!p.cid.empty()) seen.insert(wf::fnv1a_64("c:" + p.cid));
            else if (!p.token_id.empty()) seen.insert(wf::fnv1a_64("t:" + p.token_id));
        }
    }
    return static_cast<int32_t>(seen.size());
}

// Convert RawPos + RawAct -> compact FTLC PositionRec64 vector (replaces pandas LedgerBuilder)
std::vector<wf::PositionRec64> build_ledger_64(
    const std::vector<RawPos>& raw_pos,
    const std::vector<RawAct>& raw_act,
    bool sells_complete,
    int window_days,
    int64_t now_ts) {
    if (raw_pos.empty()) return {};

    // 1. Dedup by token_id (fallback condition_id|outcome) keeping highest status priority
    std::unordered_map<std::string, size_t> dedup;
    dedup.reserve(raw_pos.size() * 2 + 1);
    for (size_t i = 0; i < raw_pos.size(); ++i) {
        const auto& p = raw_pos[i];
        std::string key = !p.token_id.empty() ? ("tk:" + p.token_id) : ("co:" + p.cid + "|" + p.outcome);
        auto it = dedup.find(key);
        if (it == dedup.end() || status_priority(p.status) > status_priority(raw_pos[it->second].status)) {
            dedup[key] = i;
        }
    }

    // 2. Index activity by token_id and condition_id
    struct TokAct { double buy_usdc = 0.0; uint16_t buy_cnt = 0; uint32_t sell_cnt = 0; int64_t first_buy = 0; int64_t last_exit = 0; };
    std::unordered_map<std::string, TokAct> tok_act;
    std::unordered_map<std::string, int32_t> cid_sm;
    tok_act.reserve(raw_act.size() / 2 + 16);
    for (const auto& a : raw_act) {
        if (a.type == "TRADE" && !a.token_id.empty()) {
            auto& ta = tok_act[a.token_id];
            if (a.side == "BUY") {
                ta.buy_usdc += a.usdc_size;
                if (ta.buy_cnt < 65535) ++ta.buy_cnt;
                if (a.ts > 0 && (ta.first_buy == 0 || a.ts < ta.first_buy)) ta.first_buy = a.ts;
            } else if (a.side == "SELL") {
                ++ta.sell_cnt;
                if (a.ts > ta.last_exit) ta.last_exit = a.ts;
            }
        } else if ((a.type == "SPLIT" || a.type == "MERGE") && !a.cid.empty()) {
            ++cid_sm[a.cid];
        }
    }

    // 3. First pass: compute true_cost, filter window, detect 2-sided hedges per condition_id
    struct TempRow {
        const RawPos* p;
        double true_cost;
        double total_pnl;
        int64_t first_ts;
        int64_t last_ts;
        int64_t exit_ts;
        uint16_t buy_cnt;
        uint32_t sell_cnt;
        int32_t sm_cnt;
    };
    std::vector<TempRow> rows;
    rows.reserve(dedup.size());
    std::unordered_map<std::string, uint8_t> cid_outcome_mask;

    const int64_t cut_ts = (window_days > 0) ? (now_ts - static_cast<int64_t>(window_days) * 86400LL) : 0;

    for (const auto& kv : dedup) {
        const RawPos& p = raw_pos[kv.second];
        const bool is_open = (p.status == "OPEN");
        double upnl = p.has_unrealized ? p.unrealized_pnl : (is_open ? (p.current_value - p.entry_cost) : 0.0);
        double total_pnl = p.realized_pnl + upnl;

        TokAct ta{};
        auto it_ta = tok_act.find(p.token_id);
        if (it_ta != tok_act.end()) ta = it_ta->second;
        int32_t sm_cnt = 0;
        auto it_sm = cid_sm.find(p.cid);
        if (it_sm != cid_sm.end()) sm_cnt = it_sm->second;

        double pos_c = std::max(p.entry_cost, p.total_cost);
        double ts_c = (ta.buy_usdc <= 0.05 && pos_c <= 0.05 && p.total_size > 0.0 && p.avg_price > 0.001 && p.avg_price <= 1.0)
                          ? (p.total_size * p.avg_price)
                          : 0.0;
        double imp_c = (p.avg_price > 0.001 && p.avg_price < 0.999 && p.realized_pnl > 0.0)
                           ? (p.realized_pnl * p.avg_price / (1.0 - p.avg_price))
                           : (p.realized_pnl < 0.0 ? std::abs(p.realized_pnl) : 0.0);
        double true_cost = std::max(ta.buy_usdc, pos_c) > 0.05 ? std::max(ta.buy_usdc, pos_c)
                           : (ts_c > 0.05 ? ts_c : imp_c);

        if (!is_open && std::abs(total_pnl) <= 1e-6 && true_cost <= 0.01) continue;

        int64_t first_ts = ta.first_buy > 0 ? ta.first_buy : (p.first_ts > 0 ? p.first_ts : p.last_ts);
        int64_t last_ts  = p.last_ts > 0 ? p.last_ts : (ta.last_exit > 0 ? ta.last_exit : first_ts);
        int64_t exit_ts  = ta.last_exit > 0 ? ta.last_exit : p.last_ts;

        if (cut_ts > 0 && !is_open && last_ts < cut_ts && first_ts < cut_ts) continue;

        if (!p.cid.empty() && true_cost >= HEDGE_MIN_USDC) {
            uint8_t bit = (p.outcome == "yes") ? 1u : ((p.outcome == "no") ? 2u : 4u);
            cid_outcome_mask[p.cid] |= bit;
        }
        rows.push_back({&p, true_cost, total_pnl, first_ts, last_ts, exit_ts, ta.buy_cnt, ta.sell_cnt, sm_cnt});
    }

    // 4. Materialize compact 64-byte PositionRec64 records
    std::vector<wf::PositionRec64> out;
    out.reserve(rows.size());
    for (const auto& tr : rows) {
        const RawPos& p = *tr.p;
        wf::PositionRec64 r{};
        if (!p.event_id.empty()) {
            r.event_hash = wf::fnv1a_64("ev:" + p.event_id);
        } else if (!p.event_slug.empty()) {
            r.event_hash = wf::fnv1a_64("slug:" + normalize_event_slug(p.event_slug));
        } else {
            r.event_hash = wf::fnv1a_64("cid:" + p.cid);
        }
        r.cond_hash  = p.cid.empty() ? 0 : wf::fnv1a_64(p.cid);
        r.true_cost  = tr.true_cost;
        r.total_pnl  = tr.total_pnl;
        r.avg_price  = p.avg_price;
        r.first_ts   = tr.first_ts;
        r.last_ts    = tr.exit_ts > 0 ? tr.exit_ts : tr.last_ts;
        r.sell_cnt   = tr.sell_cnt;
        r.buy_cnt    = tr.buy_cnt;
        r.outcome_code = (p.outcome == "yes") ? 1u : ((p.outcome == "no") ? 2u : 0u);

        uint8_t fl = 0;
        const bool is_open = (p.status == "OPEN");
        if (is_open) fl |= wf::POS_FLAG_OPEN;
        const bool has_match = (tr.buy_cnt > 0 || tr.sell_cnt > 0);
        if (!is_open && tr.sell_cnt == 0 && (sells_complete || has_match)) fl |= wf::POS_FLAG_HOLD_EXPIRY;
        if (tr.sm_cnt > 0) fl |= wf::POS_FLAG_SPLIT_MERGE;
        auto it_hm = cid_outcome_mask.find(p.cid);
        const bool two_sided = (it_hm != cid_outcome_mask.end() && __builtin_popcount(it_hm->second) >= 2);
        if (two_sided || tr.sm_cnt > 0) fl |= wf::POS_FLAG_HEDGED;
        r.flags = fl;
        out.push_back(r);
    }
    return out;
}

// Helper to run parallel worker pool over indices [0..n)
template <typename Fn>
void parallel_for(size_t n, int workers, Fn&& fn) {
    if (n == 0) return;
    int nw = std::max(1, std::min<int>(workers, static_cast<int>(n)));
    std::atomic<size_t> next_idx{0};
    std::vector<std::thread> ths;
    ths.reserve(static_cast<size_t>(nw));
    for (int t = 0; t < nw; ++t) {
        ths.emplace_back([&]() {
            while (true) {
                size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= n) break;
                fn(idx);
            }
        });
    }
    for (auto& th : ths) th.join();
}

std::string build_flags_str(const wf::EvalMetrics& m, const wf::PresetConfig& cfg, double evt_max_z, bool sells_complete) {
    std::vector<std::string> parts;
    char buf[128];
    if (m.fail_mask & wf::FAIL_EVENTS) { std::snprintf(buf, sizeof(buf), "Events %d<%d", m.n_events, cfg.min_events); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_ACT_MATCH) { std::snprintf(buf, sizeof(buf), "ActMatch %d<%d", m.n_matched, cfg.min_act_matched); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_HOLD_NA) parts.emplace_back("Hold N/A (<5 mẫu)");
    if (m.fail_mask & wf::FAIL_HOLD_LOW) { std::snprintf(buf, sizeof(buf), "Hold %.1fh≤%.1fh", m.med_hold_hours, cfg.min_hold_hours); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_LIVE_CAP) { std::snprintf(buf, sizeof(buf), "Live %.0f%%>%.0f%%", m.live_cap_pct, cfg.max_live_cap_pct); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_ZERO_SELL) { std::snprintf(buf, sizeof(buf), "ZeroSell %.0f%%≤%.0f%%", m.zero_sell_pct, cfg.min_zero_sell_pct); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_REDEEM) { std::snprintf(buf, sizeof(buf), "REDEEM %.0f%%≤%.0f%%", m.redeem_pnl_pct, cfg.min_hold_redeem); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_ROI) { std::snprintf(buf, sizeof(buf), "ROI %+.1f%%<%.1f%%", m.roi_pct, cfg.min_true_roi); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_EDGE) { std::snprintf(buf, sizeof(buf), "Edge %+.1f%%<+%.1f%%", m.cap_edge_pct, cfg.min_cap_edge); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_EVZ) { std::snprintf(buf, sizeof(buf), "EvZ %.2f≤%.1f", m.z_score, cfg.min_event_z); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_CORE_BAND) { std::snprintf(buf, sizeof(buf), "Core20-80 %.0f%%≤%.0f%%", m.core_pct, cfg.min_core_band); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_HIGH_FAV) { std::snprintf(buf, sizeof(buf), "≥85¢ %.0f%%>%.0f%%", m.high_fav_pct, cfg.max_high_fav); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_HEDGE) { std::snprintf(buf, sizeof(buf), "Hedge %.0f%%≥%.0f%%", m.hedged_pct, cfg.max_hedged_pct); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_EXTOP5) { std::snprintf(buf, sizeof(buf), "exTop5 %.0f≤0", m.ex_top5); parts.emplace_back(buf); }
    if (m.fail_mask & wf::FAIL_OPEN_BAGHOLD) { std::snprintf(buf, sizeof(buf), "Gồng lỗ OPEN %.0f", m.open_pnl); parts.emplace_back(buf); }

    if (!sells_complete) parts.emplace_back("⚠️ Thiếu SELL cũ (>4.000 lệnh)");
    if (m.warn_mask & wf::WARN_Z_BELOW_EMAX) { std::snprintf(buf, sizeof(buf), "⚠️ Z dưới E[max Z]=%.2f", evt_max_z); parts.emplace_back(buf); }
    if (m.warn_mask & wf::WARN_RECENT_NEG) { std::snprintf(buf, sizeof(buf), "⚠️ Âm 30d ($%.0f)", m.pnl_30d); parts.emplace_back(buf); }
    if (m.warn_mask & wf::WARN_EXTOP5_LOW) { std::snprintf(buf, sizeof(buf), "⚠️ exTop5 thấp (%.1f%% lãi)", m.ex_top5_pct); parts.emplace_back(buf); }
    if (m.warn_mask & wf::WARN_HEDGE_NEAR) { std::snprintf(buf, sizeof(buf), "⚠️ Hedge sát trần (%.1f%%)", m.hedged_pct); parts.emplace_back(buf); }
    if (m.warn_mask & wf::WARN_OPEN_NEAR) { std::snprintf(buf, sizeof(buf), "⚠️ Lỗ OPEN sát trần ($%.0f)", m.open_pnl); parts.emplace_back(buf); }

    if (parts.empty()) return "Pass 4/4 sạch";
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += " • ";
        out += parts[i];
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    std::string category = "WEATHER";
    std::string range = "CROSS_MA";
    std::string order_by = "PNL";
    int top_n = 1000;
    int window_days = 180;
    int workers = 16;
    bool merge_vol = true;
    std::string cache_path = "data/wallet_finder_v10.sqlite";
    bool clear_cache = false;
    bool cache_stats = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--category") == 0 && i + 1 < argc) category = to_upper_ascii(argv[++i]);
        else if (std::strcmp(argv[i], "--range") == 0 && i + 1 < argc) range = to_upper_ascii(argv[++i]);
        else if (std::strcmp(argv[i], "--order") == 0 && i + 1 < argc) order_by = to_upper_ascii(argv[++i]);
        else if (std::strcmp(argv[i], "--top") == 0 && i + 1 < argc) top_n = std::clamp(std::atoi(argv[++i]), 20, 1000);
        else if (std::strcmp(argv[i], "--window") == 0 && i + 1 < argc) window_days = std::max(0, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--workers") == 0 && i + 1 < argc) workers = std::clamp(std::atoi(argv[++i]), 4, 32);
        else if (std::strcmp(argv[i], "--merge-vol") == 0 && i + 1 < argc) merge_vol = (std::atoi(argv[++i]) != 0);
        else if (std::strcmp(argv[i], "--cache-db") == 0 && i + 1 < argc) cache_path = argv[++i];
        else if (std::strcmp(argv[i], "--clear-cache") == 0) clear_cache = true;
        else if (std::strcmp(argv[i], "--cache-stats") == 0) cache_stats = true;
    }

    const int64_t now_ts = static_cast<int64_t>(std::time(nullptr));
    SqliteCache cache(cache_path);
    if (clear_cache) {
        cache.clear();
        std::printf("{\"ok\":true,\"cached\":0}\n");
        return 0;
    }
    if (cache_stats) {
        std::printf("{\"ok\":true,\"cached\":%lld}\n", static_cast<long long>(cache.count_valid(now_ts)));
        return 0;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);
    const auto t0 = std::chrono::steady_clock::now();
    const int64_t stop_ts = (window_days > 0) ? (now_ts - static_cast<int64_t>(window_days) * 86400LL) : 0;
    const std::string win_tag = "w" + std::to_string(window_days);
    wf::PresetConfig cfg{};
    HttpClient http;

    // ==================== STAGE 1: LEADERBOARD ====================
    emit_progress(0.04, "⏳ Chặng 1: Kéo Top " + std::to_string(top_n) + " Leaderboard (" + category + " • " + range + ")...");
    std::vector<std::string> periods = (range == "CROSS_MA") ? std::vector<std::string>{"MONTH", "ALL"} : std::vector<std::string>{range};
    std::vector<std::string> orders = merge_vol ? std::vector<std::string>{"PNL", "VOL"} : std::vector<std::string>{order_by};
    struct Slice { std::string period, order; };
    std::vector<Slice> slices;
    for (const auto& p : periods) for (const auto& o : orders) slices.push_back({p, o});
    const int per_n = std::min(1000, static_cast<int>(std::ceil(top_n * (slices.size() == 1 ? 1.5 : 0.85))));
    const int lb_pages = (per_n + 499) / 500;

    std::mutex lb_mu;
    std::unordered_map<std::string, LbWallet> wmap;
    parallel_for(slices.size(), static_cast<int>(slices.size()), [&](size_t idx) {
        const auto& sl = slices[idx];
        std::string cursor;
        int pulled = 0;
        thread_local simdjson::dom::parser parser;
        for (int pg = 0; pg < lb_pages && pulled < per_n; ++pg) {
            std::string url = std::string(BASE_V2) + "/leaderboard?category=" + sl.period;
            url = std::string(BASE_V2) + "/leaderboard?category=" + category +
                  "&time_period=" + sl.period + "&order_by=" + sl.order +
                  "&limit=" + std::to_string(std::min(500, std::max(50, per_n)));
            if (!cursor.empty()) url += "&cursor=" + HttpClient::url_encode(cursor);
            std::string body;
            if (!http.get_json(url, body)) break;
            simdjson::dom::element doc;
            if (parser.parse(body).get(doc) != simdjson::SUCCESS) break;
            simdjson::dom::object root;
            simdjson::dom::array arr;
            if (doc.get_object().get(root) != simdjson::SUCCESS) break;
            if (root["data"].get_array().get(arr) != simdjson::SUCCESS) break;

            double last_pnl = 1e18;
            int local_rank = pulled;
            std::vector<LbWallet> batch_w;
            for (simdjson::dom::element el : arr) {
                simdjson::dom::object o;
                if (el.get_object().get(o) != simdjson::SUCCESS) continue;
                ++local_rank;
                std::string w = to_lower_ascii(get_str_any(o, {"user_id", "proxy_wallet", "proxyWallet", "user_address", "user", "wallet", "address"}));
                if (!is_evm_addr(w)) continue;
                double pnl = get_dbl_any(o, {"pnl", "total_pnl"}, 0.0);
                double vol = get_dbl_any(o, {"volume", "vol", "total_volume"}, 0.0);
                int32_t rk = static_cast<int32_t>(get_dbl_any(o, {"rank"}, static_cast<double>(local_rank)));
                std::string nm = get_str_any(o, {"user_name", "userName", "name", "pseudonym"});
                if (nm.empty()) nm = w.substr(0, 6) + "..." + w.substr(w.size() - 4);
                last_pnl = pnl;
                LbWallet lw{rk, nm, w, pnl, vol, vol > 0.0 ? (pnl / vol * 100.0) : 0.0};
                batch_w.push_back(std::move(lw));
                if (++pulled >= per_n) break;
            }
            {
                std::lock_guard<std::mutex> lk(lb_mu);
                for (auto& lw : batch_w) {
                    auto it = wmap.find(lw.wallet);
                    if (it == wmap.end() || lw.pnl_usdc > it->second.pnl_usdc) {
                        int32_t min_rk = (it == wmap.end()) ? lw.rank : std::min(lw.rank, it->second.rank);
                        lw.rank = min_rk;
                        wmap[lw.wallet] = std::move(lw);
                    } else {
                        it->second.rank = std::min(it->second.rank, lw.rank);
                    }
                }
            }
            if (sl.order == "PNL" && last_pnl < cfg.min_net_pnl) break;
            simdjson::dom::object pag;
            std::string_view nc;
            bool hm = false;
            if (root["pagination"].get_object().get(pag) == simdjson::SUCCESS &&
                pag["next_cursor"].get_string().get(nc) == simdjson::SUCCESS && !nc.empty()) {
                if (pag["has_more"].get_bool().get(hm) == simdjson::SUCCESS && !hm) break;
                cursor = std::string(nc);
            } else {
                break;
            }
        }
    });

    std::vector<LbWallet> all_lb;
    all_lb.reserve(wmap.size());
    for (auto& kv : wmap) all_lb.push_back(std::move(kv.second));
    std::sort(all_lb.begin(), all_lb.end(), [](const LbWallet& a, const LbWallet& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        return a.pnl_usdc > b.pnl_usdc;
    });

    const int32_t total_lb = static_cast<int32_t>(all_lb.size());
    const double evt_max_z = wf::calc_evt_max_z(total_lb);
    const double fwer_z    = wf::calc_fwer_z(total_lb);

    std::vector<SkippedItem> skipped;
    std::vector<LbWallet> s1_pass;
    for (const auto& lw : all_lb) {
        if (lw.pnl_usdc < cfg.min_net_pnl) {
            char b[96]; std::snprintf(b, sizeof(b), "PnL $%.0f < $%.0f", lw.pnl_usdc, cfg.min_net_pnl);
            skipped.push_back({lw.rank, "Chặng 1: Bề mặt", lw.user_name, lw.wallet, b});
        } else if (lw.pv_pct < cfg.min_pv_pct) {
            char b[96]; std::snprintf(b, sizeof(b), "P/V %.1f%% < %.1f%%", lw.pv_pct, cfg.min_pv_pct);
            skipped.push_back({lw.rank, "Chặng 1: Bề mặt", lw.user_name, lw.wallet, b});
        } else {
            s1_pass.push_back(lw);
        }
    }
    if (static_cast<int>(s1_pass.size()) > top_n) s1_pass.resize(static_cast<size_t>(top_n));
    const int32_t drop_s1 = static_cast<int32_t>(skipped.size());

    // ==================== STAGE 2 (TIER 1): BUY FRESHNESS & QUICK NO-SELL ====================
    std::mutex res_mu;
    std::vector<LbWallet> t1_pass;
    std::atomic<size_t> t1_done{0};
    auto eval_t1_acts = [&](const std::vector<RawAct>& acts, int64_t last_buy_ts, std::string& gate, std::string& rsn) -> bool {
        if (last_buy_ts <= 0) { gate = "Tầng 1: Ngừng mua"; rsn = "Không có lệnh BUY gần đây"; return false; }
        const double idle = std::max(0.0, static_cast<double>(now_ts - last_buy_ts) / 86400.0);
        if (idle > cfg.max_inactive_days) {
            char b[96]; std::snprintf(b, sizeof(b), "Ngừng mua %.1fd > %.0fd", idle, cfg.max_inactive_days);
            gate = "Tầng 1: Độ tươi"; rsn = b; return false;
        }
        std::unordered_map<std::string, int> cid_sells;
        for (const auto& a : acts) {
            if (a.type != "TRADE" || a.cid.empty()) continue;
            auto& sc = cid_sells[a.cid];
            if (a.side == "SELL") ++sc;
        }
        if (cid_sells.size() >= 10) {
            int zs = 0;
            for (const auto& kv : cid_sells) if (kv.second == 0) ++zs;
            const double q_zs = static_cast<double>(zs) / static_cast<double>(cid_sells.size()) * 100.0;
            if (q_zs < cfg.quick_no_sell_pct) {
                char b[96]; std::snprintf(b, sizeof(b), "Quick No-Sell %.0f%% < %.0f%%", q_zs, cfg.quick_no_sell_pct);
                gate = "Tầng 1: Bán sớm"; rsn = b; return false;
            }
        }
        return true;
    };

    parallel_for(s1_pass.size(), workers, [&](size_t idx) {
        const auto& lw = s1_pass[idx];
        const std::string ckey = "v10_t1:" + lw.wallet;
        std::string body;
        if (!cache.get(ckey, now_ts, body)) {
            std::string url = std::string(BASE_V2) + "/activity?user=" + lw.wallet + "&limit=100";
            if (http.get_json(url, body) && !body.empty()) cache.put(ckey, now_ts, body);
        }
        std::vector<RawAct> acts;
        bool hm = false, stp = false;
        std::string nc;
        if (!body.empty()) parse_activity_json(body, 0, acts, hm, nc, stp);
        int64_t last_buy = 0;
        for (const auto& a : acts) {
            if (a.type == "TRADE" && a.side == "BUY" && a.ts > last_buy) last_buy = a.ts;
        }
        if (acts.size() >= 100 && (last_buy == 0 || static_cast<double>(now_ts - last_buy) / 86400.0 > cfg.max_inactive_days)) {
            std::string b2;
            std::string url2 = std::string(BASE_V2) + "/activity?user=" + lw.wallet + "&type=TRADE&side=BUY&limit=20";
            if (http.get_json(url2, b2)) {
                std::vector<RawAct> extra;
                parse_activity_json(b2, 0, extra, hm, nc, stp);
                for (const auto& a : extra) if (a.type == "TRADE" && a.side == "BUY" && a.ts > last_buy) last_buy = a.ts;
            }
        }
        std::string gate, rsn;
        bool ok = eval_t1_acts(acts, last_buy, gate, rsn);
        size_t done = t1_done.fetch_add(1, std::memory_order_relaxed) + 1;
        {
            std::lock_guard<std::mutex> lk(res_mu);
            if (ok) t1_pass.push_back(lw);
            else skipped.push_back({lw.rank, gate, lw.user_name, lw.wallet, rsn});
        }
        if (done % 25 == 0 || done == s1_pass.size()) {
            emit_progress(0.10 + 0.28 * static_cast<double>(done) / std::max<size_t>(1, s1_pass.size()),
                          "⚡ Chặng 2: BUY/No-Sell " + std::to_string(done) + "/" + std::to_string(s1_pass.size()) +
                          " • 429s: " + std::to_string(http.rate_429()));
        }
    });
    const int32_t drop_t1 = static_cast<int32_t>(s1_pass.size() - t1_pass.size());

    // ==================== STAGE 3 (TIER 2): SETTLED SNAPSHOT & 30D BOT CAP ====================
    static constexpr const char* SETTLED_ST[4] = {"CLOSED", "REDEEMABLE", "REDEEMABLE_LOST", "MERGEABLE"};
    struct T2Snap {
        std::vector<RawPos> rows;
        std::string next_cur[4];
        bool has_more[4] = {false, false, false, false};
    };
    std::vector<LbWallet> t2_pass;
    std::unordered_map<std::string, T2Snap> t2_snaps;
    std::atomic<size_t> t2_done{0};

    parallel_for(t1_pass.size(), workers, [&](size_t idx) {
        const auto& lw = t1_pass[idx];
        T2Snap snap;
        bool any_more = false;
        for (int s = 0; s < 4; ++s) {
            const std::string ckey = "v10_t2:" + win_tag + ":" + SETTLED_ST[s] + ":" + lw.wallet;
            std::string body;
            if (!cache.get(ckey, now_ts, body)) {
                std::string url = std::string(BASE_V2) + "/positions?user=" + lw.wallet + "&status=" + SETTLED_ST[s] + "&limit=500";
                if (s == 0) url += "&sort_by=TIMESTAMP&sort_direction=DESC";
                if (http.get_json(url, body) && !body.empty()) cache.put(ckey, now_ts, body);
            }
            bool hm = false, stp = false;
            std::string nc;
            if (!body.empty()) {
                parse_positions_json(body, SETTLED_ST[s], (s == 0 ? stop_ts : 0), snap.rows, hm, nc, stp);
                snap.has_more[s] = (hm && !stp && !nc.empty());
                snap.next_cur[s] = nc;
                if (snap.has_more[s]) any_more = true;
            }
        }

        // Dedup count + 30d market cap
        std::unordered_map<std::string, size_t> dm;
        for (size_t i = 0; i < snap.rows.size(); ++i) {
            const auto& p = snap.rows[i];
            std::string k = !p.token_id.empty() ? ("t:" + p.token_id) : ("c:" + p.cid + "|" + p.outcome);
            auto it = dm.find(k);
            if (it == dm.end() || status_priority(p.status) > status_priority(snap.rows[it->second].status)) dm[k] = i;
        }
        std::vector<RawPos> uniq;
        uniq.reserve(dm.size());
        double net_pnl = 0.0;
        for (const auto& kv : dm) {
            const auto& p = snap.rows[kv.second];
            net_pnl += p.realized_pnl + (p.has_unrealized ? p.unrealized_pnl : 0.0);
            uniq.push_back(p);
        }
        const int32_t m30d = count_unique_markets_30d(uniq, now_ts);
        bool ok = true;
        std::string gate, rsn;
        if (m30d > cfg.max_markets_30d) {
            ok = false; gate = "Tầng 2: Bot 30d";
            rsn = "Đánh " + std::to_string(m30d) + " kèo/30d > " + std::to_string(cfg.max_markets_30d);
        } else if (!any_more && static_cast<int32_t>(uniq.size()) < cfg.min_markets) {
            ok = false; gate = "Tầng 2: Cỡ mẫu";
            rsn = "Chỉ có " + std::to_string(uniq.size()) + " < " + std::to_string(cfg.min_markets) + " kèo đóng";
        } else if (!any_more && net_pnl <= 0.0) {
            ok = false; gate = "Tầng 2: Âm ROI"; rsn = "Net PnL sổ cái ≤ 0";
        }

        size_t done = t2_done.fetch_add(1, std::memory_order_relaxed) + 1;
        {
            std::lock_guard<std::mutex> lk(res_mu);
            if (ok) {
                t2_pass.push_back(lw);
                t2_snaps[lw.wallet] = std::move(snap);
            } else {
                skipped.push_back({lw.rank, gate, lw.user_name, lw.wallet, rsn});
            }
        }
        if (done % 15 == 0 || done == t1_pass.size()) {
            emit_progress(0.40 + 0.24 * static_cast<double>(done) / std::max<size_t>(1, t1_pass.size()),
                          "⚡ Chặng 3: Soi sổ kèo " + std::to_string(done) + "/" + std::to_string(t1_pass.size()) +
                          " • 429s: " + std::to_string(http.rate_429()));
        }
    });
    const int32_t drop_t2 = static_cast<int32_t>(t1_pass.size() - t2_pass.size());

    // ==================== STAGE 4 (TIER 3): DEEP AUDIT & FTLC 4-GATE SCORING ====================
    std::vector<CandidateItem> candidates;
    std::atomic<size_t> t3_done{0};
    const bool is_weather = (category == "WEATHER");
    const int max_extra = std::max(1, (cfg.max_markets_window + 499) / 500 - 1);

    parallel_for(t2_pass.size(), workers, [&](size_t idx) {
        const auto& lw = t2_pass[idx];
        const auto& snap = t2_snaps[lw.wallet];
        std::vector<RawPos> full_pos = snap.rows;
        std::string rej_code;

        for (int s = 0; s < 4 && rej_code.empty(); ++s) {
            if (!snap.has_more[s]) continue;
            std::string cur = snap.next_cur[s];
            for (int pg = 0; pg < max_extra && !cur.empty(); ++pg) {
                std::string url = std::string(BASE_V2) + "/positions?user=" + lw.wallet + "&status=" + SETTLED_ST[s] + "&cursor=" + HttpClient::url_encode(cur);
                if (s == 0) url += "&sort_by=TIMESTAMP&sort_direction=DESC";
                std::string body;
                if (!http.get_json(url, body)) break;
                bool hm = false, stp = false;
                std::string nc;
                parse_positions_json(body, SETTLED_ST[s], (s == 0 ? stop_ts : 0), full_pos, hm, nc, stp);
                if (count_unique_markets_30d(full_pos, now_ts) > cfg.max_markets_30d) { rej_code = "BOT_30D"; break; }
                if (static_cast<int32_t>(full_pos.size()) > cfg.max_markets_window) { rej_code = "WINDOW_CAP"; break; }
                if (!hm || stp || nc.empty()) break;
                cur = nc;
            }
        }

        if (!rej_code.empty()) {
            std::lock_guard<std::mutex> lk(res_mu);
            skipped.push_back({lw.rank, rej_code == "BOT_30D" ? "Chặng 3: Bot 30d" : "Chặng 3: Trần dữ liệu",
                               lw.user_name, lw.wallet, rej_code == "BOT_30D" ? "Vượt > 600 kèo/30d" : "Vượt > 5.000 kèo đóng"});
            t3_done.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        // Pull OPEN positions
        {
            std::string cur;
            for (int pg = 0; pg < 3; ++pg) {
                std::string url = std::string(BASE_V2) + "/positions?user=" + lw.wallet + "&status=OPEN&limit=500";
                if (!cur.empty()) url = std::string(BASE_V2) + "/positions?user=" + lw.wallet + "&status=OPEN&cursor=" + HttpClient::url_encode(cur);
                std::string body;
                if (!http.get_json(url, body)) break;
                bool hm = false, stp = false;
                std::string nc;
                parse_positions_json(body, "OPEN", 0, full_pos, hm, nc, stp);
                if (!hm || nc.empty()) break;
                cur = nc;
            }
        }

        // Pull SELL, BUY, SPLIT, MERGE activities
        std::vector<RawAct> full_act;
        bool sells_complete = true;
        auto pull_act = [&](const char* type_q, const char* side_q, int max_pg, bool track_trunc) {
            std::string cur;
            for (int pg = 0; pg < max_pg; ++pg) {
                std::string url = std::string(BASE_V2) + "/activity?user=" + lw.wallet + "&type=" + type_q;
                if (side_q && side_q[0]) url += std::string("&side=") + side_q;
                if (stop_ts > 0) url += "&start=" + std::to_string(stop_ts);
                if (cur.empty()) url += "&limit=500";
                else url += "&cursor=" + HttpClient::url_encode(cur);
                std::string body;
                if (!http.get_json(url, body)) break;
                bool hm = false, stp = false;
                std::string nc;
                parse_activity_json(body, stop_ts, full_act, hm, nc, stp);
                if (!hm || stp || nc.empty()) return;
                if (pg == max_pg - 1 && track_trunc) sells_complete = false;
                cur = nc;
            }
        };
        pull_act("TRADE", "SELL", cfg.max_act_pages, true);
        pull_act("TRADE", "BUY", cfg.max_act_pages, false);
        pull_act("SPLIT", "", 2, false);
        pull_act("MERGE", "", 2, false);

        // Evaluate via FTLC-verified compact 64B ledger kernel
        std::vector<wf::PositionRec64> ledger = build_ledger_64(full_pos, full_act, sells_complete, window_days, now_ts);
        wf::EvalMetrics ev = wf::evaluate_wallet(ledger, cfg, is_weather, evt_max_z, sells_complete, now_ts);

        size_t done = t3_done.fetch_add(1, std::memory_order_relaxed) + 1;
        {
            std::lock_guard<std::mutex> lk(res_mu);
            if (ev.gates >= 3) {
                candidates.push_back({lw, ev, sells_complete});
            } else {
                skipped.push_back({lw.rank, "Chặng 4 (" + std::to_string(ev.gates) + "/4)",
                                   lw.user_name, lw.wallet, build_flags_str(ev, cfg, evt_max_z, sells_complete)});
            }
        }
        if (done % 5 == 0 || done == t2_pass.size()) {
            emit_progress(0.66 + 0.32 * static_cast<double>(done) / std::max<size_t>(1, t2_pass.size()),
                          "🔬 Chặng 4: Kiểm toán 4 Lưới " + std::to_string(done) + "/" + std::to_string(t2_pass.size()) +
                          " • 429s: " + std::to_string(http.rate_429()));
        }
    });

    std::sort(candidates.begin(), candidates.end(), [](const CandidateItem& a, const CandidateItem& b) {
        if (a.m.gates != b.m.gates) return a.m.gates > b.m.gates;
        if (a.m.deflated_z != b.m.deflated_z) return a.m.deflated_z > b.m.deflated_z;
        return a.m.roi_pct > b.m.roi_pct;
    });

    const double elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const int64_t cached_cnt = cache.count_valid(now_ts);

    // Emit final NDJSON result payload
    std::printf("{\"type\":\"done\",\"meta\":{\"version\":\"%s\",\"cat\":\"%s\",\"range\":\"%s\","
                "\"window_days\":%d,\"total_lb\":%d,\"drop_s1\":%d,\"drop_t1\":%d,\"drop_t2\":%d,"
                "\"t3_audited\":%zu,\"min_event_z\":%.1f,\"evt_max_z\":%.2f,\"fwer_z\":%.2f,"
                "\"rate_429\":%lld,\"elapsed\":%.2f,\"cached\":%lld},\"candidates\":[",
                VERSION, category.c_str(), range.c_str(), window_days, total_lb, drop_s1, drop_t1, drop_t2,
                t2_pass.size(), cfg.min_event_z, evt_max_z, fwer_z,
                static_cast<long long>(http.rate_429()), elapsed_s, static_cast<long long>(cached_cnt));

    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        const auto& m = c.m;
        const std::string flags_str = build_flags_str(m, cfg, evt_max_z, c.sells_complete);
        if (i > 0) std::putchar(',');
        std::printf(
            "{\"rank\":%d,\"gates\":%d,\"user_name\":\"%s\",\"wallet\":\"%s\","
            "\"tot_pnl\":%.2f,\"roi_pct\":%.2f,\"cap_edge_pct\":%.2f,\"z_score\":%.2f,\"deflated_z\":%.3f,"
            "\"ex_top5\":%.2f,\"ex_top5_pct\":%.1f,\"has_ex_top5_pct\":%s,"
            "\"pnl_30d\":%.2f,\"roi_30d\":%.2f,\"n_30d\":%d,\"is_recent_neg\":%s,"
            "\"months_pos\":%d,\"months_total\":%d,\"wf_pos\":%d,\"wf_total\":%d,"
            "\"n_events\":%d,\"markets_30d\":%d,\"med_hold_hours\":%.1f,\"has_hold_data\":%s,"
            "\"zero_sell_pct\":%.0f,\"redeem_pnl_pct\":%.0f,\"med_pos\":%.1f,"
            "\"core_pct\":%.1f,\"high_fav_pct\":%.1f,\"hedged_pct\":%.1f,\"open_pnl\":%.1f,"
            "\"flags\":\"%s\",\"profile_url\":\"https://polymarket.com/profile/%s\"}",
            c.lb.rank, m.gates, json_escape(c.lb.user_name).c_str(), c.lb.wallet.c_str(),
            m.tot_pnl, m.roi_pct, m.cap_edge_pct, m.z_score, m.deflated_z,
            m.ex_top5, m.ex_top5_pct, m.has_ex_top5_pct ? "true" : "false",
            m.pnl_30d, m.roi_30d, m.n_30d, m.is_recent_neg ? "true" : "false",
            m.months_pos, m.months_total, m.wf_pos, m.wf_total,
            m.n_events, m.markets_30d, m.med_hold_hours, m.has_hold_data ? "true" : "false",
            m.zero_sell_pct, m.redeem_pnl_pct, m.med_pos_30d,
            m.core_pct, m.high_fav_pct, m.hedged_pct, m.open_pnl,
            json_escape(flags_str).c_str(), c.lb.wallet.c_str());
    }
    std::printf("],\"skipped\":[");
    for (size_t i = 0; i < skipped.size(); ++i) {
        const auto& s = skipped[i];
        if (i > 0) std::putchar(',');
        std::printf("{\"rank\":%d,\"gate\":\"%s\",\"user_name\":\"%s\",\"wallet\":\"%s\",\"reason\":\"%s\"}",
                    s.rank, json_escape(s.gate).c_str(), json_escape(s.user_name).c_str(),
                    s.wallet.c_str(), json_escape(s.reason).c_str());
    }
    std::printf("]}\n");
    std::fflush(stdout);
    curl_global_cleanup();
    return 0;
}
