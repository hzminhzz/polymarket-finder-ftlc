#include "plugin/plugin.h"
#include <cctype>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

namespace PmGate {

struct ExprParser {
    std::string_view s;
    size_t pos = 0;

    void skip() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r')) ++pos;
    }
    bool eat(char c) {
        skip();
        if (pos < s.size() && s[pos] == c) { ++pos; return true; }
        return false;
    }
    std::string ident() {
        skip();
        size_t st = pos;
        while (pos < s.size() && (std::isalnum(static_cast<unsigned char>(s[pos])) || s[pos] == '_')) ++pos;
        return std::string(s.substr(st, pos - st));
    }
    std::string number() {
        skip();
        size_t st = pos;
        if (pos < s.size() && (s[pos] == '-' || s[pos] == '+')) ++pos;
        bool dig = false;
        while (pos < s.size() && (std::isdigit(static_cast<unsigned char>(s[pos])) || s[pos] == '.')) {
            if (std::isdigit(static_cast<unsigned char>(s[pos]))) dig = true;
            ++pos;
        }
        return dig ? std::string(s.substr(st, pos - st)) : std::string{};
    }
    std::string parse() {
        auto e = expr();
        skip();
        if (e.empty() || pos != s.size()) return {};
        return e;
    }
    std::string expr() {
        auto lhs = term();
        if (lhs.empty()) return {};
        while (true) {
            skip();
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
                char op = s[pos++];
                auto rhs = term();
                if (rhs.empty()) return {};
                lhs = "(" + lhs + op + rhs + ")";
            } else break;
        }
        return lhs;
    }
    std::string term() {
        auto lhs = unary();
        if (lhs.empty()) return {};
        while (true) {
            skip();
            if (pos < s.size() && (s[pos] == '*' || s[pos] == '/')) {
                char op = s[pos++];
                auto rhs = unary();
                if (rhs.empty()) return {};
                if (op == '*') lhs = "(" + lhs + "*" + rhs + ")";
                else lhs = "((" + lhs + ")/(std::fabs(" + rhs + ")>1e-9?(" + rhs + "):1.0))";
            } else break;
        }
        return lhs;
    }
    std::string unary() {
        skip();
        if (eat('-')) {
            auto u = unary();
            return u.empty() ? std::string{} : "(-(" + u + "))";
        }
        if (eat('(')) {
            auto e = expr();
            if (e.empty() || !eat(')')) return {};
            return "(" + e + ")";
        }
        if (pos < s.size() && (std::isdigit(static_cast<unsigned char>(s[pos])) || s[pos] == '.')) {
            return number();
        }
        std::string id = ident();
        if (id.empty()) return {};
        if (eat('(')) {
            auto a = expr();
            if (a.empty()) return {};
            if (id == "clamp") {
                if (!eat(',')) return {};
                auto lo = expr();
                if (lo.empty() || !eat(',')) return {};
                auto hi = expr();
                if (hi.empty() || !eat(')')) return {};
                return "std::fmin(" + hi + ",std::fmax(" + lo + "," + a + "))";
            }
            if (id == "min" || id == "max") {
                if (!eat(',')) return {};
                auto b = expr();
                if (b.empty() || !eat(')')) return {};
                return (id == "min" ? "std::fmin(" : "std::fmax(") + a + "," + b + ")";
            }
            if (id == "sqrt" || id == "tanh" || id == "log1p" || id == "fabs") {
                if (!eat(')')) return {};
                if (id == "sqrt") return "std::sqrt(std::fmax(0.0," + a + "))";
                if (id == "log1p") return "std::log1p(std::fmax(0.0," + a + "))";
                return "std::" + id + "(" + a + ")";
            }
            return {};
        }
        // Closed whitelist of Polymarket wallet metrics
        if (id == "z" || id == "edge" || id == "roi" || id == "ex5_pct" || id == "core_pct" ||
            id == "hedge_pct" || id == "open_loss_pct" || id == "streak" || id == "events" ||
            id == "no_sell_pct" || id == "pnl") {
            return id;
        }
        return {};
    }
};

static std::string_view trim(std::string_view v) {
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t' || v.front() == '\r')) v.remove_prefix(1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r')) v.remove_suffix(1);
    return v;
}

