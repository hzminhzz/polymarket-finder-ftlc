# Headless wrapper to run brother's exact Python v9.3.2 Polymarket Pro Wallet Finder
# without modifying a single formula of LedgerBuilder, WalletEvaluator, or WalletFinderEngine.
from __future__ import annotations
import gc, json, math, os, re, sqlite3, sys, tempfile, threading, time, types, zlib
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timedelta, timezone
from statistics import NormalDist
from typing import Any, Callable
import numpy as np
import pandas as pd
import requests
from requests.adapters import HTTPAdapter

# Stub streamlit so the exact v9.3.2 module loads cleanly headlessly
st_stub = types.ModuleType("streamlit")
st_stub.set_page_config = lambda **kw: None
st_stub.cache_resource = lambda fn: fn
sys.modules["streamlit"] = st_stub

BASE_V2_URL = "https://data-api.polymarket.com/v2"
LEADERBOARD_URL = f"{BASE_V2_URL}/leaderboard"
POSITIONS_URL = f"{BASE_V2_URL}/positions"
ACTIVITY_URL = f"{BASE_V2_URL}/activity"
SETTLED_STATUSES = ("CLOSED", "REDEEMABLE", "REDEEMABLE_LOST", "MERGEABLE")
STATUS_PRIORITY = {"CLOSED": 5, "REDEEMABLE_LOST": 4, "REDEEMABLE": 3, "MERGEABLE": 2, "OPEN": 1}
CURSOR_ANCHORS = ("user", "status", "category", "time_period", "order_by", "sort_by", "sort_direction", "type", "side", "start")
CACHE_TTL_SEC = 12 * 3600
CACHE_MAX_ROWS = 6000
DEFAULT_WORKERS = 16
HEDGE_MIN_USDC = 10.0
EULER_GAMMA = 0.5772156649015329
VN_TZ = timezone(timedelta(hours=7))
EVM_ADDR_RE = re.compile(r"^0x[a-fA-F0-9]{40}$")
CTRL_RE = re.compile(r"[\x00-\x1f\x7f]+|```|</?[a-zA-Z_][a-zA-Z0-9_-]*[^>]*>")
EVENT_SLUG_DATE_RE = re.compile(
    r"^(.+-on-(?:january|february|march|april|may|june|july|august|september|october|november|december)-\d{1,2}(?:-\d{4})?)(?:-.*)?$",
    re.IGNORECASE,
)

UNIFIED_PRESET: dict[str, Any] = {
    "min_net_pnl": 1000.0, "min_pv_pct": 3.0,
    "max_inactive_days": 7.0, "quick_no_sell_pct": 60.0,
    "min_markets": 100, "max_markets_30d": 600, "max_markets_window": 5000, "max_act_pages": 8,
    "min_events": 25, "min_act_matched": 25, "min_hold_hours": 3.0, "live_cutoff_hours": 1.5, "max_live_cap_pct": 20.0,
    "min_zero_sell_pct": 80.0, "min_hold_redeem": 80.0,
    "min_true_roi": 5.0, "min_cap_edge": 2.5, "min_event_z": 2.0,
    "min_core_band": 80.0, "max_high_fav": 15.0, "max_hedged_pct": 10.0, "require_ex_top5": True, "max_open_loss_ratio": 0.35,
}

def sf(val: Any, default: float = 0.0) -> float:
    try:
        if val is None or isinstance(val, (dict, list, bool)): return default
        f = float(val)
        return default if (math.isnan(f) or math.isinf(f)) else f
    except (ValueError, TypeError): return default

def fmt_signed_usd(val: float) -> str:
    if abs(val) < 0.5: return "$0"
    return f"+${val:,.0f}" if val > 0 else f"-${abs(val):,.0f}"

def clean_text(val: Any, max_len: int = 48) -> str:
    s = re.sub(r"\s+", " ", CTRL_RE.sub(" ", str(val or ""))).strip()
    return (s[: max_len - 1].rstrip() + "…") if len(s) > max_len else s

def normalize_event_slug(slug: str) -> str:
    s = str(slug or "").strip().lower()
    if not s: return ""
    m = EVENT_SLUG_DATE_RE.match(s)
    return m.group(1) if m else s

def to_epoch(val: Any) -> float | None:
    if val is None or val == "" or isinstance(val, bool): return None
    f = sf(val, -1.0)
    if f > 0: return f / 1000.0 if f > 1e11 else f
    s = str(val).strip()
    try: return datetime.fromisoformat(s.replace("Z", "+00:00")).timestamp()
    except ValueError:
        dt = pd.to_datetime(s, utc=True, errors="coerce")
        return None if pd.isna(dt) else float(dt.timestamp())

def to_epoch_series(series: pd.Series) -> pd.Series:
    if series.empty: return pd.Series(dtype="float64", index=series.index)
    num = pd.to_numeric(series, errors="coerce").where(lambda x: x > 0, np.nan)
    out = pd.Series(np.where(num > 1e11, num / 1000.0, num), index=series.index, dtype="float64")
    need = out.isna() & series.notna() & (series.astype(str).str.strip() != "")
    if need.any():
        dt = pd.to_datetime(series[need], format="mixed", utc=True, errors="coerce")
        ok = dt.notna()
        if ok.any():
            out.loc[dt[ok].index] = ((dt[ok] - pd.Timestamp("1970-01-01", tz="UTC")).dt.total_seconds().to_numpy("float64"))
    return out

