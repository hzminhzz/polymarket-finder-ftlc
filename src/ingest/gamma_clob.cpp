#include "pm_ingest.hpp"
#include "simdjson.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace pm::ingest {

namespace {

size_t curl_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    const size_t total = size * nmemb;
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, total);
    return total;
}

bool http_request(
    CURL* curl,
    const std::string& url,
    const std::string* post_json,
    std::string& resp_body,
    long& http_code) {
    resp_body.clear();
    http_code = 0;
    curl_easy_reset(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "pm-scanner/0.1");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_body);

    struct curl_slist* hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Accept: application/json");
    if (post_json != nullptr) {
        hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_json->c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(post_json->size()));
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);

    const CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(hdrs);
    return rc == CURLE_OK && http_code >= 200 && http_code < 300;
}

uint64_t now_utc_ns() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

bool is_decimal_id(std::string_view s) noexcept {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

}  // namespace

bool save_token_dict(const std::string& path, const std::vector<TokenEntry>& tokens) {
    const std::string tmp = path + ".tmp." + std::to_string(::getpid());
    int fd = ::open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (fd < 0) return false;
    std::string buf;
    buf.reserve(tokens.size() * 96);
    buf += "token_idx\tasset_id\tmarket_id\tproto_ver\tneg_risk\n";
    for (const auto& t : tokens) {
        buf += std::to_string(t.token_idx);
        buf.push_back('\t');
        buf += t.asset_id;
        buf.push_back('\t');
        buf += t.market_id;
        buf.push_back('\t');
        buf += std::to_string(static_cast<unsigned>(t.proto_ver));
        buf.push_back('\t');
        buf += (t.neg_risk ? "1\n" : "0\n");
    }
    const ssize_t w = ::write(fd, buf.data(), buf.size());
    const bool ok = (w == static_cast<ssize_t>(buf.size())) && (::fsync(fd) == 0);
    ::close(fd);
    if (!ok) {
        ::unlink(tmp.c_str());
        return false;
    }
    return ::rename(tmp.c_str(), path.c_str()) == 0;
}

bool load_token_dict(const std::string& path, std::vector<TokenEntry>& out) {
    out.clear();
    std::ifstream ifs(path);
    if (!ifs.is_open()) return false;
    std::string line;
    if (!std::getline(ifs, line)) return false;  // header
    while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        std::istringstream iss(line);
        std::string idx_s, aid, mid, ver_s, nr_s;
        if (!std::getline(iss, idx_s, '\t')) continue;
        if (!std::getline(iss, aid, '\t')) continue;
        if (!std::getline(iss, mid, '\t')) continue;
        if (!std::getline(iss, ver_s, '\t')) continue;
        if (!std::getline(iss, nr_s, '\t')) continue;
        TokenEntry e;
        e.token_idx = static_cast<uint32_t>(std::stoul(idx_s));
        e.asset_id = std::move(aid);
        e.market_id = std::move(mid);
        e.proto_ver = static_cast<ProtocolVersion>(std::stoul(ver_s));
        e.neg_risk = (nr_s == "1");
        out.push_back(std::move(e));
    }
    return !out.empty();
}

bool write_shard_atomic(const std::string& path, const std::vector<MarketEvent32>& events) {
    const std::string tmp = path + ".tmp." + std::to_string(::getpid());
    int fd = ::open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (fd < 0) return false;

    ShardHeader64 hdr{};
    hdr.magic = SHARD_MAGIC;
    hdr.version = SHARD_VERSION;
    hdr.record_count = events.size();
    hdr.created_ns = now_utc_ns();
    hdr.record_size = sizeof(MarketEvent32);
    hdr.payload_crc32 = crc32_update(0u, events.data(), events.size() * sizeof(MarketEvent32));

    const auto write_all = [fd](const void* p, size_t n) -> bool {
        const auto* b = static_cast<const uint8_t*>(p);
        size_t off = 0;
        while (off < n) {
            const ssize_t w = ::write(fd, b + off, n - off);
            if (w <= 0) return false;
            off += static_cast<size_t>(w);
        }
        return true;
    };

    const bool ok = write_all(&hdr, sizeof(hdr)) &&
                    write_all(events.data(), events.size() * sizeof(MarketEvent32)) &&
                    (::fsync(fd) == 0);
    ::close(fd);
    if (!ok) {
        ::unlink(tmp.c_str());
        return false;
    }
    return ::rename(tmp.c_str(), path.c_str()) == 0;
}

