#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

#ifdef __FTLC__
#define PM_LAYOUT_TIGHT_32 [[layout::tight]] [[layout::fits(32)]]
#define PM_LAYOUT_TIGHT_64 [[layout::tight]] [[layout::fits(64)]]
#define PM_LAYOUT_ALONE    [[layout::alone]]
#else
#define PM_LAYOUT_TIGHT_32
#define PM_LAYOUT_TIGHT_64
#define PM_LAYOUT_ALONE
#endif

namespace pm {

// Fixed-point scaling (Law 3: exact integer arithmetic, never IEEE-754 float for money)
// Prices in micro-USDC/pUSD [0..1_000_000]; sizes in micro-shares (1e-6).
static constexpr int64_t PRICE_SCALE = 1'000'000;
static constexpr int64_t SIZE_SCALE  = 1'000'000;

// Market protocol version (Gamma `version`: "v1" -> clobTokenIds, "v2" -> positionIds / ExchangeV3)
enum class ProtocolVersion : uint8_t {
    V1_CTF      = 1,
    V2_CTF_PUSD = 2,
    V3_POS_PUSD = 3,
};

// CLOB Market WS subscription depth (`level`: 1 | 2 | 3, default 2 per api-reference/wss/market.md)
enum class WsLevel : uint8_t {
    L1_BBO   = 1,
    L2_BOOK  = 2,
    L3_ORDER = 3,
};

enum class EventType : uint8_t {
    BOOK            = 1,
    PRICE_CHANGE    = 2,
    LAST_TRADE      = 3,
    TICK_SIZE       = 4,
    BEST_BID_ASK    = 5,
    NEW_MARKET      = 6,
    MARKET_RESOLVED = 7,
};

constexpr uint8_t pack_meta(EventType ev, uint8_t side, ProtocolVersion ver) noexcept {
    return static_cast<uint8_t>(
        (static_cast<uint8_t>(ev) & 0x0Fu) |
        ((side & 0x03u) << 4) |
        ((static_cast<uint8_t>(ver) & 0x03u) << 6));
}

constexpr EventType unpack_event_type(uint8_t meta) noexcept {
    return static_cast<EventType>(meta & 0x0Fu);
}

constexpr uint8_t pack_flags(
    bool snapshot,
    bool neg_risk,
    bool seq_gap,
    bool epoch_reset,
    WsLevel level) noexcept {
    return static_cast<uint8_t>(
        (snapshot ? 1u : 0u) |
        (neg_risk ? 2u : 0u) |
        (seq_gap ? 4u : 0u) |
        (epoch_reset ? 8u : 0u) |
        ((static_cast<uint8_t>(level) & 0x03u) << 4));
}

constexpr WsLevel unpack_level(uint8_t flags) noexcept {
    return static_cast<WsLevel>((flags >> 4) & 0x03u);
}

// 32-byte fixed-width market event shard record (2 per 64B cache line, zero padding)
// Tracks live top-level `epoch` and `seq` verified on wss://ws-subscriptions-clob.polymarket.com/ws/market
struct PM_LAYOUT_TIGHT_32 MarketEvent32 {
    uint64_t ts_event_ns;   // 8B: UTC epoch ns (source event timestamp)
    int64_t  size_micro;    // 8B: fixed-point size * 1e6
    uint32_t token_idx;     // 4B: dense local index [0..N_tokens) -> token_id / position_id dict
    uint32_t seq_value;     // 4B: `seq` monotonic counter within `epoch`
    int32_t  price_micro;   // 4B: fixed-point price * 1e6 (0..1_000_000)
    uint16_t epoch_id;      // 2B: non-zero hashed `epoch` ID (detects engine restarts)
    uint8_t  meta;          // 1B: event_type(4) | side(2) | proto_ver(2)
    uint8_t  flags;         // 1B: snapshot(1) | neg_risk(1) | seq_gap(1) | epoch_reset(1) | ws_level(2) | rsv(2)
};
static_assert(sizeof(MarketEvent32) == 32, "MarketEvent32 must be exactly 32 bytes");
static_assert(offsetof(MarketEvent32, ts_event_ns) == 0);
static_assert(offsetof(MarketEvent32, size_micro) == 8);
static_assert(offsetof(MarketEvent32, token_idx) == 16);
static_assert(offsetof(MarketEvent32, seq_value) == 20);
static_assert(offsetof(MarketEvent32, price_micro) == 24);
static_assert(offsetof(MarketEvent32, epoch_id) == 28);
static_assert(offsetof(MarketEvent32, meta) == 30);
static_assert(offsetof(MarketEvent32, flags) == 31);

// 64-byte binary shard header (Law 5: magic/version + CRC-32 frame validation)
static constexpr uint32_t SHARD_MAGIC = 0x48534D50u;  // "PMSH" little-endian
static constexpr uint32_t SHARD_VERSION = 1u;

struct PM_LAYOUT_TIGHT_64 ShardHeader64 {
    uint32_t magic;
    uint32_t version;
    uint64_t record_count;
    uint64_t created_ns;
    uint32_t record_size;
    uint32_t payload_crc32;
    uint64_t reserved[4];
};
static_assert(sizeof(ShardHeader64) == 64, "ShardHeader64 must be exactly 64 bytes");

// Cache-line isolated per-shard atomic counters (zero false sharing)
struct alignas(64) ShardCounters {
    alignas(64) PM_LAYOUT_ALONE std::atomic<uint64_t> events_seen{0};
    alignas(64) PM_LAYOUT_ALONE std::atomic<uint64_t> seq_gaps{0};
    alignas(64) PM_LAYOUT_ALONE std::atomic<uint64_t> epoch_resets{0};
    alignas(64) PM_LAYOUT_ALONE std::atomic<uint64_t> alerts_emitted{0};
};

// Bounded lock-free SPSC ring buffer (Law 4: bounded queue, decouples WS I/O from disk/scan)
template <typename T, size_t Capacity>
class SpscRing {
    static_assert((Capacity & (Capacity - 1)) == 0 && Capacity >= 2, "Capacity must be power of two >= 2");
    static constexpr size_t MASK = Capacity - 1;

    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
    alignas(64) std::array<T, Capacity> buf_{};

public:
    bool try_push(const T& item) noexcept {
        const size_t h = head_.load(std::memory_order_relaxed);
        const size_t next = (h + 1) & MASK;
        if (next == tail_.load(std::memory_order_acquire)) return false;
        buf_[h] = item;
        head_.store(next, std::memory_order_release);
        return true;
    }