def slim_pos(p: dict[str, Any], status_hint: str) -> dict[str, Any]:
    return {
        "status": p.get("status") or status_hint,
        "condition_id": p.get("condition_id") or p.get("conditionId") or "",
        "token_id": p.get("token_id") or p.get("asset") or p.get("asset_id") or "",
        "event_id": p.get("event_id") or p.get("eventId") or "",
        "event_slug": p.get("event_slug") or p.get("eventSlug") or p.get("slug") or "",
        "outcome": p.get("outcome") or p.get("side") or "",
        "avg_price": p.get("avg_price") if p.get("avg_price") is not None else p.get("avgPrice"),
        "total_size": p.get("total_size") if p.get("total_size") is not None else (p.get("size") if p.get("size") is not None else p.get("current_size")),
        "entry_cost_usdc": p.get("entry_cost_usdc") if p.get("entry_cost_usdc") is not None else p.get("initial_value"),
        "total_cost_usdc": p.get("total_cost_usdc"),
        "realized_pnl": p.get("realized_pnl"),
        "unrealized_pnl": p.get("unrealized_pnl"),
        "current_value": p.get("current_value"),
        "first_entry_at": p.get("first_entry_at") or p.get("created_at"),
        "last_event_at": p.get("last_event_at") or p.get("updated_at") or p.get("timestamp"),
    }

def slim_act(a: dict[str, Any]) -> dict[str, Any]:
    return {
        "type": a.get("type") or a.get("activity_type") or "TRADE",
        "side": a.get("side") or "",
        "token_id": a.get("token_id") or a.get("asset") or a.get("asset_id") or "",
        "condition_id": a.get("condition_id") or a.get("conditionId") or "",
        "usdc_size": a.get("usdc_size") if a.get("usdc_size") is not None else (a.get("amount_usdc") if a.get("amount_usdc") is not None else a.get("amount")),
        "price": a.get("price"), "size": a.get("size"),
        "timestamp": a.get("timestamp") or a.get("created_at"),
    }

def count_unique_markets_30d(rows: list[dict[str, Any]], now_ts: float) -> int:
    cut_30d = now_ts - 30.0 * 86400.0
    seen: set[str] = set()
    for p in rows:
        if str(p.get("status") or "").upper() == "OPEN": continue
        ts = to_epoch(p.get("last_event_at") or p.get("updated_at") or p.get("timestamp"))
        if ts is not None and ts >= cut_30d:
            cid = str(p.get("condition_id") or "").strip()
            tk = str(p.get("token_id") or "").strip()
            if cid: seen.add(f"cid:{cid}")
            elif tk: seen.add(f"tk:{tk}")
    return len(seen)

class DiskCache:
    def __init__(self, db_path: str) -> None:
        self.db_path = db_path
        self._lock = threading.Lock()
        with self._connect() as conn:
            conn.execute("PRAGMA journal_mode=WAL")
            conn.execute("CREATE TABLE IF NOT EXISTS api_cache (cache_key TEXT PRIMARY KEY, updated_at REAL NOT NULL, payload BLOB NOT NULL)")
    def _connect(self): return sqlite3.connect(self.db_path, timeout=20, check_same_thread=False)
    def get(self, key: str):
        with self._lock:
            with self._connect() as conn:
                row = conn.execute("SELECT updated_at, payload FROM api_cache WHERE cache_key=?", (key,)).fetchone()
        if not row or (time.time() - float(row[0]) > CACHE_TTL_SEC): return None
        return json.loads(zlib.decompress(row[1]).decode("utf-8"))
    def set_many(self, items):
        if not items: return
        now = time.time()
        rows = [(k, now, zlib.compress(json.dumps(v, separators=(",", ":")).encode("utf-8"), level=4)) for k, v in items]
        with self._lock:
            with self._connect() as conn:
                conn.executemany("INSERT OR REPLACE INTO api_cache (cache_key, updated_at, payload) VALUES (?, ?, ?)", rows)