bool discover_gamma_markets(
    size_t max_markets,
    std::vector<TokenEntry>& out_tokens,
    IngestStats& stats) {
    const auto t0 = std::chrono::steady_clock::now();
    out_tokens.clear();
    stats = IngestStats{};

    CURL* curl = curl_easy_init();
    if (!curl) return false;

    simdjson::dom::parser parser;
    simdjson::dom::parser inner_parser;
    std::string cursor;
    std::string body;
    long http_code = 0;
    size_t markets_collected = 0;

    while (markets_collected < max_markets) {
        const size_t page_lim = std::min<size_t>(100, max_markets - markets_collected);
        std::string url = "https://gamma-api.polymarket.com/markets/keyset?closed=false&active=true&limit=" +
                          std::to_string(page_lim);
        if (!cursor.empty()) {
            char* esc = curl_easy_escape(curl, cursor.c_str(), static_cast<int>(cursor.size()));
            if (esc) {
                url += "&after_cursor=";
                url += esc;
                curl_free(esc);
            }
        }

        if (!http_request(curl, url, nullptr, body, http_code)) {
            std::fprintf(stderr, "ERROR: Gamma keyset HTTP failed (code=%ld)\n", http_code);
            curl_easy_cleanup(curl);
            return false;
        }
        ++stats.pages_or_batches;

        simdjson::dom::element root;
        if (parser.parse(body).get(root) != simdjson::SUCCESS) {
            ++stats.parse_errors;
            curl_easy_cleanup(curl);
            return false;
        }

        simdjson::dom::array mkts;
        if (root["markets"].get_array().get(mkts) != simdjson::SUCCESS) {
            break;
        }

        size_t page_count = 0;
        for (simdjson::dom::element m : mkts) {
            ++page_count;
            ++stats.markets_seen;
            ++markets_collected;

            std::string_view mid_sv, ver_sv;
            if (m["id"].get_string().get(mid_sv) != simdjson::SUCCESS) continue;
            if (m["version"].get_string().get(ver_sv) != simdjson::SUCCESS) continue;

            bool neg_risk = false;
            if (m["negRisk"].get_bool().get(neg_risk) != simdjson::SUCCESS) neg_risk = false;

            if (ver_sv == "v2") {
                simdjson::dom::array pids;
                if (m["positionIds"].get_array().get(pids) == simdjson::SUCCESS) {
                    for (simdjson::dom::element pid_el : pids) {
                        std::string_view pid_sv;
                        if (pid_el.get_string().get(pid_sv) == simdjson::SUCCESS && is_decimal_id(pid_sv)) {
                            out_tokens.push_back({
                                static_cast<uint32_t>(out_tokens.size()),
                                std::string(pid_sv),
                                std::string(mid_sv),
                                ProtocolVersion::V3_POS_PUSD,
                                neg_risk,
                            });
                            ++stats.tokens_emitted;
                        }
                    }
                }
            } else if (ver_sv == "v1") {
                std::string_view cids_json;
                if (m["clobTokenIds"].get_string().get(cids_json) == simdjson::SUCCESS) {
                    simdjson::dom::element inner;
                    if (inner_parser.parse(cids_json).get(inner) == simdjson::SUCCESS) {
                        simdjson::dom::array arr;
                        if (inner.get_array().get(arr) == simdjson::SUCCESS) {
                            for (simdjson::dom::element cid_el : arr) {
                                std::string_view cid_sv;
                                if (cid_el.get_string().get(cid_sv) == simdjson::SUCCESS && is_decimal_id(cid_sv)) {
                                    out_tokens.push_back({
                                        static_cast<uint32_t>(out_tokens.size()),
                                        std::string(cid_sv),
                                        std::string(mid_sv),
                                        ProtocolVersion::V1_CTF,
                                        neg_risk,
                                    });
                                    ++stats.tokens_emitted;
                                }
                            }
                        }
                    }
                }
            }
            if (markets_collected >= max_markets) break;
        }

        std::string_view next_cur;
        if (page_count == 0 || root["next_cursor"].get_string().get(next_cur) != simdjson::SUCCESS || next_cur.empty()) {
            break;
        }
        cursor.assign(next_cur);
    }

    curl_easy_cleanup(curl);
    stats.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return true;
}

