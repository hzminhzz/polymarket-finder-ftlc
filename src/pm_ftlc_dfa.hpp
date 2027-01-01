#pragma once
// FTLC 0.6.1 compile-time DFA regex implementations (included only when compiling with ftlc-pm).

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

    if (re`(highest|lowest) temp|temperature|rainfall|precipitation|snowfall|hurricane|tornado|weather|celsius|fahrenheit|°[cf]`.search(sv))
        return 0; // WEATHER
    if (re`[^a-z](btc|bitcoin|eth|ethereum|sol|solana|xrp|doge|crypto|coinbase|binance|memecoin|fdv|airdrop|token)[^a-z]`.search(sv))
        return 3; // CRYPTO
    if (re`[^a-z](nba|nfl|nhl|mlb|ufc|epl|premier league|champions league|la liga|serie a|ncaa|f1|grand prix|super bowl|world cup|vs\.?)[^a-z]`.search(sv))
        return 2; // SPORTS
    if (re`[^a-z](fomc|fed|federal reserve|cpi|inflation|gdp|recession|unemployment|payroll|rate cut|rate hike|interest rate|bps)[^a-z]`.search(sv))
        return 4; // ECONOMICS
    if (re`[^a-z](s&p|nasdaq|dow jones|nvda|nvidia|tsla|tesla|aapl|apple|msft|amzn|googl|meta|earnings|ipo|stock|treasury|yield|oil|gold)[^a-z]`.search(sv))
        return 5; // FINANCE
    if (re`[^a-z](openai|chatgpt|claude|anthropic|gemini|gpt-|llm|spacex|starship|ai model|apple vision|tiktok|x\.com|elon musk)[^a-z]`.search(sv))
        return 6; // TECH
    if (re`[^a-z](trump|biden|harris|election|president|senate|congress|house of rep|governor|prime minister|tariff|nato|ceasefire|ukraine|israel|iran|china)[^a-z]`.search(sv))
        return 1; // POLITICS
    if (re`[^a-z](say|mention|tweet|speech|press conference|interview)[^a-z]`.search(sv))
        return 8; // MENTIONS
    if (re`[^a-z](oscar|grammy|emmy|box office|netflix|spotify|movie|album|billboard|gta|taylor swift|mrbeast)[^a-z]`.search(sv))
        return 7; // CULTURE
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
        if (auto m = re`in ([a-z .'-]+) on ([a-z]+ \d{1,2})`.search_groups(sv)) {
            char kbuf[256]; size_t k = 0;
            for (char c : m[1]) if (k < 200) kbuf[k++] = c;
            kbuf[k++] = '|';
            for (char c : m[2]) if (k < 254) kbuf[k++] = c;
            return fnv1a_sv(std::string_view(kbuf, k));
        }
    } else if (market_id == 3) {
        if (auto m = re`(bitcoin|btc|ethereum|eth|solana|sol|xrp|doge).*(on |by )([a-z]+ \d{1,2})`.search_groups(sv)) {
            char kbuf[256]; size_t k = 0;
            for (char c : m[1]) if (k < 200) kbuf[k++] = c;
            kbuf[k++] = '|';
            for (char c : m[3]) if (k < 254) kbuf[k++] = c;
            return fnv1a_sv(std::string_view(kbuf, k));
        }
    }
    return fnv1a_sv(sv);
}