class PolymarketV2Client:
    def __init__(self, pool_size: int = 24) -> None:
        self.pool_size = pool_size
        self._tls = threading.local()
        self._lock = threading.Lock()
        self._sessions: list[requests.Session] = []
        self._cooldown_until = 0.0
        self.rate_429_count = 0
    def _get_session(self):
        sess = getattr(self._tls, "session", None)
        if sess is None:
            sess = requests.Session()
            sess.mount("https://", HTTPAdapter(pool_connections=self.pool_size, pool_maxsize=self.pool_size))
            sess.headers.update({"Accept": "application/json", "User-Agent": "Polymarket-Wallet-Finder/9.3.2"})
            self._tls.session = sess
            with self._lock: self._sessions.append(sess)
        return sess
    def close(self):
        for s in self._sessions:
            try: s.close()
            except Exception: pass
    def fetch_json(self, url: str, params: dict[str, Any], attempts: int = 3):
        sess = self._get_session()
        for i in range(attempts):
            wait = self._cooldown_until - time.monotonic()
            if wait > 0: time.sleep(min(wait, 4.0))
            try: r = sess.get(url, params=params, timeout=(8.0, 18.0))
            except requests.RequestException:
                time.sleep(0.35 * (i + 1)); continue
            if r.status_code == 200:
                try: return r.json()
                except ValueError: return None
            if r.status_code == 429:
                backoff = min(6.0, sf(r.headers.get("Retry-After"), 1.0 * (i + 1)))
                with self._lock:
                    self.rate_429_count += 1
                    self._cooldown_until = max(self._cooldown_until, time.monotonic() + min(2.0, backoff * 0.6))
                time.sleep(backoff)
            elif r.status_code >= 500: time.sleep(0.45 * (i + 1))
            else: return None
        return None
    def fetch_cursor(self, endpoint, base_params, max_pages=10, stop_ts=None, ts_keys=("last_event_at","timestamp","updated_at","created_at"), start_cursor=None, min_pnl_stop=None, row_transform=None):
        clean = {k: v for k, v in base_params.items() if v is not None}
        anchors = {k: clean[k] for k in CURSOR_ANCHORS if k in clean}
        params = {**anchors, "cursor": start_cursor} if start_cursor else dict(clean)
        rows, seen_cursors = [], ({start_cursor} if start_cursor else set())
        has_more, nxt, stopped = False, None, False
        for _ in range(max(1, max_pages)):
            payload = self.fetch_json(endpoint, params)
            if payload is None: break
            batch = payload if isinstance(payload, list) else (payload.get("data") or payload.get("results") or payload.get("leaderboard") or [])
            pag = payload.get("pagination") or {} if isinstance(payload, dict) else {}
            nxt = pag.get("next_cursor") or (payload.get("next_cursor") if isinstance(payload, dict) else None)
            has_more = bool(pag.get("has_more", bool(nxt)))
            if not batch: return rows, False, nxt
            for r in batch:
                if stop_ts is not None:
                    t = next((x for k in ts_keys if (x := to_epoch(r.get(k))) is not None), None)
                    if t is not None and t < stop_ts: stopped = True; continue
                rows.append(row_transform(r) if row_transform is not None else r)
            if min_pnl_stop is not None and sf(batch[-1].get("pnl") or batch[-1].get("total_pnl")) < min_pnl_stop: stopped = True
            if stopped or not has_more or not nxt or nxt in seen_cursors: break
            seen_cursors.add(nxt)
            params = {**anchors, "cursor": nxt}
        return rows, (has_more and not stopped), nxt
    @staticmethod
    def extract_wallet(item):
        for k in ("user_id","proxy_wallet","proxyWallet","user_address","user","wallet","address","trader"):
            val = str(item.get(k) or "").strip().lower()
            if EVM_ADDR_RE.match(val): return val
        return ""
    def fetch_leaderboard(self, cat_code, rng_code, order_by, top_n, include_vol_merge, min_pnl_stop, workers):
        periods = ["MONTH", "ALL"] if rng_code == "CROSS_MA" else [rng_code.upper()]
        orders = ["PNL", "VOL"] if include_vol_merge else [order_by.upper()]
        slices = [(p, o) for p in periods for o in orders]
        per_n = min(1000, math.ceil(top_n * (1.5 if len(slices) == 1 else 0.85)))
        def _pull(sl):
            p_code, o_code = sl
            rows, _, _ = self.fetch_cursor(LEADERBOARD_URL, {"category": cat_code, "time_period": p_code, "order_by": o_code, "limit": min(500, max(50, per_n))}, max_pages=math.ceil(per_n/500), min_pnl_stop=min_pnl_stop if o_code=="PNL" else None)
            return rows[:per_n]
        wmap = {}
        with ThreadPoolExecutor(max_workers=min(workers, max(1, len(slices)))) as ex:
            for rows in ex.map(_pull, slices):
                for idx, r in enumerate(rows, 1):
                    w = self.extract_wallet(r)
                    if not w: continue
                    pnl = sf(r.get("pnl") or r.get("total_pnl"))
                    vol = sf(r.get("vol") or r.get("volume") or r.get("total_volume"))
                    pv = round(pnl / vol * 100.0, 2) if vol > 0 else 0.0
                    rank = int(sf(r.get("rank"), idx))
                    nm = clean_text(r.get("user_name") or r.get("userName") or r.get("name") or r.get("pseudonym") or "", 48) or f"{w[:6]}...{w[-4:]}"
                    if w not in wmap or pnl > wmap[w]["pnl_usdc"]:
                        wmap[w] = {"rank": min(rank, wmap[w]["rank"]) if w in wmap else rank, "user_name": nm, "wallet": w, "pnl_usdc": round(pnl, 2), "ui_vol_usdc": round(vol, 2), "pnl_to_ui_vol_pct": pv}
                    else: wmap[w]["rank"] = min(rank, wmap[w]["rank"])
        return pd.DataFrame(sorted(wmap.values(), key=lambda x: (x["rank"], -x["pnl_usdc"]))) if wmap else pd.DataFrame()
    def fetch_positions(self, wallet, status, max_pages, stop_ts=None, start_cursor=None):
        params = {"user": wallet, "status": status, "limit": 500}
        if status == "CLOSED": params.update({"sort_by": "TIMESTAMP", "sort_direction": "DESC"})
        return self.fetch_cursor(POSITIONS_URL, params, max_pages=max_pages, stop_ts=stop_ts if status=="CLOSED" else None, start_cursor=start_cursor, row_transform=lambda r: slim_pos(r, status))

