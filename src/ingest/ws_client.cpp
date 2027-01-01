#include "pm_ingest.hpp"

#include "simdjson.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace pm::ingest {
namespace {

using SteadyClock = std::chrono::steady_clock;
using SystemClock = std::chrono::system_clock;

uint64_t now_utc_ns() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            SystemClock::now().time_since_epoch()).count());
}

uint64_t parse_ts_ms_to_ns(simdjson::dom::element el) noexcept {
    uint64_t ms = 0;
    if (el.get_uint64().get(ms) == simdjson::SUCCESS) {
        return ms > 10'000'000'000'000ULL ? ms : ms * 1'000'000ULL;
    }
    std::string_view sv;
    if (el.get_string().get(sv) == simdjson::SUCCESS && !sv.empty()) {
        uint64_t v = 0;
        for (char c : sv) {
            if (c < '0' || c > '9') return now_utc_ns();
            v = v * 10 + static_cast<uint64_t>(c - '0');
        }
        return v > 10'000'000'000'000ULL ? v : v * 1'000'000ULL;
    }
    return now_utc_ns();
}

uint32_t parse_u32_any(simdjson::dom::element el) noexcept {
    uint64_t v = 0;
    if (el.get_uint64().get(v) == simdjson::SUCCESS) {
        return static_cast<uint32_t>(v);
    }
    std::string_view sv;
    if (el.get_string().get(sv) == simdjson::SUCCESS && !sv.empty()) {
        uint64_t acc = 0;
        for (char c : sv) {
            if (c < '0' || c > '9') return 0;
            acc = acc * 10 + static_cast<uint64_t>(c - '0');
        }
        return static_cast<uint32_t>(acc);
    }
    return 0;
}