bool snapshot_clob_books(
    const std::vector<TokenEntry>& tokens,
    const std::string& out_shard_path,
    IngestStats& stats) {
    const auto t0 = std::chrono::steady_clock::now();
    stats = IngestStats{};
    if (tokens.empty()) return false;

    std::unordered_map<std::string_view, const TokenEntry*> by_asset;
    by_asset.reserve(tokens.size() * 2);
    for (const auto& t : tokens) by_asset.emplace(t.asset_id, &t);

    CURL* curl = curl_easy_init();
    if (!curl) return false;

    simdjson::dom::parser parser;
    std::vector<MarketEvent32> events;
    events.reserve(tokens.size() * 16);

    constexpr size_t BATCH_SIZE = 100;
    std::string body;
    long http_code = 0;

    for (size_t off = 0; off < tokens.size(); off += BATCH_SIZE) {
        const size_t end = std::min(tokens.size(), off + BATCH_SIZE);
        std::string req = "[";
        req.reserve((end - off) * 96);
        for (size_t i = off; i < end; ++i) {
            if (i > off) req.push_back(',');
            req += "{\"token_id\":\"";
            req += tokens[i].asset_id;
            req += "\"}";
        }
        req.push_back(']');

        if (!http_request(curl, "https://clob.polymarket.com/books", &req, body, http_code)) {
            std::fprintf(stderr, "ERROR: CLOB POST /books failed (code=%ld)\n", http_code);
            curl_easy_cleanup(curl);
            return false;
        }
        ++stats.pages_or_batches;

        simdjson::dom::element root;
        if (parser.parse(body).get(root) != simdjson::SUCCESS) {
            ++stats.parse_errors;
            continue;
        }
        simdjson::dom::array books;
        if (root.get_array().get(books) != simdjson::SUCCESS) continue;

        for (simdjson::dom::element b : books) {
            std::string_view aid_sv;
            if (b["asset_id"].get_string().get(aid_sv) != simdjson::SUCCESS) continue;
            auto it = by_asset.find(aid_sv);
            if (it == by_asset.end()) continue;
            const TokenEntry* te = it->second;

            uint64_t ts_ns = now_utc_ns();
            std::string_view ts_sv;
            if (b["timestamp"].get_string().get(ts_sv) == simdjson::SUCCESS) {
                int64_t ms_val = 0;
                if (parse_fixed_micro(ts_sv, ms_val) && ms_val > 0) {
                    ts_ns = static_cast<uint64_t>(ms_val / PRICE_SCALE) * 1'000'000ULL;
                }
            }

            const auto emit_side = [&](const char* key, uint8_t side) {
                simdjson::dom::array levels;
                if (b[key].get_array().get(levels) != simdjson::SUCCESS) return;
                for (simdjson::dom::element lv : levels) {
                    std::string_view px_s, sz_s;
                    if (lv["price"].get_string().get(px_s) != simdjson::SUCCESS) continue;
                    if (lv["size"].get_string().get(sz_s) != simdjson::SUCCESS) continue;
                    int64_t px_m = 0, sz_m = 0;
                    if (!parse_fixed_micro(px_s, px_m) || !parse_fixed_micro(sz_s, sz_m)) {
                        ++stats.parse_errors;
                        continue;
                    }
                    if (px_m < 0 || px_m > PRICE_SCALE || sz_m < 0) continue;
                    events.push_back({
                        ts_ns,
                        sz_m,
                        te->token_idx,
                        0u,
                        static_cast<int32_t>(px_m),
                        0u,
                        pack_meta(EventType::BOOK, side, te->proto_ver),
                        pack_flags(true, te->neg_risk, false, false, WsLevel::L2_BOOK),
                    });
                }
            };
            emit_side("bids", 1);
            emit_side("asks", 2);
        }
    }

    curl_easy_cleanup(curl);
    if (!write_shard_atomic(out_shard_path, events)) return false;
    stats.events_written = events.size();
    stats.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return true;
}

}  // namespace pm::ingest
