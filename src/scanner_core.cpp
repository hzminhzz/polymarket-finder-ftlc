#include "pm_types.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace pm {

struct ScanSummary {
    uint64_t events = 0;
    uint64_t gaps = 0;
    uint64_t epoch_resets = 0;
    uint64_t trades = 0;
    int64_t  total_notional_micro = 0;
};

// Hot-path scanner kernel: zero-alloc, noexcept, fixed-point spread/epoch/gap check.
[[gnu::noinline]] ScanSummary scan_batch(
    const MarketEvent32* events,
    size_t count,
    uint16_t& last_epoch_id,
    uint32_t& last_seq_value) noexcept {
    ScanSummary out{};
    for (size_t i = 0; i < count; ++i) {
        const MarketEvent32& e = events[i];
        if (last_epoch_id != 0 && e.epoch_id != 0 && e.epoch_id != last_epoch_id) {
            ++out.epoch_resets;
        } else if (last_seq_value != 0 && e.seq_value > last_seq_value + 1) {
            ++out.gaps;
        }
        if (e.epoch_id != 0) last_epoch_id = e.epoch_id;
        if (e.seq_value != 0) last_seq_value = e.seq_value;
        if (unpack_event_type(e.meta) == EventType::LAST_TRADE) ++out.trades;
        out.total_notional_micro += (static_cast<int64_t>(e.price_micro) * e.size_micro) / PRICE_SCALE;
        ++out.events;
    }
    return out;
}

int scan_shard_file(const char* path, int n_threads, bool no_timing, bool verify_crc) {
    if (n_threads < 1) n_threads = 1;
    if (n_threads > 4) n_threads = 4;  // shared-VPS cap

    int fd = ::open(path, O_RDONLY);
    if (fd < 0) {
        std::fprintf(stderr, "ERROR: cannot open shard %s\n", path);
        return 1;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || static_cast<size_t>(st.st_size) < sizeof(ShardHeader64)) {
        std::fprintf(stderr, "ERROR: shard %s too small (< 64B header)\n", path);
        ::close(fd);
        return 2;
    }
    const size_t fsize = static_cast<size_t>(st.st_size);
    void* mapped = ::mmap(nullptr, fsize, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) {
        std::fprintf(stderr, "ERROR: mmap failed for %s\n", path);
        ::close(fd);
        return 3;
    }

    const auto* hdr = static_cast<const ShardHeader64*>(mapped);
    if (hdr->magic != SHARD_MAGIC || hdr->version != SHARD_VERSION || hdr->record_size != sizeof(MarketEvent32)) {
        std::fprintf(stderr, "ERROR: corrupt shard header (magic=0x%08x ver=%u rec=%u)\n",
                     hdr->magic, hdr->version, hdr->record_size);
        ::munmap(mapped, fsize);
        ::close(fd);
        return 4;
    }
    const size_t expected_bytes = sizeof(ShardHeader64) + static_cast<size_t>(hdr->record_count) * sizeof(MarketEvent32);
    if (expected_bytes != fsize) {
        std::fprintf(stderr, "ERROR: truncated shard (expected=%zu actual=%zu)\n", expected_bytes, fsize);
        ::munmap(mapped, fsize);
        ::close(fd);
        return 5;
    }

    const auto* recs = reinterpret_cast<const MarketEvent32*>(static_cast<const uint8_t*>(mapped) + sizeof(ShardHeader64));
    const size_t n = static_cast<size_t>(hdr->record_count);
    if (verify_crc) {
        const uint32_t actual_crc = crc32_update(0u, recs, n * sizeof(MarketEvent32));
        if (actual_crc != hdr->payload_crc32) {
            std::fprintf(stderr, "ERROR: CRC-32 mismatch (header=0x%08x actual=0x%08x)\n",
                         hdr->payload_crc32, actual_crc);
            ::munmap(mapped, fsize);
            ::close(fd);
            return 6;
        }
    }

    const auto t0 = std::chrono::steady_clock::now();
    ScanSummary tot{};
    if (n_threads == 1 || n < 1024) {
        uint16_t ep = 0;
        uint32_t sq = 0;
        tot = scan_batch(recs, n, ep, sq);
    } else {
        std::vector<ScanSummary> parts(static_cast<size_t>(n_threads));
        std::vector<std::thread> ths;
        const size_t per = n / static_cast<size_t>(n_threads);
        for (int t = 0; t < n_threads; ++t) {
            const size_t beg = static_cast<size_t>(t) * per;
            const size_t len = (t == n_threads - 1) ? (n - beg) : per;
            ths.emplace_back([&, t, beg, len]() {
                uint16_t ep = 0;
                uint32_t sq = 0;
                parts[static_cast<size_t>(t)] = scan_batch(recs + beg, len, ep, sq);
            });
        }
        for (auto& th : ths) th.join();
        for (const auto& p : parts) {
            tot.events += p.events;
            tot.gaps += p.gaps;
            tot.epoch_resets += p.epoch_resets;
            tot.trades += p.trades;
            tot.total_notional_micro += p.total_notional_micro;
        }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    if (no_timing) {
        std::printf("events=%llu trades=%llu gaps=%llu epoch_resets=%llu notional_micro=%lld\n",
                    static_cast<unsigned long long>(tot.events),
                    static_cast<unsigned long long>(tot.trades),
                    static_cast<unsigned long long>(tot.gaps),
                    static_cast<unsigned long long>(tot.epoch_resets),
                    static_cast<long long>(tot.total_notional_micro));
    } else {
        const double meps = (ms > 0.0) ? (static_cast<double>(tot.events) / (ms * 1000.0)) : 0.0;
        std::printf("events=%llu trades=%llu gaps=%llu epoch_resets=%llu notional_micro=%lld ms=%.3f rate_meps=%.2f\n",
                    static_cast<unsigned long long>(tot.events),
                    static_cast<unsigned long long>(tot.trades),
                    static_cast<unsigned long long>(tot.gaps),
                    static_cast<unsigned long long>(tot.epoch_resets),
                    static_cast<long long>(tot.total_notional_micro),
                    ms, meps);
    }

    ::munmap(mapped, fsize);
    ::close(fd);
    return 0;
}

}  // namespace pm

