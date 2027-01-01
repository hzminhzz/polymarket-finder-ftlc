#pragma once

#include "pm_types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pm::ingest {

struct TokenEntry {
    uint32_t token_idx = 0;
    std::string asset_id;
    std::string market_id;
    ProtocolVersion proto_ver = ProtocolVersion::V1_CTF;
    bool neg_risk = false;
};

struct IngestStats {
    uint64_t pages_or_batches = 0;
    uint64_t markets_seen = 0;
    uint64_t tokens_emitted = 0;
    uint64_t events_written = 0;
    uint64_t frames_received = 0;
    uint64_t pongs_received = 0;
    uint64_t ring_drops = 0;
    uint64_t parse_errors = 0;
    double elapsed_ms = 0.0;
};

bool save_token_dict(const std::string& path, const std::vector<TokenEntry>& tokens);
bool load_token_dict(const std::string& path, std::vector<TokenEntry>& out);
bool write_shard_atomic(const std::string& path, const std::vector<MarketEvent32>& events);

bool discover_gamma_markets(
    size_t max_markets,
    std::vector<TokenEntry>& out_tokens,
    IngestStats& stats);

bool snapshot_clob_books(
    const std::vector<TokenEntry>& tokens,
    const std::string& out_shard_path,
    IngestStats& stats);

bool capture_ws_market(
    const std::vector<TokenEntry>& tokens,
    const std::string& ws_host,
    const std::string& ws_path,
    WsLevel level,
    int duration_sec,
    const std::string& out_shard_path,
    IngestStats& stats);

}  // namespace pm::ingest