class LedgerBuilder:
    @staticmethod
    def _col(df, names, default=None):
        return next((df[n] for n in names if n in df.columns), pd.Series([default]*len(df), index=df.index))
    @classmethod
    def build(cls, raw_pos, raw_act, sells_complete=True, window_days=0, now_ts=None):
        if not raw_pos: return pd.DataFrame()
        df = pd.DataFrame(raw_pos)
        df["status"] = cls._col(df, ("status", "_q"), "CLOSED").astype(str).str.upper()
        for dst, ks in (("condition_id", ("condition_id","conditionId")), ("token_id", ("token_id","asset","asset_id")), ("event_id", ("event_id","eventId")), ("event_slug", ("event_slug","eventSlug","slug")), ("outcome", ("outcome","side"))):
            df[dst] = cls._col(df, ks, "").astype(str).str.strip()
        df["outcome_norm"] = df["outcome"].str.lower()
        df["_prio"] = df["status"].map(STATUS_PRIORITY).fillna(0).astype(int)
        df["_dedup_key"] = np.where(df["token_id"] != "", "tk:" + df["token_id"], "co:" + df["condition_id"] + "|" + df["outcome_norm"])
        df = df.sort_values("_prio", ascending=False, kind="stable").drop_duplicates("_dedup_key", keep="first").drop(columns=["_prio","_dedup_key"]).reset_index(drop=True)
        df["avg_price"] = pd.to_numeric(cls._col(df, ("avg_price","avgPrice")), errors="coerce").fillna(0.0)
        df["total_size"] = pd.to_numeric(cls._col(df, ("total_size","size","current_size")), errors="coerce").fillna(0.0)
        ec = pd.to_numeric(cls._col(df, ("entry_cost_usdc","initial_value")), errors="coerce").fillna(0.0)
        tc = pd.to_numeric(cls._col(df, ("total_cost_usdc",)), errors="coerce").fillna(0.0)
        rpnl = pd.to_numeric(cls._col(df, ("realized_pnl",)), errors="coerce").fillna(0.0)
        cv = pd.to_numeric(cls._col(df, ("current_value",)), errors="coerce").fillna(0.0)
        upnl_raw = pd.to_numeric(cls._col(df, ("unrealized_pnl",)), errors="coerce")
        upnl = upnl_raw.fillna(pd.Series(np.where(df["status"] == "OPEN", cv - ec, 0.0), index=df.index)).fillna(0.0)
        df["total_pnl"] = rpnl + upnl
        df["pos_first_ts"] = to_epoch_series(cls._col(df, ("first_entry_at","created_at")))
        df["pos_last_ts"] = to_epoch_series(cls._col(df, ("last_event_at","updated_at","timestamp")))
        for c, v in (("act_buy",0.0),("buy_cnt",0),("sell_cnt",0),("split_merge_cnt",0),("first_buy_ts",np.nan),("last_exit_ts",np.nan)): df[c] = v
        if raw_act:
            a = pd.DataFrame(raw_act)
            a["tp"] = cls._col(a, ("type","activity_type"), "TRADE").astype(str).str.upper()
            a["sd"] = cls._col(a, ("side",), "").astype(str).str.upper()
            a["tk"] = cls._col(a, ("token_id","asset","asset_id"), "").astype(str).str.strip()
            a["cid"] = cls._col(a, ("condition_id","conditionId"), "").astype(str).str.strip()
            u = pd.to_numeric(cls._col(a, ("usdc_size","amount_usdc","amount")), errors="coerce").fillna(0.0)
            a["u"] = np.where(u > 0, u, pd.to_numeric(cls._col(a, ("price",)), errors="coerce").fillna(0.0) * pd.to_numeric(cls._col(a, ("size",)), errors="coerce").fillna(0.0))
            a["ts"] = to_epoch_series(cls._col(a, ("timestamp","created_at")))
            for sd, cols, agg in (("BUY", ["act_buy","buy_cnt","first_buy_ts"], dict(act_buy=("u","sum"), buy_cnt=("u","count"), first_buy_ts=("ts","min"))), ("SELL", ["sell_cnt","last_exit_ts"], dict(sell_cnt=("u","count"), last_exit_ts=("ts","max")))):
                sub = a[(a["tp"]=="TRADE") & (a["sd"]==sd) & (a["tk"]!="")]
                if not sub.empty:
                    df = df.drop(columns=cols).merge(sub.groupby("tk", as_index=False).agg(**agg), left_on="token_id", right_on="tk", how="left").drop(columns=["tk"])
            sm = a[a["tp"].isin(("SPLIT","MERGE")) & (a["cid"]!="")]
            if not sm.empty:
                df = df.drop(columns=["split_merge_cnt"]).merge(sm.groupby("cid", as_index=False).agg(split_merge_cnt=("tp","count")), left_on="condition_id", right_on="cid", how="left").drop(columns=["cid"])
            for c in ("act_buy","buy_cnt","sell_cnt","split_merge_cnt"): df[c] = df[c].fillna(0)
        pos_c = np.maximum(ec, tc)
        ts_c = np.where((df["act_buy"]<=0.05)&(pos_c<=0.05)&(df["total_size"]>0)&(df["avg_price"]>0.001)&(df["avg_price"]<=1.0), df["total_size"]*df["avg_price"], 0.0)
        imp_c = np.where((df["avg_price"]>0.001)&(df["avg_price"]<0.999)&(rpnl>0), rpnl*df["avg_price"]/(1.0-df["avg_price"]), np.where(rpnl<0, rpnl.abs(), 0.0))
        df["true_cost"] = np.where(np.maximum(df["act_buy"], pos_c)>0.05, np.maximum(df["act_buy"], pos_c), np.where(ts_c>0.05, ts_c, imp_c))
        df = df[(df["status"]=="OPEN")|(df["total_pnl"].abs()>1e-6)|(df["true_cost"]>0.01)].reset_index(drop=True)
        if df.empty: return df
        df["first_ts"] = df["first_buy_ts"].fillna(df["pos_first_ts"]).fillna(df["pos_last_ts"])
        df["last_ts"] = df["pos_last_ts"].fillna(df["last_exit_ts"]).fillna(df["first_ts"])
        exit_t = df["last_exit_ts"].fillna(df["pos_last_ts"])
        df["hold_hours"] = np.where(df["first_ts"].notna()&exit_t.notna()&(exit_t>=df["first_ts"]), (exit_t-df["first_ts"])/3600.0, np.nan)
        if window_days > 0:
            cut = (time.time() if now_ts is None else now_ts) - window_days * 86400.0
            df = df[(df["status"]=="OPEN")|(df["last_ts"]>=cut)|(df["first_ts"]>=cut)].reset_index(drop=True)
            if df.empty: return df
        df["has_act_match"] = (df["buy_cnt"] + df["sell_cnt"]) > 0
        df["is_hold_expiry"] = (df["status"]!="OPEN") & (df["sell_cnt"]==0) & (sells_complete | df["has_act_match"])
        norm_slug = df["event_slug"].map(normalize_event_slug)
        df["event_cluster_id"] = np.where(df["event_id"]!="", "ev:"+df["event_id"], np.where(norm_slug!="", "slug:"+norm_slug, "cid:"+df["condition_id"]))
        sig = df[(df["condition_id"]!="") & (df["true_cost"]>=HEDGE_MIN_USDC)]
        hedged_cids = set(sig.groupby("condition_id")["outcome_norm"].nunique().loc[lambda s: s>=2].index)
        df["is_hedged"] = df["condition_id"].isin(hedged_cids) | (df["split_merge_cnt"]>0)
        return df