int main(int argc, char** argv) {
    using namespace pm;
    bool self_test = false;
    bool no_timing = false;
    bool verify_crc = true;
    int threads = 4;
    const char* shard_path = nullptr;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--self-test") == 0) self_test = true;
        else if (std::strcmp(argv[i], "--no-timing") == 0) no_timing = true;
        else if (std::strcmp(argv[i], "--no-crc") == 0) verify_crc = false;
        else if (std::strcmp(argv[i], "--threads") == 0 && i + 1 < argc) threads = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--shard") == 0 && i + 1 < argc) shard_path = argv[++i];
        else if (argv[i][0] != '-' && shard_path == nullptr) shard_path = argv[i];
        else {
            std::fprintf(stderr, "ERROR: unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    if (self_test || shard_path == nullptr) {
        const uint8_t m_bid = pack_meta(EventType::PRICE_CHANGE, 1, ProtocolVersion::V3_POS_PUSD);
        const uint8_t m_ask = pack_meta(EventType::PRICE_CHANGE, 2, ProtocolVersion::V3_POS_PUSD);
        const uint8_t m_trd = pack_meta(EventType::LAST_TRADE, 1, ProtocolVersion::V3_POS_PUSD);
        const uint8_t f_l2  = pack_flags(false, false, false, false, WsLevel::L2_BOOK);

        const std::array<MarketEvent32, 4> sample{{
            {1735689600000000000ULL, 100'000'000, 0, 100, 520000, 1, m_bid, f_l2},
            {1735689600001000000ULL, 200'000'000, 0, 101, 530000, 1, m_ask, f_l2},
            {1735689600002000000ULL,  50'000'000, 0, 103, 525000, 1, m_trd, f_l2},
            {1735689600003000000ULL,  20'000'000, 0,   1, 526000, 2, m_bid, f_l2},
        }};
        uint16_t last_epoch = 0;
        uint32_t last_seq = 0;
        const ScanSummary s = scan_batch(sample.data(), sample.size(), last_epoch, last_seq);
        std::printf("events=%llu trades=%llu gaps=%llu epoch_resets=%llu notional_micro=%lld\n",
                    static_cast<unsigned long long>(s.events),
                    static_cast<unsigned long long>(s.trades),
                    static_cast<unsigned long long>(s.gaps),
                    static_cast<unsigned long long>(s.epoch_resets),
                    static_cast<long long>(s.total_notional_micro));
        return 0;
    }

    return scan_shard_file(shard_path, threads, no_timing, verify_crc);
}