void provide(const Ftl::Plugin::FileIn& in, Ftl::Plugin::Out& out) {
    std::string_view data = in.bytes;
    struct Row {
        std::string name;
        std::vector<std::string> nums; // 13 numeric parameters
        std::string formula_cpp;
    };
    std::vector<Row> rows;
    size_t at = 0;
    while (at < data.size()) {
        auto end = data.find('\n', at);
        if (end == data.npos) end = data.size();
        auto line = trim(data.substr(at, end - at));
        if (!line.empty() && line[0] != '#') {
            std::vector<std::string_view> parts;
            size_t p = 0;
            while (p <= line.size()) {
                auto bar = line.find('|', p);
                if (bar == line.npos) { parts.push_back(trim(line.substr(p))); break; }
                parts.push_back(trim(line.substr(p, bar - p)));
                p = bar + 1;
            }
            if (parts.size() != 15) {
                in.error(at, "pmgate expects 15 pipe-delimited fields: NAME|min_pnl|min_pv|max_buy_age|min_nosell|max_30d_mkts|min_events|min_roi|min_edge|min_z|min_core|max_hedge|max_open_loss|mut_excl|ALPHA_EXPR");
                return;
            }
            ExprParser ep{parts[14]};
            std::string expr = ep.parse();
            if (expr.empty()) {
                in.error(at, "invalid closed-alphabet pmgate alpha expression");
                return;
            }
            Row r;
            r.name = std::string(parts[0]);
            for (size_t i = 1; i <= 13; ++i) r.nums.push_back(std::string(parts[i]));
            r.formula_cpp = expr;
            rows.push_back(std::move(r));
        }
        at = end + 1;
    }

    std::string code;
    code += "namespace pmgate {\n";
    code += "struct MarketSpec {\n";
    code += "    const char* name;\n";
    code += "    double min_pnl, min_pv, max_buy_age_d, min_nosell_pct;\n";
    code += "    int max_30d_mkts, min_events;\n";
    code += "    double min_roi, min_edge, min_z, min_core_pct, max_hedge_pct, max_open_loss_pct;\n";
    code += "    bool mutually_exclusive;\n";
    code += "};\n";
    code += "inline constexpr int MARKET_COUNT = " + std::to_string(rows.size()) + ";\n";
    code += "inline constexpr MarketSpec SPECS[MARKET_COUNT] = {\n";
    for (const auto& r : rows) {
        code += "    {\"" + r.name + "\", " + r.nums[0] + ", " + r.nums[1] + ", " + r.nums[2] + ", " + r.nums[3] + ", "
              + r.nums[4] + ", " + r.nums[5] + ", " + r.nums[6] + ", " + r.nums[7] + ", " + r.nums[8] + ", "
              + r.nums[9] + ", " + r.nums[10] + ", " + r.nums[11] + ", " + (r.nums[12] == "1" ? "true" : "false") + "},\n";
    }
    code += "};\n";
    code += "inline int market_id_from_name(std::string_view nm) noexcept {\n";
    for (size_t i = 0; i < rows.size(); ++i) {
        code += "    if (nm == \"" + rows[i].name + "\") return " + std::to_string(i) + ";\n";
    }
    code += "    return 0;\n}\n";
    code += "inline double eval_alpha_score(int mid, double z, double edge, double roi, double ex5_pct, double core_pct, "
            "double hedge_pct, double open_loss_pct, double streak, double events, double no_sell_pct, double pnl) noexcept {\n";
    code += "    (void)z;(void)edge;(void)roi;(void)ex5_pct;(void)core_pct;(void)hedge_pct;(void)open_loss_pct;(void)streak;(void)events;(void)no_sell_pct;(void)pnl;\n    double _s = 0.0;\n    switch (mid) {\n";
    for (size_t i = 0; i < rows.size(); ++i) {
        code += "        case " + std::to_string(i) + ": _s = " + rows[i].formula_cpp + "; break;\n";
    }
    code += "        default: _s = 0.0; break;\n    }\n";
    code += "    return std::isfinite(_s) ? std::fmin(100.0, std::fmax(0.0, _s)) : 0.0;\n}\n";
    code += "} // namespace pmgate\n";
    out.code(code, 0);
}

} // namespace PmGate

FTLC_PLUGIN({.name="pmgate", .providers={".pmgate"}, .provide=PmGate::provide});