class WalletEvaluator:
    @staticmethod
    def calc_evt_max_z(n_scanned: int) -> float:
        n = max(int(n_scanned), 2); norm = NormalDist()
        z1 = -norm.inv_cdf(max(1e-12, min(0.5, 1.0/n)))
        z2 = -norm.inv_cdf(max(1e-12, min(0.5, 1.0/(n*math.e))))
        return max(0.0, (1.0 - EULER_GAMMA)*z1 + EULER_GAMMA*z2)
    @staticmethod
    def calc_fwer_z(n_scanned: int, alpha: float = 0.05) -> float:
        n = max(int(n_scanned), 2)
        return max(0.0, -NormalDist().inv_cdf(max(1e-12, min(0.5, alpha/n))))
    @staticmethod
    def calc_event_z(settled: pd.DataFrame, cat_code: str) -> tuple[float, int]:
        if settled.empty: return 0.0, 0
        cost_safe = settled["true_cost"].clip(lower=0.0).to_numpy("float64")
        if float(cost_safe.sum()) <= 0.0: return 0.0, 0
        tot_pnl = float(settled["total_pnl"].sum())
        p_clip = settled["avg_price"].clip(0.02, 0.98).to_numpy("float64")
        ev_ids = settled["event_cluster_id"].to_numpy()
        cids = settled["condition_id"].to_numpy()
        outcomes = settled["outcome_norm"].to_numpy()
        std_rows = cost_safe * np.sqrt((1.0 - p_clip) / p_clip)
        use_me = (cat_code == "WEATHER")
        idx_by_ev: dict[str, list[int]] = {}
        for i, ev in enumerate(ev_ids):
            if cost_safe[i] > 0.0: idx_by_ev.setdefault(str(ev), []).append(i)
        ev_vars = []
        for idxs in idx_by_ev.values():
            if len(idxs) == 1: s = float(std_rows[idxs[0]]); ev_vars.append(s*s); continue
            if use_me and all(outcomes[i] in ("yes","no") for i in idxs):
                cid_data, valid_cids = {}, True
                for i in idxs:
                    cid = str(cids[i]).strip()
                    if not cid: valid_cids = False; break
                    c, p = float(cost_safe[i]), float(p_clip[i]); sh = c / p
                    d = cid_data.setdefault(cid, {"s_yes":0.0,"s_no":0.0,"q_num":0.0,"q_den":0.0})
                    if outcomes[i] == "yes": d["s_yes"] += sh; d["q_num"] += c * p
                    else: d["s_no"] += sh; d["q_num"] += c * (1.0 - p)
                    d["q_den"] += c
                if valid_cids and len(cid_data) >= 2:
                    qs = [d["q_num"]/d["q_den"] for d in cid_data.values()]
                    sum_q = sum(qs)
                    if 0.0 < sum_q <= 1.20:
                        scale = (1.0/sum_q) if sum_q > 1.0 else 1.0
                        q_norm = [q*scale for q in qs]
                        q0 = max(0.0, 1.0 - sum(q_norm))
                        b0 = sum(d["s_no"] for d in cid_data.values())
                        payouts = [b0 + d["s_yes"] - d["s_no"] for d in cid_data.values()]
                        mu = q0*b0 + sum(qn*pk for qn, pk in zip(q_norm, payouts))
                        var_ev = q0*((b0-mu)**2) + sum(qn*((pk-mu)**2) for qn, pk in zip(q_norm, payouts))
                        ev_vars.append(max(0.0, float(var_ev))); continue
            s_ev = float(sum(std_rows[i] for i in idxs)); ev_vars.append(s_ev*s_ev)
        denom = math.sqrt(sum(ev_vars))
        return ((tot_pnl / denom) if denom > 0.0 else 0.0), len(idx_by_ev)
    @classmethod
    def evaluate(cls, pos_df, cfg, cat_code, evt_max_z, fwer_z, sells_complete=True, now_ts=None):
        settled = pos_df[pos_df["status"]!="OPEN"].copy() if not pos_df.empty else pd.DataFrame()
        open_df = pos_df[pos_df["status"]=="OPEN"].copy() if not pos_df.empty else pd.DataFrame()
        if settled.empty: return {"gates": 0, "flags": "empty"}
        ref_now = time.time() if now_ts is None else now_ts
        recent_30d = settled[settled["last_ts"].notna() & (settled["last_ts"] >= ref_now - 30.0*86400.0)]
        med_pos = float(recent_30d["true_cost"].median()) if len(recent_30d)>=10 else float(settled["true_cost"].median())
        m30_keys = np.where(recent_30d["condition_id"]!="", "cid:"+recent_30d["condition_id"], "tk:"+recent_30d["token_id"]) if not recent_30d.empty else np.array([], dtype=object)
        markets_30d = int(len(set(k for k in m30_keys if k != "tk:")))
        z_score, n_events = cls.calc_event_z(settled, cat_code)
        deflated_z = z_score - evt_max_z
        matched = settled[settled["has_act_match"]]; n_matched = len(matched)
        valid_hold = matched["hold_hours"].dropna() if len(matched["hold_hours"].dropna())>=5 else settled["hold_hours"].dropna()
        has_hold_data = len(valid_hold)>=5
        med_hold = float(valid_hold.median()) if has_hold_data else np.nan
        hp = settled[settled["hold_hours"].notna()]
        live_cap_pct = float(hp.loc[hp["hold_hours"]<float(cfg["live_cutoff_hours"]), "true_cost"].sum()) / max(float(hp["true_cost"].sum()), 1.0) * 100.0 if has_hold_data else 100.0
        f1 = []
        if n_events < int(cfg["min_events"]): f1.append(f"Events {n_events}<{int(cfg['min_events'])}")
        if n_matched < int(cfg["min_act_matched"]): f1.append(f"ActMatch {n_matched}<{int(cfg['min_act_matched'])}")
        if not has_hold_data: f1.append("Hold N/A")
        elif med_hold <= float(cfg["min_hold_hours"]): f1.append(f"Hold {med_hold:.1f}h")
        if has_hold_data and live_cap_pct > float(cfg["max_live_cap_pct"]): f1.append(f"Live {live_cap_pct:.0f}%")
        zero_sell_pct = float((matched["sell_cnt"]==0).mean()*100.0) if n_matched>0 else 0.0
        matched_pos_pnl = float(matched.loc[matched["total_pnl"]>0, "total_pnl"].sum())
        hold_pos_pnl = float(matched.loc[matched["is_hold_expiry"]&(matched["total_pnl"]>0), "total_pnl"].sum())
        redeem_pnl_pct = (hold_pos_pnl / matched_pos_pnl * 100.0) if matched_pos_pnl>0 else 0.0
        f2 = []
        if zero_sell_pct <= float(cfg["min_zero_sell_pct"]): f2.append(f"ZS {zero_sell_pct:.0f}%")
        if redeem_pnl_pct <= float(cfg["min_hold_redeem"]): f2.append(f"RD {redeem_pnl_pct:.0f}%")
        tot_cost = float(settled["true_cost"].sum()); tot_pnl = float(settled["total_pnl"].sum())
        roi_pct = (tot_pnl/tot_cost*100.0) if tot_cost>0 else 0.0
        p_clip = settled["avg_price"].clip(0.02, 0.98)
        cost_safe = settled["true_cost"].clip(lower=0.0)
        roi_row = np.where(cost_safe>0.05, settled["total_pnl"]/np.where(cost_safe>0.05, cost_safe, 1.0), 0.0)
        realized_p = np.clip(p_clip*(1.0+roi_row), 0.0, 1.0)
        cap_edge = float(((realized_p - p_clip)*cost_safe).sum() / max(tot_cost, 1.0)) * 100.0
        f3 = []
        if roi_pct < float(cfg["min_true_roi"]): f3.append(f"ROI {roi_pct:.1f}%")
        if cap_edge < float(cfg["min_cap_edge"]): f3.append(f"Edge {cap_edge:.1f}%")
        if z_score <= float(cfg["min_event_z"]): f3.append(f"EvZ {z_score:.2f}")
        core_pct = float(settled.loc[(settled["avg_price"]>=0.20)&(settled["avg_price"]<=0.80), "true_cost"].sum())/max(tot_cost,1.0)*100.0
        high_fav_pct = float(settled.loc[settled["avg_price"]>=0.85, "true_cost"].sum())/max(tot_cost,1.0)*100.0
        hedged_pct = float(settled.loc[settled["is_hedged"], "true_cost"].sum())/max(tot_cost,1.0)*100.0
        ex_top5 = tot_pnl - float(settled.nlargest(5, "total_pnl")["total_pnl"].sum())
        open_pnl = float(open_df["total_pnl"].sum()) if not open_df.empty else 0.0
        open_baghold = open_pnl < -float(cfg["max_open_loss_ratio"]) * max(tot_pnl, 1.0)
        f4 = []
        if core_pct <= float(cfg["min_core_band"]): f4.append(f"Core {core_pct:.0f}%")
        if high_fav_pct > float(cfg["max_high_fav"]): f4.append(f"HF {high_fav_pct:.0f}%")
        if hedged_pct >= float(cfg["max_hedged_pct"]): f4.append(f"Hedge {hedged_pct:.0f}%")
        if cfg["require_ex_top5"] and ex_top5 <= 0: f4.append("exTop5<=0")
        if open_baghold: f4.append("OPEN_BAG")
        gates = int(not f1) + int(not f2) + int(not f3) + int(not f4)
        return {
            "gates": gates, "n_events": n_events, "n_matched": n_matched, "markets_30d": markets_30d,
            "med_hold": round(med_hold, 2) if has_hold_data else -1.0, "live_cap_pct": round(live_cap_pct, 2),
            "zero_sell_pct": round(zero_sell_pct, 2), "redeem_pnl_pct": round(redeem_pnl_pct, 2),
            "tot_pnl": round(tot_pnl, 2), "tot_cost": round(tot_cost, 2), "roi_pct": round(roi_pct, 2),
            "cap_edge_pct": round(cap_edge, 2), "z_score": round(z_score, 3), "deflated_z": round(deflated_z, 3),
            "core_pct": round(core_pct, 2), "high_fav_pct": round(high_fav_pct, 2), "hedged_pct": round(hedged_pct, 2),
            "ex_top5": round(ex_top5, 2), "open_pnl": round(open_pnl, 2), "med_pos": round(med_pos, 2),
            "flags": " | ".join(f1 + f2 + f3 + f4) or "PASS_4_4",
        }

