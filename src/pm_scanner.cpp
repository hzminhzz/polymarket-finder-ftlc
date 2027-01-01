#include "pm_ingest.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

void usage() {
    std::fprintf(stderr,
        "Usage:\n"
        "  pm_scanner discover --limit N --out tokens.tsv\n"
        "  pm_scanner snapshot --tokens tokens.tsv --out snap.bin\n"
        "  pm_scanner capture  --tokens tokens.tsv --duration SEC [--level 1|2|3] [--ws-host HOST] --out live.bin\n");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) { usage(); return 2; }
    const std::string cmd = argv[1];

    if (cmd == "discover") {
        size_t limit = 50;
        std::string out_path = "data/tokens.tsv";
        for (int i = 2; i < argc; ++i) {
            if (std::strcmp(argv[i], "--limit") == 0 && i + 1 < argc) limit = std::stoul(argv[++i]);
            else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        }
        std::vector<pm::ingest::TokenEntry> tokens;
        pm::ingest::IngestStats st{};
        if (!pm::ingest::discover_gamma_markets(limit, tokens, st)) return 1;
        if (!pm::ingest::save_token_dict(out_path, tokens)) {
            std::fprintf(stderr, "ERROR: failed to save %s\n", out_path.c_str());
            return 1;
        }
        std::printf("discover ok: pages=%llu markets=%llu tokens=%llu parse_err=%llu ms=%.1f out=%s\n",
                    (unsigned long long)st.pages_or_batches,
                    (unsigned long long)st.markets_seen,
                    (unsigned long long)st.tokens_emitted,
                    (unsigned long long)st.parse_errors,
                    st.elapsed_ms,
                    out_path.c_str());
        return 0;
    }

    if (cmd == "snapshot") {
        std::string tok_path = "data/tokens.tsv";
        std::string out_path = "data/snap.bin";
        for (int i = 2; i < argc; ++i) {
            if (std::strcmp(argv[i], "--tokens") == 0 && i + 1 < argc) tok_path = argv[++i];
            else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        }
        std::vector<pm::ingest::TokenEntry> tokens;
        if (!pm::ingest::load_token_dict(tok_path, tokens)) {
            std::fprintf(stderr, "ERROR: failed to load %s\n", tok_path.c_str());
            return 1;
        }
        pm::ingest::IngestStats st{};
        if (!pm::ingest::snapshot_clob_books(tokens, out_path, st)) return 1;
        std::printf("snapshot ok: batches=%llu events=%llu parse_err=%llu ms=%.1f out=%s\n",
                    (unsigned long long)st.pages_or_batches,
                    (unsigned long long)st.events_written,
                    (unsigned long long)st.parse_errors,
                    st.elapsed_ms,
                    out_path.c_str());
        return 0;
    }

    if (cmd == "capture") {
        std::string tok_path = "data/tokens.tsv";
        std::string out_path = "data/live.bin";
        std::string ws_host = "ws-subscriptions-clob.polymarket.com";
        std::string ws_path = "/ws/market";
        int duration = 5;
        int level_num = 2;
        for (int i = 2; i < argc; ++i) {
            if (std::strcmp(argv[i], "--tokens") == 0 && i + 1 < argc) tok_path = argv[++i];
            else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
            else if (std::strcmp(argv[i], "--ws-host") == 0 && i + 1 < argc) ws_host = argv[++i];
            else if (std::strcmp(argv[i], "--ws-path") == 0 && i + 1 < argc) ws_path = argv[++i];
            else if (std::strcmp(argv[i], "--duration") == 0 && i + 1 < argc) duration = std::atoi(argv[++i]);
            else if (std::strcmp(argv[i], "--level") == 0 && i + 1 < argc) level_num = std::atoi(argv[++i]);
        }
        if (level_num < 1 || level_num > 3) level_num = 2;
        std::vector<pm::ingest::TokenEntry> tokens;
        if (!pm::ingest::load_token_dict(tok_path, tokens)) {
            std::fprintf(stderr, "ERROR: failed to load %s\n", tok_path.c_str());
            return 1;
        }
        pm::ingest::IngestStats st{};
        if (!pm::ingest::capture_ws_market(
                tokens, ws_host, ws_path,
                static_cast<pm::WsLevel>(level_num), duration, out_path, st)) {
            return 1;
        }
        std::printf("capture ok: frames=%llu pongs=%llu events=%llu ring_drops=%llu parse_err=%llu ms=%.1f out=%s\n",
                    (unsigned long long)st.frames_received,
                    (unsigned long long)st.pongs_received,
                    (unsigned long long)st.events_written,
                    (unsigned long long)st.ring_drops,
                    (unsigned long long)st.parse_errors,
                    st.elapsed_ms,
                    out_path.c_str());
        return 0;
    }

    usage();
    return 2;
}