    bool try_pop(T& out) noexcept {
        const size_t t = tail_.load(std::memory_order_relaxed);
        if (t == head_.load(std::memory_order_acquire)) return false;
        out = buf_[t];
        tail_.store((t + 1) & MASK, std::memory_order_release);
        return true;
    }

    size_t approx_size() const noexcept {
        return (head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire)) & MASK;
    }
};

// Exact integer decimal parser -> micro-units (1e-6), fail-closed on NaN/Inf/garbage/overflow
inline bool parse_fixed_micro(std::string_view sv, int64_t& out) noexcept {
    if (sv.empty()) return false;
    size_t i = 0;
    bool neg = false;
    if (sv[i] == '-') { neg = true; ++i; }
    else if (sv[i] == '+') { ++i; }
    if (i >= sv.size()) return false;

    int64_t int_part = 0, frac_part = 0;
    int frac_digits = 0;
    bool seen_digit = false, seen_dot = false;
    constexpr int64_t MAX_INT = (std::numeric_limits<int64_t>::max() / PRICE_SCALE) - 2;

    for (; i < sv.size(); ++i) {
        const char c = sv[i];
        if (c == '.') {
            if (seen_dot) return false;
            seen_dot = true;
            continue;
        }
        if (c < '0' || c > '9') return false;
        seen_digit = true;
        const int d = c - '0';
        if (!seen_dot) {
            if (int_part > MAX_INT / 10) return false;
            int_part = int_part * 10 + d;
            if (int_part > MAX_INT) return false;
        } else if (frac_digits < 6) {
            frac_part = frac_part * 10 + d;
            ++frac_digits;
        }
    }
    if (!seen_digit) return false;
    while (frac_digits < 6) { frac_part *= 10; ++frac_digits; }
    const int64_t val = int_part * PRICE_SCALE + frac_part;
    out = neg ? -val : val;
    return true;
}

// Deterministic non-zero 16-bit FNV-1a hash of WS `epoch` string (0 reserved for unset)
inline uint16_t hash_epoch_u16(std::string_view epoch) noexcept {
    if (epoch.empty()) return 0;
    uint32_t h = 2166136261u;
    for (unsigned char c : epoch) { h ^= c; h *= 16777619u; }
    const uint16_t folded = static_cast<uint16_t>((h ^ (h >> 16)) & 0xFFFFu);
    return folded == 0 ? 1u : folded;
}

// IEEE 802.3 CRC-32 (zero-alloc, noexcept, dual-compiler safe)
inline uint32_t crc32_update(uint32_t crc, const void* data, size_t len) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; ++i) {
        c ^= p[i];
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(c & 1u));
            c = (c >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~c;
}

}  // namespace pm