def run_bench(cat="WEATHER", rng="MONTH", order="PNL", top_n=80, win_days=180, merge_vol=False, db_path="/tmp/py_v932_bench.sqlite"):
    t0, now_ts = time.perf_counter(), time.time()
    stop_ts = (now_ts - win_days * 86400.0) if win_days > 0 else None
    cache = DiskCache(db_path)
    client = PolymarketV2Client(pool_size=24)
    cfg = UNIFIED_PRESET
    df_lb = client.fetch_leaderboard(cat, rng, order, top_n, merge_vol, float(cfg["min_net_pnl"]), 16)
    total_lb = len(df_lb)
    emz = round(WalletEvaluator.calc_evt_max_z(total_lb), 2)
    fwz = round(WalletEvaluator.calc_fwer_z(total_lb), 2)
    s1_pass = [r for r in df_lb.to_dict("records") if r["pnl_usdc"] >= cfg["min_net_pnl"] and r["pnl_to_ui_vol_pct"] >= cfg["min_pv_pct"]][:top_n]
    drop_s1 = total_lb - len(s1_pass)
    # T1
    def pull_t1(w):
        acts, _, _ = client.fetch_cursor(ACTIVITY_URL, {"user": w, "limit": 100}, max_pages=1, row_transform=slim_act)
        bts = [t for a in acts if str(a.get("type") or "TRADE").upper()=="TRADE" and str(a.get("side") or "").upper()=="BUY" and (t:=to_epoch(a.get("timestamp") or a.get("created_at"))) is not None]
        lb = max(bts) if bts else None
        if len(acts)>=100 and (lb is None or (now_ts-lb)/86400.0 > cfg["max_inactive_days"]):
            eb, _, _ = client.fetch_cursor(ACTIVITY_URL, {"user": w, "type": "TRADE", "side": "BUY", "limit": 20}, max_pages=1, row_transform=slim_act)
            ets = [t for a in eb if str(a.get("type") or "TRADE").upper()=="TRADE" and str(a.get("side") or "").upper()=="BUY" and (t:=to_epoch(a.get("timestamp") or a.get("created_at"))) is not None]
            if ets: lb = max(ets) if lb is None else max(lb, max(ets))
        return w, {"acts": acts, "last_buy_ts": lb}
    t1_pass = []
    with ThreadPoolExecutor(max_workers=16) as ex:
        res_t1 = dict(ex.map(lambda r: pull_t1(r["wallet"]), s1_pass))
    for r in s1_pass:
        d = res_t1[r["wallet"]]
        lb = d["last_buy_ts"]
        if lb is None or (now_ts - lb)/86400.0 > cfg["max_inactive_days"]: continue
        cs = {}
        for a in d["acts"]:
            if str(a.get("type") or "TRADE").upper() != "TRADE": continue
            cid = str(a.get("condition_id") or "").strip()
            if cid:
                cs.setdefault(cid, 0)
                if str(a.get("side") or "").upper() == "SELL": cs[cid] += 1
        if len(cs) >= 10 and (sum(1 for v in cs.values() if v==0)/len(cs)*100.0) < cfg["quick_no_sell_pct"]: continue
        t1_pass.append(r)
    drop_t1 = len(s1_pass) - len(t1_pass)
    # T2
    def pull_t2(w):
        snap = {}
        for st_n in SETTLED_STATUSES:
            rows, more, nxt = client.fetch_positions(w, st_n, max_pages=1, stop_ts=stop_ts)
            snap[st_n] = {"rows": rows, "has_more": more, "next_cursor": nxt}
        return w, snap
    with ThreadPoolExecutor(max_workers=16) as ex:
        res_t2 = dict(ex.map(lambda r: pull_t2(r["wallet"]), t1_pass))
    t2_pass = []
    for r in t1_pass:
        snap = res_t2[r["wallet"]]
        dm, any_more = {}, False
        for st_n in SETTLED_STATUSES:
            if snap[st_n]["has_more"]: any_more = True
            pr = STATUS_PRIORITY[st_n]
            for p in snap[st_n]["rows"]:
                tk, cid, out = str(p.get("token_id") or "").strip(), str(p.get("condition_id") or "").strip(), str(p.get("outcome") or "").strip().lower()
                dk = f"tk:{tk}" if tk else f"co:{cid}|{out}"
                if dk not in dm or pr > dm[dk][0]: dm[dk] = (pr, p)
        ur = [v[1] for v in dm.values()]
        if count_unique_markets_30d(ur, now_ts) > cfg["max_markets_30d"]: continue
        if not any_more and len(ur) < cfg["min_markets"]: continue
        if not any_more and sum(sf(p.get("realized_pnl"))+sf(p.get("unrealized_pnl")) for p in ur) <= 0: continue
        t2_pass.append(r)
    drop_t2 = len(t1_pass) - len(t2_pass)
    # T3
    def pull_t3(w):
        snap = res_t2[w]; sp = []; pt = False
        for st_n in SETTLED_STATUSES:
            ss = snap[st_n]; br = list(ss["rows"])
            if ss["has_more"] and ss["next_cursor"]:
                mr, sm, _ = client.fetch_positions(w, st_n, max_pages=9, stop_ts=stop_ts, start_cursor=ss["next_cursor"])
                sp.extend(br + mr)
                if sm: pt = True
            else: sp.extend(br)
            if count_unique_markets_30d(sp, now_ts) > cfg["max_markets_30d"]: return w, [], [], "BOT_30D", True
            if pt or len(sp) > cfg["max_markets_window"]: return w, [], [], "WINDOW_CAP", True
        op, _, _ = client.fetch_positions(w, "OPEN", max_pages=3)
        act_start = int(stop_ts) if stop_ts else None
        sells, sells_tr, _ = client.fetch_cursor(ACTIVITY_URL, {"user":w,"type":"TRADE","side":"SELL","limit":500,"start":act_start}, max_pages=8, stop_ts=stop_ts, ts_keys=("timestamp","created_at"), row_transform=slim_act)
        buys, _, _ = client.fetch_cursor(ACTIVITY_URL, {"user":w,"type":"TRADE","side":"BUY","limit":500,"start":act_start}, max_pages=8, stop_ts=stop_ts, ts_keys=("timestamp","created_at"), row_transform=slim_act)
        splits, _, _ = client.fetch_cursor(ACTIVITY_URL, {"user":w,"type":"SPLIT","limit":500,"start":act_start}, max_pages=2, stop_ts=stop_ts, ts_keys=("timestamp","created_at"), row_transform=slim_act)
        merges, _, _ = client.fetch_cursor(ACTIVITY_URL, {"user":w,"type":"MERGE","limit":500,"start":act_start}, max_pages=2, stop_ts=stop_ts, ts_keys=("timestamp","created_at"), row_transform=slim_act)
        return w, sp + op, sells + buys + splits + merges, "", (not sells_tr)
    with ThreadPoolExecutor(max_workers=16) as ex:
        res_t3 = {w: (fp, fa, rc, sok) for w, fp, fa, rc, sok in ex.map(lambda r: pull_t3(r["wallet"]), t2_pass)}
    cands = []
    for r in t2_pass:
        fp, fa, rc, sok = res_t3[r["wallet"]]
        if rc or count_unique_markets_30d(fp, now_ts) > cfg["max_markets_30d"]: continue
        led = LedgerBuilder.build(fp, fa, sells_complete=sok, window_days=win_days, now_ts=now_ts)
        ev = WalletEvaluator.evaluate(led, cfg, cat, emz, fwz, sells_complete=sok, now_ts=now_ts)
        if ev["gates"] >= 3:
            cands.append({"wallet": r["wallet"], "name": r["user_name"], **ev})
    cands.sort(key=lambda x: (-x["gates"], -x["deflated_z"], -x["roi_pct"]))
    elapsed = round(time.perf_counter() - t0, 2)
    client.close()
    out = {
        "elapsed": elapsed, "total_lb": total_lb, "drop_s1": drop_s1, "drop_t1": drop_t1, "drop_t2": drop_t2,
        "t3_audited": len(t2_pass), "pass4": sum(1 for c in cands if c["gates"]==4),
        "pass3": sum(1 for c in cands if c["gates"]==3), "rate_429": client.rate_429_count,
        "evt_max_z": emz, "fwer_z": fwz, "candidates": cands,
    }
    print(json.dumps(out, indent=2))

if __name__ == "__main__":
    run_bench()