bool ssl_write_all(SSL* ssl, int fd, const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        int n = SSL_write(ssl, data + off, static_cast<int>(len - off));
        if (n > 0) {
            off += static_cast<size_t>(n);
            continue;
        }
        int err = SSL_get_error(ssl, n);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = (err == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
            if (::poll(&pfd, 1, 5000) <= 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

bool send_ws_frame(SSL* ssl, int fd, uint8_t opcode, const uint8_t* payload, size_t len) {
    uint8_t mask[4];
    if (RAND_bytes(mask, 4) != 1) return false;

    std::vector<uint8_t> frame;
    frame.reserve(14 + len);
    frame.push_back(static_cast<uint8_t>(0x80u | (opcode & 0x0Fu)));
    if (len < 126) {
        frame.push_back(static_cast<uint8_t>(0x80u | len));
    } else if (len <= 65535) {
        frame.push_back(static_cast<uint8_t>(0x80u | 126u));
        frame.push_back(static_cast<uint8_t>((len >> 8) & 0xFFu));
        frame.push_back(static_cast<uint8_t>(len & 0xFFu));
    } else {
        frame.push_back(static_cast<uint8_t>(0x80u | 127u));
        for (int shift = 56; shift >= 0; shift -= 8) {
            frame.push_back(static_cast<uint8_t>((len >> shift) & 0xFFu));
        }
    }
    frame.insert(frame.end(), mask, mask + 4);
    for (size_t i = 0; i < len; ++i) {
        frame.push_back(static_cast<uint8_t>(payload[i] ^ mask[i & 3u]));
    }
    return ssl_write_all(ssl, fd, frame.data(), frame.size());
}

bool send_ws_text(SSL* ssl, int fd, std::string_view text) {
    return send_ws_frame(
        ssl, fd, 0x1u,
        reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

struct SeqState {
    uint16_t epoch_id = 0;
    uint32_t seq_value = 0;
    bool initialized = false;
};

struct FrameDecoder {
    const std::unordered_map<std::string_view, const TokenEntry*>& tok_map;
    std::vector<SeqState>& seq_states;
    WsLevel level;
    SpscRing<MarketEvent32, 65536>& ring;
    IngestStats& stats;

    void push_event(const MarketEvent32& ev) noexcept {
        if (!ring.try_push(ev)) {
            ++stats.ring_drops;
        }
    }

    void update_seq(uint32_t token_idx, uint16_t epoch_id, uint32_t seq_val,
                    bool& out_seq_gap, bool& out_epoch_reset) noexcept {
        out_seq_gap = false;
        out_epoch_reset = false;
        if (epoch_id == 0 && seq_val == 0) return;
        if (token_idx >= seq_states.size()) return;
        auto& st = seq_states[token_idx];
        if (!st.initialized) {
            st.epoch_id = epoch_id;
            st.seq_value = seq_val;
            st.initialized = true;
            return;
        }
        if (epoch_id != 0 && st.epoch_id != 0 && epoch_id != st.epoch_id) {
            out_epoch_reset = true;
            st.epoch_id = epoch_id;
            st.seq_value = seq_val;
            return;
        }
        if (seq_val > st.seq_value + 1u) {
            out_seq_gap = true;
        }
        if (seq_val > st.seq_value) {
            st.seq_value = seq_val;
        }
    }

    void extract_epoch_seq(simdjson::dom::object obj, uint16_t& epoch_id, uint32_t& seq_val) noexcept {
        epoch_id = 0;
        seq_val = 0;
        std::string_view ep_sv;
        if (obj["epoch"].get_string().get(ep_sv) == simdjson::SUCCESS) {
            epoch_id = hash_epoch_u16(ep_sv);
        } else {
            uint64_t ep_u64 = 0;
            if (obj["epoch"].get_uint64().get(ep_u64) == simdjson::SUCCESS && ep_u64 != 0) {
                uint16_t folded = static_cast<uint16_t>((ep_u64 ^ (ep_u64 >> 16)) & 0xFFFFu);
                epoch_id = folded == 0 ? 1u : folded;
            }
        }
        simdjson::dom::element seq_el;
        if (obj["seq"].get(seq_el) == simdjson::SUCCESS) {
            seq_val = parse_u32_any(seq_el);
        }
        // Fallback for nested `sequence: { epoch, value }` if ever emitted
        simdjson::dom::object seq_obj;
        if (epoch_id == 0 && obj["sequence"].get_object().get(seq_obj) == simdjson::SUCCESS) {
            if (seq_obj["epoch"].get_string().get(ep_sv) == simdjson::SUCCESS) {
                epoch_id = hash_epoch_u16(ep_sv);
            }
            if (seq_obj["value"].get(seq_el) == simdjson::SUCCESS) {
                seq_val = parse_u32_any(seq_el);
            }
        }
    }

    void handle_object(simdjson::dom::object obj) {
        std::string_view ev_type;
        if (obj["event_type"].get_string().get(ev_type) != simdjson::SUCCESS) {
            return;
        }
        uint16_t epoch_id = 0;
        uint32_t seq_val = 0;
        extract_epoch_seq(obj, epoch_id, seq_val);

        uint64_t ts_ns = now_utc_ns();
        simdjson::dom::element ts_el;
        if (obj["timestamp"].get(ts_el) == simdjson::SUCCESS) {
            ts_ns = parse_ts_ms_to_ns(ts_el);
        }

        if (ev_type == "book") {
            std::string_view asset_id;
            if (obj["asset_id"].get_string().get(asset_id) != simdjson::SUCCESS) return;
            auto it = tok_map.find(asset_id);
            if (it == tok_map.end()) return;
            const TokenEntry* te = it->second;

            bool seq_gap = false, epoch_reset = false;
            update_seq(te->token_idx, epoch_id, seq_val, seq_gap, epoch_reset);

            auto emit_side = [&](const char* key, uint8_t side) {
                simdjson::dom::array arr;
                if (obj[key].get_array().get(arr) != simdjson::SUCCESS) return;
                for (simdjson::dom::element lv_el : arr) {
                    simdjson::dom::object lv;
                    if (lv_el.get_object().get(lv) != simdjson::SUCCESS) continue;
                    std::string_view p_sv, s_sv;
                    if (lv["price"].get_string().get(p_sv) != simdjson::SUCCESS) continue;
                    if (lv["size"].get_string().get(s_sv) != simdjson::SUCCESS) continue;
                    int64_t p_micro = 0, s_micro = 0;
                    if (!parse_fixed_micro(p_sv, p_micro) || !parse_fixed_micro(s_sv, s_micro)) {
                        ++stats.parse_errors;
                        continue;
                    }
                    if (p_micro < 0 || p_micro > PRICE_SCALE || s_micro < 0) {
                        ++stats.parse_errors;
                        continue;
                    }
                    MarketEvent32 ev{};
                    ev.ts_event_ns = ts_ns;
                    ev.size_micro  = s_micro;
                    ev.token_idx   = te->token_idx;
                    ev.seq_value   = seq_val;
                    ev.price_micro = static_cast<int32_t>(p_micro);
                    ev.epoch_id    = epoch_id;
                    ev.meta        = pack_meta(EventType::BOOK, side, te->proto_ver);
                    ev.flags       = pack_flags(true, te->neg_risk, seq_gap, epoch_reset, level);
                    push_event(ev);
                }
            };
            emit_side("bids", 0);
            emit_side("asks", 1);
            return;
        }

        if (ev_type == "price_change") {
            simdjson::dom::array pcs;
            if (obj["price_changes"].get_array().get(pcs) == simdjson::SUCCESS) {
                for (simdjson::dom::element pc_el : pcs) {
                    simdjson::dom::object pc;
                    if (pc_el.get_object().get(pc) != simdjson::SUCCESS) continue;
                    std::string_view asset_id, p_sv, s_sv, side_sv;
                    if (pc["asset_id"].get_string().get(asset_id) != simdjson::SUCCESS) continue;
                    auto it = tok_map.find(asset_id);
                    if (it == tok_map.end()) continue;
                    const TokenEntry* te = it->second;

                    if (pc["price"].get_string().get(p_sv) != simdjson::SUCCESS) continue;
                    if (pc["size"].get_string().get(s_sv) != simdjson::SUCCESS) continue;
                    int64_t p_micro = 0, s_micro = 0;
                    if (!parse_fixed_micro(p_sv, p_micro) || !parse_fixed_micro(s_sv, s_micro)) {
                        ++stats.parse_errors;
                        continue;
                    }
                    if (p_micro < 0 || p_micro > PRICE_SCALE || s_micro < 0) {
                        ++stats.parse_errors;
                        continue;
                    }
                    uint8_t side = 0;
                    if (pc["side"].get_string().get(side_sv) == simdjson::SUCCESS) {
                        side = (side_sv == "SELL" || side_sv == "sell") ? 1u : 0u;
                    }
                    bool seq_gap = false, epoch_reset = false;
                    update_seq(te->token_idx, epoch_id, seq_val, seq_gap, epoch_reset);

                    MarketEvent32 ev{};
                    ev.ts_event_ns = ts_ns;
                    ev.size_micro  = s_micro;
                    ev.token_idx   = te->token_idx;
                    ev.seq_value   = seq_val;
                    ev.price_micro = static_cast<int32_t>(p_micro);
                    ev.epoch_id    = epoch_id;
                    ev.meta        = pack_meta(EventType::PRICE_CHANGE, side, te->proto_ver);
                    ev.flags       = pack_flags(false, te->neg_risk, seq_gap, epoch_reset, level);
                    push_event(ev);
                }
            }
            return;
        }

        if (ev_type == "last_trade_price") {
            std::string_view asset_id, p_sv, s_sv, side_sv;
            if (obj["asset_id"].get_string().get(asset_id) != simdjson::SUCCESS) return;
            auto it = tok_map.find(asset_id);
            if (it == tok_map.end()) return;
            const TokenEntry* te = it->second;

            if (obj["price"].get_string().get(p_sv) != simdjson::SUCCESS) return;
            int64_t p_micro = 0, s_micro = 0;
            if (!parse_fixed_micro(p_sv, p_micro) || p_micro < 0 || p_micro > PRICE_SCALE) {
                ++stats.parse_errors;
                return;
            }
            if (obj["size"].get_string().get(s_sv) == simdjson::SUCCESS) {
                if (!parse_fixed_micro(s_sv, s_micro) || s_micro < 0) s_micro = 0;
            }
            uint8_t side = 0;
            if (obj["side"].get_string().get(side_sv) == simdjson::SUCCESS) {
                side = (side_sv == "SELL" || side_sv == "sell") ? 1u : 0u;
            }
            bool seq_gap = false, epoch_reset = false;
            update_seq(te->token_idx, epoch_id, seq_val, seq_gap, epoch_reset);

            MarketEvent32 ev{};
            ev.ts_event_ns = ts_ns;
            ev.size_micro  = s_micro;
            ev.token_idx   = te->token_idx;
            ev.seq_value   = seq_val;
            ev.price_micro = static_cast<int32_t>(p_micro);
            ev.epoch_id    = epoch_id;
            ev.meta        = pack_meta(EventType::LAST_TRADE, side, te->proto_ver);
            ev.flags       = pack_flags(false, te->neg_risk, seq_gap, epoch_reset, level);
            push_event(ev);
            return;
        }

        if (ev_type == "best_bid_ask") {
            std::string_view asset_id, bid_sv, ask_sv;
            if (obj["asset_id"].get_string().get(asset_id) != simdjson::SUCCESS) return;
            auto it = tok_map.find(asset_id);
            if (it == tok_map.end()) return;
            const TokenEntry* te = it->second;

            bool seq_gap = false, epoch_reset = false;
            update_seq(te->token_idx, epoch_id, seq_val, seq_gap, epoch_reset);

            if (obj["best_bid"].get_string().get(bid_sv) == simdjson::SUCCESS) {
                int64_t p_micro = 0;
                if (parse_fixed_micro(bid_sv, p_micro) && p_micro >= 0 && p_micro <= PRICE_SCALE) {
                    MarketEvent32 ev{};
                    ev.ts_event_ns = ts_ns;
                    ev.size_micro  = 0;
                    ev.token_idx   = te->token_idx;
                    ev.seq_value   = seq_val;
                    ev.price_micro = static_cast<int32_t>(p_micro);
                    ev.epoch_id    = epoch_id;
                    ev.meta        = pack_meta(EventType::BEST_BID_ASK, 0, te->proto_ver);
                    ev.flags       = pack_flags(false, te->neg_risk, seq_gap, epoch_reset, level);
                    push_event(ev);
                }
            }
            if (obj["best_ask"].get_string().get(ask_sv) == simdjson::SUCCESS) {
                int64_t p_micro = 0;
                if (parse_fixed_micro(ask_sv, p_micro) && p_micro >= 0 && p_micro <= PRICE_SCALE) {
                    MarketEvent32 ev{};
                    ev.ts_event_ns = ts_ns;
                    ev.size_micro  = 0;
                    ev.token_idx   = te->token_idx;
                    ev.seq_value   = seq_val;
                    ev.price_micro = static_cast<int32_t>(p_micro);
                    ev.epoch_id    = epoch_id;
                    ev.meta        = pack_meta(EventType::BEST_BID_ASK, 1, te->proto_ver);
                    ev.flags       = pack_flags(false, te->neg_risk, seq_gap, epoch_reset, level);
                    push_event(ev);
                }
            }
        }
    }
};

}  // namespace

bool capture_ws_market(
    const std::vector<TokenEntry>& tokens,
    const std::string& ws_host,
    const std::string& ws_path,
    WsLevel level,
    int duration_sec,
    const std::string& out_shard_path,
    IngestStats& stats) {
    const auto t0 = SteadyClock::now();
    if (tokens.empty()) {
        std::fprintf(stderr, "ERROR: capture_ws_market requires non-empty token list\n");
        return false;
    }
    if (duration_sec <= 0) duration_sec = 5;

    // 1. TCP connect
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    int gai = ::getaddrinfo(ws_host.c_str(), "443", &hints, &res);
    if (gai != 0 || !res) {
        std::fprintf(stderr, "ERROR: getaddrinfo(%s) failed: %s\n", ws_host.c_str(), ::gai_strerror(gai));
        return false;
    }

    int fd = -1;
    for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
        fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv{};
        tv.tv_sec = 10;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (::connect(fd, p->ai_addr, p->ai_addrlen) == 0) break;
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0) {
        std::fprintf(stderr, "ERROR: TCP connect to %s:443 failed\n", ws_host.c_str());
        return false;
    }

    // 2. OpenSSL TLS 1.3 handshake with strict peer + hostname verification (Law 2: fail closed)
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) { ::close(fd); return false; }
    SSL_CTX_set_default_verify_paths(ctx);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);

    SSL* ssl = SSL_new(ctx);
    if (!ssl) { SSL_CTX_free(ctx); ::close(fd); return false; }
    SSL_set_fd(ssl, fd);
    SSL_set_tlsext_host_name(ssl, ws_host.c_str());
    SSL_set1_host(ssl, ws_host.c_str());

    if (SSL_connect(ssl) != 1) {
        std::fprintf(stderr, "ERROR: TLS handshake failed for %s\n", ws_host.c_str());
        SSL_free(ssl);
        SSL_CTX_free(ctx);
        ::close(fd);
        return false;
    }

    // 3. RFC 6455 HTTP/1.1 Upgrade handshake
    uint8_t key_raw[16];
    if (RAND_bytes(key_raw, sizeof(key_raw)) != 1) {
        SSL_free(ssl); SSL_CTX_free(ctx); ::close(fd); return false;
    }
    unsigned char key_b64[32] = {};
    EVP_EncodeBlock(key_b64, key_raw, 16);

    std::string req =
        "GET " + ws_path + " HTTP/1.1\r\n"
        "Host: " + ws_host + "\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: " + std::string(reinterpret_cast<char*>(key_b64)) + "\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "User-Agent: pm_scanner/1.0\r\n\r\n";

    if (!ssl_write_all(ssl, fd, reinterpret_cast<const uint8_t*>(req.data()), req.size())) {
        std::fprintf(stderr, "ERROR: failed sending WS upgrade request\n");
        SSL_free(ssl); SSL_CTX_free(ctx); ::close(fd); return false;
    }

    std::vector<uint8_t> rx_buf;
    rx_buf.reserve(65536);
    std::string hdr;
    size_t hdr_end = std::string::npos;
    uint8_t tmp[4096];
    while (hdr_end == std::string::npos && hdr.size() < 16384) {
        int n = SSL_read(ssl, tmp, sizeof(tmp));
        if (n <= 0) {
            std::fprintf(stderr, "ERROR: EOF during WS upgrade response\n");
            SSL_free(ssl); SSL_CTX_free(ctx); ::close(fd); return false;
        }
        hdr.append(reinterpret_cast<const char*>(tmp), static_cast<size_t>(n));
        hdr_end = hdr.find("\r\n\r\n");
    }
    if (hdr_end == std::string::npos || hdr.find(" 101 ") == std::string::npos) {
        std::fprintf(stderr, "ERROR: WS upgrade rejected: %.120s\n", hdr.c_str());
        SSL_free(ssl); SSL_CTX_free(ctx); ::close(fd); return false;
    }
    if (hdr_end + 4 < hdr.size()) {
        rx_buf.insert(rx_buf.end(),
                      reinterpret_cast<const uint8_t*>(hdr.data() + hdr_end + 4),
                      reinterpret_cast<const uint8_t*>(hdr.data() + hdr.size()));
    }

    // 4. Switch socket to non-blocking for responsive poll() loop
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    // 5. Subscribe to tokens (Polymarket v2 /ws/market)
    std::string sub;
    sub.reserve(tokens.size() * 88 + 128);
    sub += "{\"assets_ids\":[";
    const size_t max_sub = tokens.size() < 250 ? tokens.size() : 250;
    for (size_t i = 0; i < max_sub; ++i) {
        if (i > 0) sub += ',';
        sub += '"';
        sub += tokens[i].asset_id;
        sub += '"';
    }
    sub += "],\"type\":\"market\",\"level\":";
    sub += std::to_string(static_cast<int>(level));
    sub += ",\"initial_dump\":true,\"custom_feature_enabled\":false}";

    if (!send_ws_text(ssl, fd, sub)) {
        std::fprintf(stderr, "ERROR: failed sending WS subscribe frame\n");
        SSL_free(ssl); SSL_CTX_free(ctx); ::close(fd); return false;
    }

    // 6. Start lock-free SPSC consumer thread (decouples I/O from storage to avoid 1013 slow consumer)
    auto ring = std::make_unique<SpscRing<MarketEvent32, 65536>>();
    std::atomic<bool> producer_done{false};
    std::vector<MarketEvent32> collected;
    collected.reserve(65536);

    std::thread consumer([&]() {
        MarketEvent32 ev{};
        while (true) {
            if (ring->try_pop(ev)) {
                collected.push_back(ev);
            } else if (producer_done.load(std::memory_order_acquire)) {
                while (ring->try_pop(ev)) collected.push_back(ev);
                break;
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
    });

    // Build lookup map & per-token sequence state
    std::unordered_map<std::string_view, const TokenEntry*> tok_map;
    tok_map.reserve(tokens.size() * 2 + 1);
    uint32_t max_idx = 0;
    for (const auto& t : tokens) {
        tok_map.emplace(t.asset_id, &t);
        if (t.token_idx > max_idx) max_idx = t.token_idx;
    }
    std::vector<SeqState> seq_states(static_cast<size_t>(max_idx) + 1u);
    FrameDecoder decoder{tok_map, seq_states, level, *ring, stats};
    simdjson::dom::parser parser;

    const auto deadline = SteadyClock::now() + std::chrono::seconds(duration_sec);
    auto last_ping = SteadyClock::now();
    auto last_pong = SteadyClock::now();
    bool sent_initial_ping = false;

    std::string frag_buf;
    uint8_t frag_opcode = 0;
    constexpr size_t MAX_FRAME_LEN = 16u * 1024u * 1024u;
    bool running = true;

    while (running && SteadyClock::now() < deadline) {
        const auto now = SteadyClock::now();
        // Send initial PING after 1s on short captures so heartbeat is verified; then every 10s
        const bool due_initial = !sent_initial_ping && (now - t0) >= std::chrono::seconds(1);
        const bool due_periodic = (now - last_ping) >= std::chrono::seconds(10);
        if (due_initial || due_periodic) {
            if (!send_ws_text(ssl, fd, "PING")) break;
            last_ping = now;
            sent_initial_ping = true;
        }
        if (sent_initial_ping && (now - last_pong) >= std::chrono::seconds(30)) {
            std::fprintf(stderr, "WARN: WS PONG timeout (>30s), closing capture\n");
            break;
        }

        bool need_poll = (SSL_pending(ssl) == 0);
        if (need_poll) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int pr = ::poll(&pfd, 1, 50);
            if (pr < 0) break;
            if (pr == 0) continue;
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        }

        uint8_t rbuf[16384];
        int n = SSL_read(ssl, rbuf, sizeof(rbuf));
        if (n > 0) {
            rx_buf.insert(rx_buf.end(), rbuf, rbuf + n);
        } else {
            int err = SSL_get_error(ssl, n);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                continue;
            }
            break;
        }

        // Decode all complete RFC 6455 frames currently in rx_buf
        size_t pos = 0;
        while (rx_buf.size() - pos >= 2) {
            const uint8_t b0 = rx_buf[pos];
            const uint8_t b1 = rx_buf[pos + 1];
            const bool fin = (b0 & 0x80u) != 0;
            const uint8_t opcode = b0 & 0x0Fu;
            const bool masked = (b1 & 0x80u) != 0;
            uint64_t plen = b1 & 0x7Fu;
            size_t hdr_len = 2;

            if (plen == 126) {
                if (rx_buf.size() - pos < 4) break;
                plen = (static_cast<uint64_t>(rx_buf[pos + 2]) << 8) | rx_buf[pos + 3];
                hdr_len = 4;
            } else if (plen == 127) {
                if (rx_buf.size() - pos < 10) break;
                plen = 0;
                for (int k = 0; k < 8; ++k) {
                    plen = (plen << 8) | rx_buf[pos + 2 + k];
                }
                hdr_len = 10;
            }
            if (masked) hdr_len += 4;
            if (plen > MAX_FRAME_LEN) {
                std::fprintf(stderr, "ERROR: oversized WS frame (%llu bytes)\n",
                             static_cast<unsigned long long>(plen));
                running = false;
                break;
            }
            if (rx_buf.size() - pos < hdr_len + plen) break;

            const uint8_t* pdata = rx_buf.data() + pos + hdr_len;
            std::string payload;
            payload.resize(static_cast<size_t>(plen));
            if (masked) {
                const uint8_t* m = rx_buf.data() + pos + hdr_len - 4;
                for (size_t i = 0; i < plen; ++i) {
                    payload[i] = static_cast<char>(pdata[i] ^ m[i & 3u]);
                }
            } else if (plen > 0) {
                std::memcpy(payload.data(), pdata, static_cast<size_t>(plen));
            }
            pos += hdr_len + static_cast<size_t>(plen);

            if (opcode == 0x8u) {  // Close
                running = false;
                break;
            }
            if (opcode == 0x9u) {  // Ping -> Pong
                send_ws_frame(ssl, fd, 0xAu,
                              reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
                continue;
            }
            if (opcode == 0xAu) {  // Control Pong
                ++stats.pongs_received;
                last_pong = SteadyClock::now();
                continue;
            }

            if (opcode != 0x0u) {
                frag_opcode = opcode;
                frag_buf = std::move(payload);
            } else {
                frag_buf += payload;
            }
            if (!fin) continue;

            if (frag_opcode == 0x1u) {  // Text frame
                ++stats.frames_received;
                if (frag_buf == "PONG") {
                    ++stats.pongs_received;
                    last_pong = SteadyClock::now();
                } else if (!frag_buf.empty()) {
                    simdjson::dom::element doc;
                    auto err = parser.parse(frag_buf).get(doc);
                    if (err != simdjson::SUCCESS) {
                        ++stats.parse_errors;
                    } else if (doc.is_array()) {
                        simdjson::dom::array arr;
                        if (doc.get_array().get(arr) == simdjson::SUCCESS) {
                            for (simdjson::dom::element el : arr) {
                                simdjson::dom::object obj;
                                if (el.get_object().get(obj) == simdjson::SUCCESS) {
                                    decoder.handle_object(obj);
                                }
                            }
                        }
                    } else if (doc.is_object()) {
                        simdjson::dom::object obj;
                        if (doc.get_object().get(obj) == simdjson::SUCCESS) {
                            decoder.handle_object(obj);
                        }
                    }
                }
            }
            frag_buf.clear();
        }
        if (pos > 0) {
            rx_buf.erase(rx_buf.begin(), rx_buf.begin() + static_cast<std::ptrdiff_t>(pos));
        }
    }

    // Graceful WS close + TLS teardown
    uint8_t close_code[2] = {0x03u, 0xE8u};  // 1000 Normal Closure
    send_ws_frame(ssl, fd, 0x8u, close_code, 2);
    SSL_shutdown(ssl);
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    ::close(fd);

    // Drain SPSC ring cleanly and persist atomic CRC-32 shard
    producer_done.store(true, std::memory_order_release);
    consumer.join();

    if (!write_shard_atomic(out_shard_path, collected)) {
        std::fprintf(stderr, "ERROR: failed writing WS shard %s\n", out_shard_path.c_str());
        return false;
    }
    stats.events_written = collected.size();
    stats.elapsed_ms = std::chrono::duration<double, std::milli>(SteadyClock::now() - t0).count();
    return true;
}

}  // namespace pm::ingest
